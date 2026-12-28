#!/usr/bin/env python3
"""Whole-program audited localization of non-argument volatile registers (r0, r11, r12, f0) in ppc_switch/.

In the Xbox 360 PPC ABI, r0, r11, r12, and f0 are volatile scratch registers that do not pass
normal arguments or return values, yet XenonRecomp keeps them in `ctx` (~1.34M ctx memory accesses
in Dragon Age: Origins!). Only a small fraction of functions (e.g. __chkstk taking size in r12,
MSVC EH funclets reading parent frame in r12, __save/__rest helpers, split continuations) read
one on entry or return a value in one.

This pass performs an exact whole-program CFG + call-graph audit:
  1. Computes for every function `entry_reads[fn]` (which of r0/r11/r12/f0 may be read before
     being written along any CFG path, propagated to fixed point across calls/tail-calls).
  2. Computes for every function `read_after_call[callee]` (if any caller reads r0/r11/r12/f0
     after calling `callee` before writing it, `callee` may return a value in it).
  3. Any function that calls setjmp/longjmp, is hooked in runtime C++, or is a context_function
     that saves/restores ctx conservatively keeps affected registers in `ctx`.
  4. For every safe (fn, reg), declares a local `PPCRegister l_<reg>{};` (toggleable/poisonable
     via DAO_NONARG_LOCAL_INIT) and rewrites `ctx.<reg>` -> `l_<reg>`.
  5. At any call site where the callee is in `entry_reads` (or is an indirect/import/hook call)
     and `l_<reg>` has been written on a path reaching the call, emits `ctx.<reg> = l_<reg>;`
     right before the call (and `l_<reg> = ctx.<reg>;` after if `callee` is in `read_after_call`).

Idempotent; writes only changed files.
"""
from __future__ import annotations

import collections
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

REGS = ("r0", "r11", "r12", "f0")
REG_SET = set(REGS)
CTX_REG_RE = re.compile(r"\bctx\.(r0|r11|r12|f0)\b")
DEF_LINE_RE = re.compile(r"^\tctx\.(r0|r11|r12|f0)\.\w+\s*=\s*(.*);$")
DAO_RO_LFS_RE = re.compile(r"^\tDAO_RO_LFS\([^,]+,\s*ctx\.(f0),")
MARKER_PREFIX = "DAO_NONARG_LOCAL("


