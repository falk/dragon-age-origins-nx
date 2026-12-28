#!/usr/bin/env python3
"""Promote remaining `ctx` argument/vector registers into C++ locals in leaf functions and call-free loops.

In leaf functions (no direct/indirect/external calls, no setjmp/longjmp), registers still in `ctx`
(r3-r10, f1-f13, v0-v13, v32-v63) cannot be observed by any callee during execution. Promoting any
register accessed >= 2 times (or inside a loop) to a C++ local with entry load (only if read
before written) and exit write-back (only if modified) lets GCC keep them in AArch64 host registers.

Supports an opt-out file (list of sub_XXXXXXXX names measured to spill more with locals) so
register-heavy functions never regress on Cortex-A57. Toggleable with -DDAO_LEAF_LOCALS_OFF.

Idempotent; writes only changed files.
"""
from __future__ import annotations

import collections
import pathlib
import re
import sys
from typing import Dict, List, Optional, Set, Tuple

from common import CALL_ANY_RE, split_functions, write_if_changed
from ro_constants import parse_blocks

# Candidate volatile/argument registers still in ctx (after non_arg_locals handles r0, r11, r12, f0)
CAND_REGS = (
    [f"r{i}" for i in range(3, 11)]
    + [f"f{i}" for i in range(1, 14)]
    + [f"v{i}" for i in range(0, 14)]
    + [f"v{i}" for i in range(32, 64)]
)
CAND_SET = set(CAND_REGS)
CAND_RE = re.compile(r"\bctx\.(" + "|".join(CAND_REGS) + r")\b")
DEF_SCALAR_RE = re.compile(r"^\tctx\.(r(?:[3-9]|10)|f(?:[1-9]|1[0-3]))\.\w+\s*=\s*(.*);$")
DEF_VEC_STORE_RE = re.compile(
    r"^\tsimde_mm_store\w*\((?:\([^)]+\)\s*)?ctx\.(v(?:[0-9]|1[0-3]|3[2-9]|[45][0-9]|6[0-3]))\.\w+,\s*(.*)\);$"
)
DEF_VEC_ASSIGN_RE = re.compile(
    r"^\tctx\.(v(?:[0-9]|1[0-3]|3[2-9]|[45][0-9]|6[0-3]))(?:\.\w+(?:\[\d+\])?)?\s*=\s*(.*);$"
)
RO_LFS_CTX_RE = re.compile(r"^\tDAO_RO_LFS\([^,]+,\s*ctx\.(f(?:[1-9]|1[0-3])),")
ANY_CTX_WRITE_RE = re.compile(
    r"(?:^\tctx\.(" + "|".join(CAND_REGS) + r")(?:\.\w+(?:\[\d+\])?)?\s*="
    r"|simde_mm_store\w*\((?:\([^)]+\)\s*)?ctx\.(" + "|".join(CAND_REGS) + r")\."
    r"|DAO_RO_LFS\([^,]+,\s*ctx\.(" + "|".join(CAND_REGS) + r"),)"
)
MARKER = "DAO_LEAF_LOCAL_"


def load_optout(path: Optional[pathlib.Path]) -> Set[str]:
    if not path or not path.exists():
        return set()
    return {
        line.strip()
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().startswith("#")
    }


def analyze_leaf(lines: List[str]) -> Tuple[Set[str], Set[str], Dict[str, int]]:
    """Return (read_before_def_at_entry, modified_anywhere, access_counts) for candidate ctx regs."""
    blocks, _, succs = parse_blocks(lines)
    nb = len(blocks)
    gen = [set() for _ in range(nb)]
    kill = [set() for _ in range(nb)]
    modified: Set[str] = set()
    ref_counts: Dict[str, int] = collections.Counter()

    for bi, (s, e) in enumerate(blocks):
        g: Set[str] = set()
        k: Set[str] = set()
        for line in lines[s:e]:
            if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                continue
            for r in CAND_RE.findall(line):
                ref_counts[r] += 1
            m = DEF_SCALAR_RE.match(line)
            if m:
                lhs, rhs = m.group(1), m.group(2)
                for r in CAND_RE.findall(rhs):
                    if r not in k:
                        g.add(r)
                k.add(lhs)
                modified.add(lhs)
                continue
            m = RO_LFS_CTX_RE.match(line)
            if m:
                lhs = m.group(1)
                k.add(lhs)
                modified.add(lhs)
                continue
            m = DEF_VEC_STORE_RE.match(line)
            if m:
                lhs, rhs = m.group(1), m.group(2)
                for r in CAND_RE.findall(rhs):
                    if r not in k:
                        g.add(r)
                k.add(lhs)
                modified.add(lhs)
                continue
            m = DEF_VEC_ASSIGN_RE.match(line)
            if m:
                lhs, rhs = m.group(1), m.group(2)
                is_partial = "[" in line.split("=")[0]
                if is_partial and lhs not in k:
                    g.add(lhs)
                for r in CAND_RE.findall(rhs):
                    if r not in k:
                        g.add(r)
                if not is_partial:
                    k.add(lhs)
                modified.add(lhs)
                continue
            for r in CAND_RE.findall(line):
                if r not in k:
                    g.add(r)
            for wm in ANY_CTX_WRITE_RE.finditer(line):
                wreg = wm.group(1) or wm.group(2) or wm.group(3)
                if wreg:
                    modified.add(wreg)
        gen[bi] = g
        kill[bi] = k

    live_in = [set(g) for g in gen]
    changed = True
    iters = 0
    while changed and iters < nb * 8 + 32:
        changed = False
        iters += 1
        for bi in range(nb - 1, -1, -1):
            lo: Set[str] = set()
            for sc in succs[bi]:
                lo |= live_in[sc]
            li = gen[bi] | (lo - kill[bi])
            if li != live_in[bi]:
                live_in[bi] = li
                changed = True

    return live_in[0], modified, ref_counts


