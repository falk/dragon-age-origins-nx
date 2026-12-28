#!/usr/bin/env python3
"""CFG-aware read-only .rdata constant folding for ppc_switch/.

Tracks known 32-bit integer register constants across each function's control-flow graph
(including loop headers!) and folds loads from verified immutable XEX sections (.rdata and
BINKCONS, excluding all XEX import records) into compile-time literals wrapped in DAO_RO_*
macros (toggleable with -DDAO_RO_CONSTANTS_OFF).

Handles:
  - lfs  (temp.u32 = PPC_LOAD_U32(addr); fN.f64 = PPCSingleToDouble(temp.u32);)
         -> fN.f64 = DAO_RO_F32(addr, <exact float literal>, ...);
         Eliminates guest memory load + bswap32 + denormal check + fcvt!
  - lfd  (fN.u64 = PPC_LOAD_U64(addr);)
         -> fN.u64 = DAO_RO_U64(addr, 0x..., PPC_LOAD_U64(...));
  - lwz / lwa / lhz / lha / lbz from immutable .rdata
         -> DAO_RO_U32 / DAO_RO_U16 / DAO_RO_U8

Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import struct
import sys
from typing import Dict, List, Optional, Set, Tuple

from common import (
    CALL_ANY_RE,
    GOTO_RE,
    LABEL_RE,
    RoImage,
    split_functions,
    write_if_changed,
)

# Register expressions we track: ctx.r0..ctx.r31 or local r0..r31
REG_PAT = r"(?:ctx\.)?r(?:3[01]|[12]\d|\d)"

SET_IMM_S64_RE = re.compile(rf"^\t({REG_PAT})\.s64 = (-?\d+);$")
SET_IMM_U64_RE = re.compile(rf"^\t({REG_PAT})\.u64 = (\d+|0x[0-9A-Fa-f]+);$")
ADD_IMM_RE = re.compile(rf"^\t({REG_PAT})\.s64 = ({REG_PAT})\.s64 \+ (-?\d+);$")
OR_IMM_RE = re.compile(rf"^\t({REG_PAT})\.u64 = ({REG_PAT})\.u64 \| (\d+|0x[0-9A-Fa-f]+);$")
MR_RE = re.compile(rf"^\t({REG_PAT})\.u64 = ({REG_PAT})\.u64;$")
DEF_REG_RE = re.compile(rf"^\t({REG_PAT})\.\w+\s*=")

LFS_LOAD_RE = re.compile(rf"^\ttemp\.u32 = PPC_LOAD_U32\(({REG_PAT})\.u32(?: \+ (-?\d+))?\);$")
LFS_CONV_RE = re.compile(r"^\t([A-Za-z0-9_.]+)\.f64 = PPCSingleToDouble\(temp\.u32\);$")

LOAD_U_RE = re.compile(rf"PPC_LOAD_U(8|16|32|64)\(({REG_PAT})\.u32(?: \+ (-?\d+))?\)")
COND_BRANCH_RE = re.compile(r"^\tif \([^)]+\) goto (loc_[0-9A-F]+);")
COND_RETURN_RE = re.compile(r"^\tif \([^)]+\) return;")
UNCOND_GOTO_RE = re.compile(r"^\tgoto (loc_[0-9A-F]+);")
SWITCH_RE = re.compile(r"^\tswitch \(")
BRACE_IF_RE = re.compile(r"^\tif \([^)]+\)\s*\{$")
RETURN_RE = re.compile(r"^\treturn;")

# Volatile registers clobbered by any direct/indirect call
VOLATILE_REGS = {f"ctx.r{i}" for i in (0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)} | {
    f"r{i}" for i in (0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)
}

TOP = None  # lattice: absent = TOP (unvisited), int = constant, "NAC" = not a constant
NAC = "NAC"


def parse_blocks(lines: List[str]) -> Tuple[List[Tuple[int, int]], Dict[str, int], List[List[int]]]:
    """Partition function lines into basic blocks and compute successor edges.

    Handles straight-line code, conditional/unconditional gotos, conditional/unconditional
    returns, multi-line `if (...) { ... return; }` blocks, and `switch (...) { case ...: goto ...; default: __builtin_unreachable(); }`
    tables cleanly without splitting mid-switch or adding false fall-through edges.
    """
    n = len(lines)
    leaders: Set[int] = {0}
    label_to_line: Dict[str, int] = {}
    i = 0
    while i < n:
        line = lines[i]
        lm = LABEL_RE.match(line)
        if lm:
            leaders.add(i)
            label_to_line[lm.group(1)] = i
            i += 1
            continue
        if SWITCH_RE.match(line):
            # Keep the entire switch (...) { ... \t} inside one block ending at \t}
            j = i + 1
            while j < n and lines[j] != "\t}":
                j += 1
            if j + 1 < n:
                leaders.add(j + 1)
            i = j + 1
            continue
        if BRACE_IF_RE.match(line):
            # Keep the multi-line conditional block `if (...) { ... \t}` inside one block
            j = i + 1
            while j < n and lines[j] != "\t}":
                j += 1
            if j + 1 < n:
                leaders.add(j + 1)
            i = j + 1
            continue
        if (
            COND_BRANCH_RE.match(line)
            or COND_RETURN_RE.match(line)
            or UNCOND_GOTO_RE.match(line)
            or RETURN_RE.match(line)
        ):
            if i + 1 < n:
                leaders.add(i + 1)
        i += 1

    sorted_leaders = sorted(leaders)
    blocks: List[Tuple[int, int]] = []
    line_to_block: Dict[int, int] = {}
    for bi, start in enumerate(sorted_leaders):
        end = sorted_leaders[bi + 1] if bi + 1 < len(sorted_leaders) else n
        blocks.append((start, end))
        line_to_block[start] = bi

    label_to_block = {lbl: line_to_block[ln] for lbl, ln in label_to_line.items() if ln in line_to_block}
    succs: List[List[int]] = [[] for _ in blocks]

    for bi, (start, end) in enumerate(blocks):
        if start >= end:
            continue
        block_lines = lines[start:end]
        has_uncond = False
        in_switch = False
        for line in block_lines:
            if SWITCH_RE.match(line):
                in_switch = True
            for tgt in GOTO_RE.findall(line):
                if tgt in label_to_block:
                    tb = label_to_block[tgt]
                    if tb not in succs[bi]:
                        succs[bi].append(tb)
            if UNCOND_GOTO_RE.match(line) or RETURN_RE.match(line):
                has_uncond = True
            elif in_switch and "__builtin_unreachable();" in line:
                has_uncond = True
        if not has_uncond and bi + 1 < len(blocks):
            if (bi + 1) not in succs[bi]:
                succs[bi].append(bi + 1)

    return blocks, label_to_block, succs


def transfer_line(line: str, env: Dict[str, object]) -> None:
    if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
        return
    if CALL_ANY_RE.search(line):
        # Calls clobber volatile registers; non-volatile registers survive direct calls,
        # except setjmp/longjmp which we conservatively kill everything on.
        if "setjmp(" in line or "longjmp(" in line:
            for k in list(env):
                env[k] = NAC
            return
        for r in VOLATILE_REGS:
            if r in env:
                env[r] = NAC
        # Also kill any ctx.r14-31 if context_functions call saved/restored or modified ctx
        for k in list(env):
            if k.startswith("ctx."):
                env[k] = NAC
        return

    m = SET_IMM_S64_RE.match(line)
    if m:
        env[m.group(1)] = int(m.group(2)) & 0xFFFFFFFF
        return
    m = SET_IMM_U64_RE.match(line)
    if m:
        env[m.group(1)] = int(m.group(2), 0) & 0xFFFFFFFF
        return
    m = ADD_IMM_RE.match(line)
    if m:
        dst, src, imm = m.group(1), m.group(2), int(m.group(3))
        sv = env.get(src, NAC)
        env[dst] = ((sv + imm) & 0xFFFFFFFF) if isinstance(sv, int) else NAC
        return
    m = OR_IMM_RE.match(line)
    if m:
        dst, src, imm = m.group(1), m.group(2), int(m.group(3), 0)
        sv = env.get(src, NAC)
        env[dst] = ((sv | imm) & 0xFFFFFFFF) if isinstance(sv, int) else NAC
        return
    m = MR_RE.match(line)
    if m:
        dst, src = m.group(1), m.group(2)
        env[dst] = env.get(src, NAC)
        return
    # Any other assignment to a tracked register kills it
    dm = DEF_REG_RE.match(line)
    if dm:
        env[dm.group(1)] = NAC


def solve_cfg_constants(lines: List[str]) -> Tuple[List[Tuple[int, int]], List[Dict[str, object]]]:
    blocks, _, succs = parse_blocks(lines)
    nb = len(blocks)
    preds: List[List[int]] = [[] for _ in range(nb)]
    for bi, s_list in enumerate(succs):
        for s in s_list:
            preds[s].append(bi)

    # in_env[bi] is None if unreachable/unvisited yet
    in_env: List[Optional[Dict[str, object]]] = [None] * nb
    out_env: List[Optional[Dict[str, object]]] = [None] * nb
    in_env[0] = {}

    worklist = [0]
    in_wl = {0}
    iters = 0
    max_iters = nb * 16 + 64

    while worklist and iters < max_iters:
        iters += 1
        bi = worklist.pop(0)
        in_wl.discard(bi)
        if bi == 0:
            cur: Dict[str, object] = {}
        else:
            # Meet over visited predecessors
            visited_preds = [out_env[p] for p in preds[bi] if out_env[p] is not None]
            if not visited_preds:
                continue
            cur = {}
            all_keys = set()
            for pe in visited_preds:
                all_keys.update(pe.keys())
            for k in all_keys:
                vals = [pe.get(k, NAC) for pe in visited_preds]
                v0 = vals[0]
                if isinstance(v0, int) and all(v == v0 for v in vals):
                    cur[k] = v0
                else:
                    cur[k] = NAC
        in_env[bi] = dict(cur)
        start, end = blocks[bi]
        for li in range(start, end):
            transfer_line(lines[li], cur)
        if out_env[bi] != cur:
            out_env[bi] = cur
            for s in succs[bi]:
                if s not in in_wl:
                    worklist.append(s)
                    in_wl.add(s)

    return blocks, [e if e is not None else {} for e in in_env]


def fmt_float_exact(bits: int) -> str:
    """Format a 32-bit IEEE-754 float bit pattern as an exact C++ double expression."""
    # Check for NaN or subnormal -> use bit-exact helper / hex float
    exp = (bits >> 23) & 0xFF
    if exp == 0xFF:
        # Inf or NaN: keep exact via PPCSingleToDouble(0x...u)
        return f"PPCSingleToDouble(0x{bits:08X}u)"
    val = struct.unpack("<f", struct.pack("<I", bits))[0]
    if val == 0.0:
        return "-0.0" if (bits & 0x80000000) else "0.0"
    # float.hex() in Python produces exact C++ hexadecimal floating-point literal (e.g. 0x1.8p+0)!
    return float(val).hex()


def fold_function(chunk: str, ro: RoImage, counts: dict) -> str:
    # Fast skip: if no PPC_LOAD_U or already contains no tracked constants
    if "PPC_LOAD_U" not in chunk:
        return chunk
    # Skip setjmp functions conservatively
    if "setjmp(" in chunk:
        return chunk

    lines = chunk.split("\n")
    blocks, in_envs = solve_cfg_constants(lines)
    changed = False

    for bi, (start, end) in enumerate(blocks):
        env = dict(in_envs[bi])
        li = start
        while li < end:
            line = lines[li]
            # Already rewritten? Skip (idempotent)
            if "DAO_RO_" in line:
                transfer_line(line, env)
                li += 1
                continue

            # Case 1: lfs pair:
            #   temp.u32 = PPC_LOAD_U32(reg.u32 + disp);
            #   fN.f64 = PPCSingleToDouble(temp.u32);
            lm = LFS_LOAD_RE.match(line)
            if lm and li + 1 < end:
                cm = LFS_CONV_RE.match(lines[li + 1])
                if cm:
                    reg = lm.group(1)
                    disp = int(lm.group(2)) if lm.group(2) is not None else 0
                    base_val = env.get(reg, NAC)
                    if isinstance(base_val, int):
                        addr = (base_val + disp) & 0xFFFFFFFF
                        if ro.is_ro(addr, 4):
                            bits, _ = ro.read_f32_be(addr)
                            freg = cm.group(1)
                            lit = fmt_float_exact(bits)
                            # Keep temp.u32 unaffected if unused (temp is scratch per instruction in XenonRecomp)
                            # Check if temp is referenced on li+2 (never in XenonRecomp except right after)
                            orig_load = line.strip()
                            orig_conv = lines[li + 1].strip()
                            lines[li] = f"\tDAO_RO_LFS(0x{addr:08X}u, {freg}, {lit}, {{ {orig_load} {orig_conv} }});"
                            lines[li + 1] = ""
                            counts["lfs"] += 1
                            changed = True
                            li += 2
                            continue

            # Case 2: standalone PPC_LOAD_U{8,16,32,64}
            if "PPC_LOAD_U" in line and "DAO_RO_" not in line:
                def repl_load(m: re.Match) -> str:
                    nonlocal changed
                    bits_s, reg, disp_s = m.group(1), m.group(2), m.group(3)
                    disp = int(disp_s) if disp_s is not None else 0
                    base_val = env.get(reg, NAC)
                    if not isinstance(base_val, int):
                        return m.group(0)
                    addr = (base_val + disp) & 0xFFFFFFFF
                    nbytes = int(bits_s) // 8
                    if not ro.is_ro(addr, nbytes):
                        return m.group(0)
                    changed = True
                    if bits_s == "8":
                        val = ro.read_u8(addr)
                        counts["u8"] += 1
                        return f"DAO_RO_U8(0x{addr:08X}u, 0x{val:02X}u, {m.group(0)})"
                    if bits_s == "16":
                        val = ro.read_u16_be(addr)
                        counts["u16"] += 1
                        return f"DAO_RO_U16(0x{addr:08X}u, 0x{val:04X}u, {m.group(0)})"
                    if bits_s == "32":
                        val = ro.read_u32_be(addr)
                        counts["u32"] += 1
                        return f"DAO_RO_U32(0x{addr:08X}u, 0x{val:08X}u, {m.group(0)})"
                    val = ro.read_u64_be(addr)
                    counts["u64"] += 1
                    return f"DAO_RO_U64(0x{addr:08X}u, 0x{val:016X}ull, {m.group(0)})"

                new_line = LOAD_U_RE.sub(repl_load, line)
                if new_line != line:
                    lines[li] = new_line

            transfer_line(line, env)
            li += 1

    if not changed:
        return chunk
    # Drop emptied lines from folded lfs pairs cleanly
    out_lines = [l for l in lines if l != ""]
    return "\n".join(out_lines) + ("\n" if chunk.endswith("\n") else "")


def process_files(files: list[pathlib.Path], ro: RoImage) -> dict:
    counts = {"lfs": 0, "u8": 0, "u16": 0, "u32": 0, "u64": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        header, chunks = split_functions(text)
        new_chunks = [fold_function(ch, ro, counts) for _, ch in chunks]
        new_text = header + "".join(new_chunks)
        if write_if_changed(path, new_text):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    bin_path = pathlib.Path(sys.argv[2])
    json_path = pathlib.Path(sys.argv[3])
    ro = RoImage(bin_path, json_path)
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files, ro)
    total = c["lfs"] + c["u8"] + c["u16"] + c["u32"] + c["u64"]
    print(f"ro_constants: {total:,} folded "
          f"(lfs={c['lfs']:,}, u64={c['u64']:,}, u32={c['u32']:,}, u16={c['u16']:,}, u8={c['u8']:,}) "
          f"in {c['files']} files")


if __name__ == "__main__":
    main()