def analyze_function(name: str, chunk: str, all_defined: Set[str]):
    """Return (direct_entry_reads, may_pass_to_callees, has_indirect_or_ext_before_def, post_call_reads, used_regs, is_special)."""
    lines = chunk.split("\n")
    used = set(CTX_REG_RE.findall(chunk))
    if not used:
        return set(), {}, set(), {}, {}, set(), False
    if not name.startswith("sub_") or "setjmp(" in chunk or "longjmp(" in chunk or "daoSaved_[" in chunk:
        return set(used), {}, set(used), {}, {}, used, True

    blocks, _, succs = parse_blocks(lines)
    nb = len(blocks)

    # First: standard backward liveness for ctx.{r0,r11,r12,f0}
    # At calls: we want to know TWO things:
    # (A) For entry_reads: does a register reach entry BEFORE being defined?
    #     Also, if a direct call to `callee` happens before `reg` is defined, `fn` passes `reg` through to `callee`.
    # (B) For post_call_reads: right after a call to `callee`, is `reg` live (read before redefined)?
    gen = [set() for _ in range(nb)]
    kill = [set() for _ in range(nb)]
    # Per block, record (line_idx, kind, target_or_none) for calls
    block_calls: List[List[Tuple[int, Optional[str]]]] = [[] for _ in range(nb)]

    for bi, (s, e) in enumerate(blocks):
        g: Set[str] = set()
        k: Set[str] = set()
        for li in range(s, e):
            line = lines[li]
            if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                continue
            m = DEF_LINE_RE.match(line)
            if m:
                lhs, rhs = m.group(1), m.group(2)
                for r in CTX_REG_RE.findall(rhs):
                    if r not in k:
                        g.add(r)
                k.add(lhs)
                continue
            rm = DAO_RO_LFS_RE.match(line)
            if rm:
                # Defines f0 without reading f0
                k.add(rm.group(1))
                continue
            # Check calls
            if CALL_ANY_RE.search(line):
                dm = DIRECT_CALL_RE.search(line)
                if dm and dm.group(1) in all_defined:
                    block_calls[bi].append((li, dm.group(1)))
                else:
                    block_calls[bi].append((li, None))
                # Calls might read registers via arguments/passthrough (handled in fixed point),
                # do not add to `k` here because we want to detect post-call reads!
                for r in CTX_REG_RE.findall(line):
                    if r not in k:
                        g.add(r)
                continue
            for r in CTX_REG_RE.findall(line):
                if r not in k:
                    g.add(r)
        gen[bi] = g
        kill[bi] = k

    # Backward liveness without call kills -> exact live_in at every block
    live_in = [set(g) for g in gen]
    live_out = [set() for _ in range(nb)]
    changed = True
    iters = 0
    while changed and iters < nb * 8 + 32:
        changed = False
        iters += 1
        for bi in range(nb - 1, -1, -1):
            lo: Set[str] = set()
            for sc in succs[bi]:
                lo |= live_in[sc]
            live_out[bi] = lo
            li_set = gen[bi] | (lo - kill[bi])
            if li_set != live_in[bi]:
                live_in[bi] = li_set
                changed = True

    direct_entry_reads = set(live_in[0])

    # Compute post-call live registers AND which callees can reach function exit without redefining a reg
    # (for transitive propagation of `returns_reg` across tail/nested calls).
    post_call_reads: Dict[Optional[str], Set[str]] = collections.defaultdict(set)
    may_ret_from: Dict[str, Set[str]] = collections.defaultdict(set)
    # Backward MUST-def to exit: a reg is in must_def_after[bi] iff EVERY path from end of bi to exit defines it.
    # Equivalently, may_reach_exit_undef[bi] = regs that may reach exit without being defined after bi.
    undef_out: List[Set[str]] = [set(REG_SET) if not succs[bi] else set() for bi in range(nb)]
    undef_in: List[Set[str]] = [set() for _ in range(nb)]
    ch_u = True
    it_u = 0
    while ch_u and it_u < nb * 8 + 32:
        ch_u = False
        it_u += 1
        for bi in range(nb - 1, -1, -1):
            uo: Set[str] = set(REG_SET) if not succs[bi] else set()
            for sc in succs[bi]:
                uo |= undef_in[sc]
            undef_out[bi] = uo
            ui = uo - kill[bi]
            if ui != undef_in[bi]:
                undef_in[bi] = ui
                ch_u = True

    for bi, (s, e) in enumerate(blocks):
        if not block_calls[bi]:
            continue
        live = set(live_out[bi])
        undef = set(undef_out[bi])
        call_map = {li: tgt for li, tgt in block_calls[bi]}
        for li in range(e - 1, s - 1, -1):
            line = lines[li]
            if li in call_map:
                tgt = call_map[li]
                if live:
                    post_call_reads[tgt] |= live
                if tgt is not None and undef:
                    may_ret_from[tgt] |= undef
                continue
            if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                continue
            if "return;" in line:
                undef |= REG_SET
            m = DEF_LINE_RE.match(line)
            if m:
                lhs, rhs = m.group(1), m.group(2)
                live.discard(lhs)
                undef.discard(lhs)
                live.update(CTX_REG_RE.findall(rhs))
                continue
            rm = DAO_RO_LFS_RE.match(line)
            if rm:
                live.discard(rm.group(1))
                undef.discard(rm.group(1))
                continue
            live.update(CTX_REG_RE.findall(line))

    # Forward must-def analysis: for each call, which regs might NOT have been defined before the call?
    # Those are passthroughs from fn's entry to the callee!
    must_def_in: List[Optional[Set[str]]] = [None] * nb
    must_def_out: List[Optional[Set[str]]] = [None] * nb
    must_def_in[0] = set()
    preds: List[List[int]] = [[] for _ in range(nb)]
    for bi, sl in enumerate(succs):
        for sc in sl:
            preds[sc].append(bi)
    wl = [0]
    in_wl = {0}
    iters = 0
    while wl and iters < nb * 8 + 32:
        iters += 1
        bi = wl.pop(0)
        in_wl.discard(bi)
        if bi == 0:
            cur = set()
        else:
            vp = [must_def_out[p] for p in preds[bi] if must_def_out[p] is not None]
            if not vp:
                continue
            cur = set(vp[0])
            for pset in vp[1:]:
                cur &= pset
        must_def_in[bi] = set(cur)
        cur |= kill[bi]
        if must_def_out[bi] != cur:
            must_def_out[bi] = cur
            for sc in succs[bi]:
                if sc not in in_wl:
                    wl.append(sc)
                    in_wl.add(sc)

    may_pass: Dict[str, Set[str]] = collections.defaultdict(set)
    ext_before_def: Set[str] = set()
    for bi, (s, e) in enumerate(blocks):
        if not block_calls[bi] or must_def_in[bi] is None:
            continue
        defined = set(must_def_in[bi])
        call_map = {li: tgt for li, tgt in block_calls[bi]}
        for li in range(s, e):
            line = lines[li]
            if li in call_map:
                unwritten = REG_SET - defined
                tgt = call_map[li]
                if tgt is None:
                    ext_before_def |= unwritten
                else:
                    may_pass[tgt] |= unwritten
                continue
            m = DEF_LINE_RE.match(line)
            if m:
                defined.add(m.group(1))
            else:
                rm = DAO_RO_LFS_RE.match(line)
                if rm:
                    defined.add(rm.group(1))

    return direct_entry_reads, may_pass, ext_before_def, post_call_reads, may_ret_from, used, False