def rewrite_leaf(name: str, chunk: str, optout: Set[str], counts: dict) -> str:
    if not name.startswith("sub_") or name in optout or MARKER in chunk:
        return chunk
    # Must be a true leaf (no calls, no setjmp, no context_functions save/restore)
    if CALL_ANY_RE.search(chunk) or "daoSaved_[" in chunk or "DAO_NONARG_SYNC" in chunk:
        return chunk

    lines = chunk.split("\n")
    has_loop = "PPC_LOOP_BARRIER()" in chunk or any(
        re.match(r"^\s*(?:if \([^)]+\) )?goto loc_", l) for l in lines
    )
    entry_live, modified, ref_counts = analyze_leaf(lines)

    # Choose registers worth promoting:
    # - Always skip if only referenced 1 time and not in a loop (promoting would just add copy overhead)
    # - Cap total promoted regs per function to avoid A57 register-pressure spills (<= 14 scalar + <= 12 vec)
    min_refs = 2 if not has_loop else 1
    chosen = [r for r, c in ref_counts.items() if c >= min_refs and (r in modified or c >= 2)]
    if not chosen:
        return chunk

    # Prioritize by access count and cap to prevent spilling on Cortex-A57
    scalars = sorted([r for r in chosen if not r.startswith("v")], key=lambda r: (-ref_counts[r], r))[:12]
    vecs = sorted([r for r in chosen if r.startswith("v")], key=lambda r: (-ref_counts[r], r))[:10]
    promote = sorted(scalars + vecs)
    if not promote:
        return chunk

    prologue_idx = -1
    for i, line in enumerate(lines):
        if "PPC_FUNC_PROLOGUE();" in line:
            prologue_idx = i
            break
    if prologue_idx < 0:
        return chunk

    reg_re = re.compile(r"\bctx\.(" + "|".join(promote) + r")\b")
    # Build write-back statements for modified promoted regs
    wb_stmts = [f"DAO_LEAF_WB({r}, dao_lf_{r});" for r in promote if r in modified]
    wb_block = " ".join(wb_stmts)

    # Find closing brace of the function for fall-off-end write-back safety
    close_idx = -1
    for i in range(len(lines) - 1, -1, -1):
        if lines[i] == "}":
            close_idx = i
            break

    out_lines: List[str] = []
    for i, line in enumerate(lines):
        if i == prologue_idx:
            out_lines.append(line)
            for r in promote:
                ty = "VEC" if r.startswith("v") else "REG"
                # Always initialize from ctx.<r> so partial/conditional writes never clobber
                # the caller's ctx.<r> with zero on exit. GCC's dead-load elimination drops the
                # entry load whenever all paths overwrite the local before reading/writing back.
                out_lines.append(f"\tDAO_LEAF_LOCAL_{ty}_INIT(dao_lf_{r}, {r});")
            continue
        # Handle returns (both `\treturn;` and `if (...) return;`)
        if "return;" in line and not line.strip().startswith("//"):
            if wb_block:
                if line.strip() == "return;":
                    out_lines.append(f"\t{wb_block}")
                    out_lines.append(line)
                else:
                    # e.g. `\tif (cr0.eq) return;` -> `\tif (cr0.eq) { <wb> return; }`
                    new_l = reg_re.sub(r"dao_lf_\1", line)
                    out_lines.append(new_l.replace("return;", f"{{ {wb_block} return; }}"))
                continue
        if i == close_idx and wb_block:
            # If the function can fall off the end without an explicit return;, write back before `}`
            prev_stmt = ""
            for prev in reversed(out_lines):
                ps = prev.strip()
                if ps and not ps.startswith("//"):
                    prev_stmt = ps
                    break
            if prev_stmt not in ("return;", "__builtin_unreachable();") and not prev_stmt.startswith("goto "):
                out_lines.append(f"\t{wb_block}")
        new_l = reg_re.sub(r"dao_lf_\1", line)
        out_lines.append(new_l)

    counts["leaf_funcs"] += 1
    counts["regs_promoted"] += len(promote)
    counts["refs_promoted"] += sum(ref_counts[r] for r in promote)
    return "\n".join(out_lines)


def process_files(files: list[pathlib.Path], optout_path: Optional[pathlib.Path] = None) -> dict:
    optout = load_optout(optout_path)
    counts = {"leaf_funcs": 0, "regs_promoted": 0, "refs_promoted": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        new_chunks = [rewrite_leaf(name, ch, optout, counts) for name, ch in chunks]
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    optout = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else None
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files, optout)
    print(
        f"leaf_loop_locals: {c['leaf_funcs']:,} leaf funcs, {c['regs_promoted']:,} regs promoted "
        f"({c['refs_promoted']:,} ctx refs) in {c['files']} files"
    )


if __name__ == "__main__":
    main()
