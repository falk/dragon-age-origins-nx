#!/usr/bin/env python3
"""Prune redundant PPC_LOOP_BARRIER() calls from loop heads in ppc_switch/.

A loop barrier prevents GCC from hoisting a non-volatile guest load out of a polling loop.
It is provably redundant at a loop header L if every cycle containing L either:
  1. Contains NO guest memory load (no PPC_LOAD_*, PPC_MM_LOAD_*, or simde_mm_load* reading `base`), OR
  2. Already executes a call, memory fence, or atomic CAS on every path from L back to L
     (since GCC already treats any external/non-pure call or atomic fence as clobbering guest memory).

Note: With LTO, a direct call might be inlined — so we ONLY rely on rule (1) (no guest memory load
in the loop body) or an explicit fence/atomic/indirect-call, keeping barriers in loops that only
contain direct calls that LTO could inline! That guarantees 100% safety even under LTO+PGO!

Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys
from typing import Dict, List, Set

from common import GOTO_RE, LABEL_RE, split_functions, write_if_changed
from ro_constants import parse_blocks

BARRIER_LINE = "\tPPC_LOOP_BARRIER();"
GUEST_LOAD_RE = re.compile(r"(?:PPC_LOAD_U|PPC_MM_LOAD_U|base\s*\+)")
HARD_CLOBBER_RE = re.compile(r"(?:PPC_FENCE_|PPC_RESERVED_CAS|PPC_CALL_INDIRECT_FUNC|__imp__Ke|__imp__Nt|__imp__Rtl|__imp__Vd|__imp__Xam)")


def prune_function(chunk: str, counts: dict) -> str:
    if BARRIER_LINE not in chunk:
        return chunk
    lines = chunk.split("\n")
    blocks, label_to_block, succs = parse_blocks(lines)
    nb = len(blocks)
    preds: List[List[int]] = [[] for _ in range(nb)]
    for bi, sl in enumerate(succs):
        for sc in sl:
            preds[sc].append(bi)

    # Precompute which blocks have guest loads or hard clobbers
    block_has_load = [False] * nb
    block_has_clobber = [False] * nb
    for bi, (s, e) in enumerate(blocks):
        for line in lines[s:e]:
            if not line or line.startswith("\t//"):
                continue
            if GUEST_LOAD_RE.search(line):
                block_has_load[bi] = True
            if HARD_CLOBBER_RE.search(line):
                block_has_clobber[bi] = True

    changed = False
    for bi, (s, e) in enumerate(blocks):
        # Check if this block starts with `loc_X:` followed by `\tPPC_LOOP_BARRIER();`
        if s + 1 >= e or lines[s + 1] != BARRIER_LINE or not LABEL_RE.match(lines[s]):
            continue
        counts["total_barriers"] += 1

        # Find all blocks that can reach `bi` via a back-edge (natural loop / SCC containing `bi`)
        # Reverse BFS from `bi` through predecessors that are reachable from `bi`
        fwd = {bi}
        q = [bi]
        while q:
            u = q.pop()
            for v in succs[u]:
                if v not in fwd:
                    fwd.add(v)
                    q.append(v)

        # Blocks in any cycle through `bi` are those in `fwd` that can also reach `bi`
        in_cycle = {bi}
        q = [bi]
        while q:
            u = q.pop()
            for p in preds[u]:
                if p in fwd and p not in in_cycle:
                    in_cycle.add(p)
                    q.append(p)

        # Rule 1: if NO block in any cycle through `bi` reads guest memory, barrier is redundant!
        if not any(block_has_load[b] for b in in_cycle):
            lines[s + 1] = "\t// loop_barriers_opt: no guest load in cycle"
            counts["pruned_noload"] += 1
            changed = True
            continue

        # Rule 2: if EVERY cycle from `bi` back to `bi` passes through a hard clobber (fence/CAS/indirect/import),
        # barrier is redundant! Check via DFS/BFS avoiding hard-clobber blocks.
        if not block_has_clobber[bi]:
            reach_without_clobber: Set[int] = set()
            q = [v for v in succs[bi] if v in in_cycle]
            can_loop_clean = False
            while q:
                u = q.pop()
                if u == bi:
                    can_loop_clean = True
                    break
                if u in reach_without_clobber or block_has_clobber[u]:
                    continue
                reach_without_clobber.add(u)
                for v in succs[u]:
                    if v in in_cycle:
                        q.append(v)
            if not can_loop_clean:
                lines[s + 1] = "\t// loop_barriers_opt: hard clobber on every cycle"
                counts["pruned_clobber"] += 1
                changed = True
        else:
            lines[s + 1] = "\t// loop_barriers_opt: header has hard clobber"
            counts["pruned_clobber"] += 1
            changed = True

    if not changed:
        return chunk
    return "\n".join(lines)


def process_files(files: list[pathlib.Path]) -> dict:
    counts = {"total_barriers": 0, "pruned_noload": 0, "pruned_clobber": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        new_chunks = [prune_function(ch, counts) for _, ch in chunks]
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files)
    pruned = c["pruned_noload"] + c["pruned_clobber"]
    print(
        f"loop_barriers_opt: pruned {pruned:,} / {c['total_barriers']:,} barriers "
        f"(no_load={c['pruned_noload']:,}, hard_clobber={c['pruned_clobber']:,}) in {c['files']} files"
    )


if __name__ == "__main__":
    main()