def rewrite_function(
    name: str,
    chunk: str,
    local_regs: Set[str],
    entry_reads: Dict[str, Set[str]],
    returns_reg: Dict[str, Set[str]],
    hooked: Set[str],
    all_defined: Set[str],
    counts: dict,
) -> str:
    if not local_regs or MARKER_PREFIX in chunk:
        return chunk
    lines = chunk.split("\n")
    # Find PPC_FUNC_PROLOGUE(); line
    prologue_idx = -1
    for i, line in enumerate(lines):
        if "PPC_FUNC_PROLOGUE();" in line:
            prologue_idx = i
            break
    if prologue_idx < 0:
        return chunk

    # Forward may-def analysis on local_regs so we only emit ctx.<r> = l_<r> before a call if l_<r> could be written!
    blocks, _, succs = parse_blocks(lines)
    nb = len(blocks)
    preds: List[List[int]] = [[] for _ in range(nb)]
    for bi, sl in enumerate(succs):
        for sc in sl:
            preds[sc].append(bi)
    may_def_in: List[Set[str]] = [set() for _ in range(nb)]
    may_def_out: List[Set[str]] = [set() for _ in range(nb)]
    wl = [0]
    in_wl = {0}
    iters = 0
    while wl and iters < nb * 8 + 32:
        iters += 1
        bi = wl.pop(0)
        in_wl.discard(bi)
        cur: Set[str] = set()
        for p in preds[bi]:
            cur |= may_def_out[p]
        may_def_in[bi] = set(cur)
        s, e = blocks[bi]
        for li in range(s, e):
            line = lines[li]
            if CALL_ANY_RE.search(line):
                dm = DIRECT_CALL_RE.search(line)
                callee = dm.group(1) if dm else None
                if callee and callee in all_defined and callee not in hooked:
                    cur |= returns_reg.get(callee, set()) & local_regs
                continue
            m = DEF_LINE_RE.match(line)
            if m and m.group(1) in local_regs:
                cur.add(m.group(1))
            else:
                rm = DAO_RO_LFS_RE.match(line)
                if rm and rm.group(1) in local_regs:
                    cur.add(rm.group(1))
        if may_def_out[bi] != cur:
            may_def_out[bi] = cur
            for sc in succs[bi]:
                if sc not in in_wl:
                    wl.append(sc)
                    in_wl.add(sc)

    reg_re = re.compile(r"\bctx\.(" + "|".join(sorted(local_regs)) + r")\b")
    out_lines: List[str] = []
    # Map line index -> block start for tracking written locals accurately
    line_to_block_in: Dict[int, Set[str]] = {}
    for bi, (s, _) in enumerate(blocks):
        line_to_block_in[s] = may_def_in[bi]

    written: Set[str] = set()
    for li, line in enumerate(lines):
        if li in line_to_block_in:
            written = set(line_to_block_in[li])
        if li == prologue_idx:
            out_lines.append(line)
            for r in sorted(local_regs):
                out_lines.append(f"\tDAO_NONARG_LOCAL(dao_na_{r}, {r});")
            continue

        # Handle call sites needing handover to ctx or readback from ctx
        if CALL_ANY_RE.search(line):
            dm = DIRECT_CALL_RE.search(line)
            callee = dm.group(1) if dm else None
            if callee and callee in all_defined and callee not in hooked:
                need_out = returns_reg.get(callee, set()) & local_regs
                # Sync out any written local that the callee reads on entry OR that we will sync back in
                # (in case the callee preserves ctx.<r> on some or all paths instead of overwriting it!).
                need_in = ((entry_reads.get(callee, set()) | need_out) & local_regs) & written
            else:
                # Indirect call, import, or hook: hand over any local that was written
                # (only r12 for indirect/hooks? Conservatively hand over any written local among local_regs)
                need_in = local_regs & written
                need_out = set()  # We already keep any reg read after an unknown call in ctx!

            # Rewrite any ctx.<reg> inside the call line itself (e.g. PPC_CALL_INDIRECT_FUNC(ctx.r12.u32))
            rewritten_call = reg_re.sub(r"dao_na_\1", line)
            for r in sorted(need_in):
                out_lines.append(f"\tDAO_NONARG_SYNC_OUT({r}, dao_na_{r});")
                counts["handovers"] += 1
            out_lines.append(rewritten_call)
            for r in sorted(need_out):
                out_lines.append(f"\tDAO_NONARG_SYNC_IN(dao_na_{r}, {r});")
                written.add(r)
                counts["readbacks"] += 1
            continue

        # Update written set before rewriting
        m = DEF_LINE_RE.match(line)
        if m and m.group(1) in local_regs:
            written.add(m.group(1))
        else:
            rm = DAO_RO_LFS_RE.match(line)
            if rm and rm.group(1) in local_regs:
                written.add(rm.group(1))

        new_line = reg_re.sub(r"dao_na_\1", line)
        if new_line != line:
            counts["refs_rewritten"] += len(reg_re.findall(line))
        out_lines.append(new_line)

    counts["funcs_rewritten"] += 1
    counts["regs_localized"] += len(local_regs)
    return "\n".join(out_lines)


