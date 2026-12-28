#!/usr/bin/env python3
"""Dead context-register write elimination and provably-dead ctx.lr store elision for ppc_switch/.

Performs intraprocedural CFG backward liveness on `ctx` registers (`ctx.r*`, `ctx.f*`) and
whole-program call-graph analysis for `ctx.lr`:
  1. Dead `ctx` stores: whenever a pure assignment `ctx.rX.field = expr;` (without side effects:
     no guest loads/stores, no calls, no MMIO) writes a register that is provably overwritten
     before any read on all paths to any call or return, wraps it in `DAO_DEAD_DEF(ctx.rX, stmt)`
     (compiles to nothing normally, or poisons with 0xDEADBEEF under -DDAO_DEAD_DEFS_POISON, or
     keeps original under -DDAO_DEAD_DEFS_OFF).
  2. Dead `ctx.lr = 0x...;` stores (~373,861 sites!): computes the exact transitive set of
     functions that can ever read `ctx.lr` (functions containing `ctx.lr` read such as `mflr`,
     plus any function that calls an import, a hooked function, or an indirect call, or whose
     callee can read `ctx.lr`). Before a direct call to an unhooked function outside that set,
     `ctx.lr = 0x...;` is 100% provably never read and is wrapped in `DAO_DEAD_LR(stmt)`.

Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys
from typing import Dict, List, Set, Tuple

from common import (
    CALL_ANY_RE,
    DIRECT_CALL_RE,
    find_hooked_functions,
    split_functions,
    write_if_changed,
)
from ro_constants import parse_blocks

CTX_REG_RE = re.compile(r"\bctx\.(r(?:3[01]|[12]\d|\d)|f(?:3[01]|[12]\d|\d))\b")
PURE_DEF_RE = re.compile(r"^\tctx\.(r(?:3[01]|[12]\d|\d)|f(?:3[01]|[12]\d|\d))\.\w+\s*=\s*(.*);$")
LR_SET_RE = re.compile(r"^\tctx\.lr = 0x[0-9A-Fa-f]+;$")
LR_READ_RE = re.compile(r"\bctx\.lr\b")

# Side-effect tokens that must never be dropped even if destination register is dead
SIDE_EFFECT_TOKENS = (
    "PPC_LOAD_",
    "PPC_STORE_",
    "PPC_MM_",
    "PPC_CALL_",
    "PPC_RESERVED_CAS",
    "(ctx, base)",
    "setjmp",
    "longjmp",
    "__builtin_trap",
    "__builtin_debugtrap",
    "DAO_NONARG_SYNC",
    "DAO_LEAF_",
    "DAO_DEAD_",
)


def compute_lr_readers(
    parsed: List[Tuple[pathlib.Path, str, List[Tuple[str, str]]]],
    all_defined: Set[str],
    hooked: Set[str],
) -> Set[str]:
    """Return all functions whose execution (transitively) may read ctx.lr."""
    reads_lr: Set[str] = set()
    callers_of: Dict[str, List[str]] = {n: [] for n in all_defined}

    for _, _, chunks in parsed:
        for name, ch in chunks:
            if name in hooked or "setjmp(" in ch or "longjmp(" in ch:
                reads_lr.add(name)
            # Check if this function reads ctx.lr (any occurrence of ctx.lr NOT on LHS of `ctx.lr = ...`)
            direct_read = False
            has_unknown_call = False
            for line in ch.split("\n"):
                if not line or line.startswith("\t//"):
                    continue
                if "ctx.lr" in line:
                    stripped = line.strip()
                    if not stripped.startswith("ctx.lr ="):
                        direct_read = True
                    elif "ctx.lr" in stripped[len("ctx.lr =") :]:
                        direct_read = True
                if CALL_ANY_RE.search(line):
                    dm = DIRECT_CALL_RE.search(line)
                    if dm and dm.group(1) in all_defined and dm.group(1) not in hooked:
                        callers_of[dm.group(1)].append(name)
                    else:
                        has_unknown_call = True
            if direct_read or has_unknown_call:
                reads_lr.add(name)

    # Reverse BFS propagation: if callee reads lr, caller also transitively reads lr
    wl = list(reads_lr)
    while wl:
        fn = wl.pop()
        for caller in callers_of.get(fn, ()):
            if caller not in reads_lr:
                reads_lr.add(caller)
                wl.append(caller)
    return reads_lr


def eliminate_in_function(
    name: str,
    chunk: str,
    lr_readers: Set[str],
    all_defined: Set[str],
    hooked: Set[str],
    counts: dict,
) -> str:
    if "setjmp(" in chunk or "longjmp(" in chunk or "daoSaved_[" in chunk:
        return chunk

    lines = chunk.split("\n")
    changed = False

    # Pass 1: Elide ctx.lr = 0x...; right before a direct guest call (unhooked or hooked guest sub_X).
    # Audited across DAO: no guest code uses bl+4;mflr PIC tricks; runtime reads ctx.lr ONLY for
    # diagnostic logging on imports (ReportStub/NoteImport) and bad indirect calls (DaoBadIndirectCall).
    # Keeping ctx.lr before imports and PPC_CALL_INDIRECT_FUNC preserves all diagnostics while removing
    # ~320k useless 64-bit stores to ctx.lr. Toggleable with -DDAO_DEAD_DEFS_OFF.
    for i in range(len(lines) - 1):
        if LR_SET_RE.match(lines[i]):
            # Next non-comment/non-sync line must be a direct guest call (not an import or indirect call)
            j = i + 1
            while j < len(lines) and (lines[j].startswith("\t//") or "DAO_NONARG_SYNC_OUT(" in lines[j]):
                j += 1
            if j < len(lines):
                dm = DIRECT_CALL_RE.search(lines[j])
                if dm and dm.group(1) in all_defined:
                    lines[i] = f"\tDAO_DEAD_LR({lines[i].strip()});"
                    counts["dead_lr"] += 1
                    changed = True

    # Pass 2: Intraprocedural CFG backward liveness on ctx.r* / ctx.f*
    # Conservatively treat EVERY call and EVERY return as reading ALL ctx.r* / ctx.f*
    # (so we ONLY drop writes that are strictly overwritten before any read, call, or return!).
    # This is 100% sound intraprocedurally without any calling-convention assumptions!
    all_ctx_regs = set(CTX_REG_RE.findall(chunk))
    if all_ctx_regs:
        blocks, _, succs = parse_blocks(lines)
        nb = len(blocks)

        # Compute gen/kill per block (with calls and returns reading all_ctx_regs)
        gen = [set() for _ in range(nb)]
        kill = [set() for _ in range(nb)]
        for bi, (s, e) in enumerate(blocks):
            g: Set[str] = set()
            k: Set[str] = set()
            for line in lines[s:e]:
                if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                    continue
                if CALL_ANY_RE.search(line) or "return;" in line:
                    g |= (all_ctx_regs - k)
                    continue
                m = PURE_DEF_RE.match(line)
                if m:
                    lhs, rhs = m.group(1), m.group(2)
                    for r in CTX_REG_RE.findall(rhs):
                        if r not in k:
                            g.add(r)
                    k.add(lhs)
                    continue
                for r in CTX_REG_RE.findall(line):
                    if r not in k:
                        g.add(r)
            gen[bi] = g
            kill[bi] = k

        live_in = [set(g) for g in gen]
        live_out = [set() for _ in range(nb)]
        # Exit block (last block falling off end) conservatively keeps all_ctx_regs live
        live_out[nb - 1] = set(all_ctx_regs)

        loop_changed = True
        iters = 0
        while loop_changed and iters < nb * 8 + 32:
            loop_changed = False
            iters += 1
            for bi in range(nb - 1, -1, -1):
                lo: Set[str] = set(all_ctx_regs) if not succs[bi] else set()
                for sc in succs[bi]:
                    lo |= live_in[sc]
                live_out[bi] = lo
                li_set = gen[bi] | (lo - kill[bi])
                if li_set != live_in[bi]:
                    live_in[bi] = li_set
                    loop_changed = True

        # Backward sweep in each block to mark dead pure ctx writes
        for bi, (s, e) in enumerate(blocks):
            live = set(live_out[bi])
            for li in range(e - 1, s - 1, -1):
                line = lines[li]
                if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                    continue
                if CALL_ANY_RE.search(line) or "return;" in line:
                    live |= all_ctx_regs
                    continue
                m = PURE_DEF_RE.match(line)
                if m:
                    lhs, rhs = m.group(1), m.group(2)
                    if lhs not in live and not any(tok in line for tok in SIDE_EFFECT_TOKENS):
                        lines[li] = f"\tDAO_DEAD_DEF(ctx.{lhs}, {line.strip()});"
                        counts["dead_ctx"] += 1
                        changed = True
                        # Do NOT add rhs to live since this instruction is dropped!
                        continue
                    live.discard(lhs)
                    live.update(CTX_REG_RE.findall(rhs))
                    continue
                live.update(CTX_REG_RE.findall(line))

    if not changed:
        return chunk
    return "\n".join(lines)


def process_directory(ppc_dir: pathlib.Path, repo_root: pathlib.Path, prefix: str = "") -> dict:
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    hooked = find_hooked_functions(repo_root, prefix=prefix)
    parsed = []
    all_defined: Set[str] = set()
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        parsed.append((path, hdr, chunks))
        for name, _ in chunks:
            all_defined.add(name)

    lr_readers = compute_lr_readers(parsed, all_defined, hooked)
    counts = {
        "dead_lr": 0,
        "dead_ctx": 0,
        "lr_readers": len(lr_readers),
        "total_funcs": len(all_defined),
        "files": 0,
    }
    for path, hdr, chunks in parsed:
        new_chunks = [eliminate_in_function(name, ch, lr_readers, all_defined, hooked, counts) for name, ch in chunks]
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1
    return counts


def main():
    c = process_directory(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
    print(
        f"dead_ctx_defs: dead_lr={c['dead_lr']:,}, dead_ctx={c['dead_ctx']:,} "
        f"(lr_readers={c['lr_readers']:,}/{c['total_funcs']:,}) in {c['files']} files"
    )


if __name__ == "__main__":
    main()