def process_directory(ppc_dir: pathlib.Path, repo_root: pathlib.Path, prefix: str = "") -> dict:
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    hooked = find_hooked_functions(repo_root, prefix=prefix)

    # Pass 1: parse all files and analyze each function
    parsed: List[Tuple[pathlib.Path, str, List[Tuple[str, str]]]] = []
    all_defined: Set[str] = set()
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        parsed.append((path, hdr, chunks))
        for name, _ in chunks:
            all_defined.add(name)

    entry_reads: Dict[str, Set[str]] = {}
    may_pass_map: Dict[str, Dict[str, Set[str]]] = {}
    may_ret_map: Dict[str, Dict[str, Set[str]]] = {}
    used_map: Dict[str, Set[str]] = {}
    special_funcs: Set[str] = set()
    returns_reg: Dict[str, Set[str]] = collections.defaultdict(set)
    # If a caller reads reg after an indirect/external/hooked call, keep that reg in ctx for that caller!
    caller_keep_post_ext: Dict[str, Set[str]] = collections.defaultdict(set)

    for _, _, chunks in parsed:
        for name, ch in chunks:
            er, mp, ext_bd, pcr, mrf, used, is_spec = analyze_function(name, ch, all_defined)
            entry_reads[name] = set(er)
            if name in hooked or is_spec:
                entry_reads[name] |= set(REGS)
                special_funcs.add(name)
            may_pass_map[name] = mp
            may_ret_map[name] = mrf
            used_map[name] = used
            for tgt, regs in pcr.items():
                if tgt is None or tgt in hooked or tgt not in all_defined:
                    caller_keep_post_ext[name] |= regs
                else:
                    returns_reg[tgt] |= regs

    # Fixed point on entry_reads across call/tail-call passthroughs
    changed = True
    iters = 0
    while changed and iters < 32:
        changed = False
        iters += 1
        for name, mp in may_pass_map.items():
            er = entry_reads[name]
            for callee, unwritten in mp.items():
                prop = entry_reads.get(callee, set()) & unwritten
                if prop - er:
                    er |= prop
                    changed = True

    # Fixed point on returns_reg across nested/tail calls that can reach return without redefining reg
    changed = True
    iters = 0
    while changed and iters < 32:
        changed = False
        iters += 1
        for name, mrf in may_ret_map.items():
            rr = returns_reg.get(name, set())
            if not rr:
                continue
            for callee, undef_regs in mrf.items():
                prop = rr & undef_regs
                if prop - returns_reg[callee]:
                    returns_reg[callee] |= prop
                    changed = True

    # If a callee returns a register in `returns_reg[callee]`, keep that register in ctx inside `callee`
    # so its normal writes go straight to ctx and its caller can read it back!
    keep_in_ctx: Dict[str, Set[str]] = {}
    for name in all_defined:
        k = set(entry_reads.get(name, set()))
        k |= returns_reg.get(name, set())
        k |= caller_keep_post_ext.get(name, set())
        if name in special_funcs:
            k |= set(REGS)
        keep_in_ctx[name] = k

    counts = {
        "funcs_rewritten": 0,
        "regs_localized": 0,
        "refs_rewritten": 0,
        "handovers": 0,
        "readbacks": 0,
        "kept_r11": sum(1 for k in keep_in_ctx.values() if "r11" in k),
        "kept_r12": sum(1 for k in keep_in_ctx.values() if "r12" in k),
        "kept_f0": sum(1 for k in keep_in_ctx.values() if "f0" in k),
        "kept_r0": sum(1 for k in keep_in_ctx.values() if "r0" in k),
        "files": 0,
    }

    for path, hdr, chunks in parsed:
        new_chunks = []
        for name, ch in chunks:
            local_regs = used_map[name] - keep_in_ctx[name]
            new_chunks.append(
                rewrite_function(name, ch, local_regs, entry_reads, returns_reg, hooked, all_defined, counts)
            )
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1

    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    repo_root = pathlib.Path(sys.argv[2])
    c = process_directory(ppc_dir, repo_root)
    print(
        f"non_arg_locals: {c['funcs_rewritten']:,} funcs, {c['regs_localized']:,} regs localized, "
        f"{c['refs_rewritten']:,} ctx refs removed, {c['handovers']:,} handovers, {c['readbacks']:,} readbacks "
        f"(kept: r0={c['kept_r0']}, r11={c['kept_r11']}, r12={c['kept_r12']}, f0={c['kept_f0']}) in {c['files']} files"
    )


if __name__ == "__main__":
    main()
