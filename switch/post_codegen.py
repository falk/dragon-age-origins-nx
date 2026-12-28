#!/usr/bin/env python3
"""Master post-codegen optimization pipeline for Switch guest code (ppc_switch/).

    switch/post_codegen.py <ppc_switch dir> [--repo <root>] [--ro-bin <image.bin> --ro-json <image.json>] [--optout <file>]

Runs all clean, idempotent, toggleable Python code-rewrite passes in dependency order:
  1. direct_calls      - unhooked sub_X -> __imp__sub_X (unlocks intra-TU & LTO inlining)
  2. rlwinm_opts       - 32-bit rotl64 -> single-instruction mask / shift / rotl32
  3. vec_fp_opts       - VectorMaskL -> rev64+ext, vsel -> bsl, fneg/fabs/fnabs -> native FP
  4. ro_constants      - CFG-aware immutable .rdata constant folding (if --ro-bin/--ro-json given)
  5. non_arg_locals    - whole-program audited localization of r0, r11, r12, f0
  6. leaf_loop_locals  - leaf-function localization of r3-r10, f1-f13, v0-v13, v32-v63
  7. fp_single_opts    - lfs->stfs copy pairs, proven-single float arithmetic & pure-single locals
  8. dead_ctx_defs     - intraprocedural dead ctx writes + provably-dead ctx.lr stores
  9. inline_memcalls   - inline constant-size small memcpy/memset (<= 64 bytes)
 10. loop_barriers_opt - prune provably redundant PPC_LOOP_BARRIER() calls
"""
from __future__ import annotations

import argparse
import pathlib
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / "codegen"))

import common
import dead_ctx_defs
import direct_calls
import fp_single_opts
import inline_memcalls
import leaf_loop_locals
import loop_barriers_opt
import non_arg_locals
import rlwinm_opts
import ro_constants
import vec_fp_opts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ppc_dir", type=pathlib.Path)
    ap.add_argument("--repo", type=pathlib.Path, default=pathlib.Path(__file__).resolve().parent.parent)
    ap.add_argument("--ro-bin", type=pathlib.Path, default=None)
    ap.add_argument("--ro-json", type=pathlib.Path, default=None)
    ap.add_argument("--optout", type=pathlib.Path, default=None)
    ap.add_argument("--prefix", type=str, default="")
    args = ap.parse_args()

    t0 = time.monotonic()
    ppc_dir = args.ppc_dir.resolve()
    repo_root = args.repo.resolve()
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    print(f"post_codegen: {len(files)} files in {ppc_dir}")

    # 1. direct_calls
    c = direct_calls.process_directory(ppc_dir, repo_root, prefix=args.prefix)
    print(f"  [1] direct_calls     : {c['direct']:,} direct, {c['kept']:,} weak ({c['hooked']} hooked)")

    # 2. rlwinm_opts
    c = rlwinm_opts.process_files(files)
    tot = c["mask_only"] + c["left_shift"] + c["right_shift"] + c["rotl32"] + c["zero"]
    print(f"  [2] rlwinm_opts      : {tot:,} simplified (mask={c['mask_only']:,}, shl={c['left_shift']:,}, shr={c['right_shift']:,}, rotl32={c['rotl32']:,})")

    # 3. vec_fp_opts
    c = vec_fp_opts.process_files(files)
    print(f"  [3] vec_fp_opts      : vec_swap={c['vec_swap']:,}, vsel={c['vsel']:,}, fctiwz={c['fctiwz']:,}, fneg={c['fneg']:,}, fabs={c['fabs']:,}, fnabs={c['fnabs']:,}")

    # 4. ro_constants
    if args.ro_bin and args.ro_json and args.ro_bin.exists() and args.ro_json.exists():
        ro = common.RoImage(args.ro_bin, args.ro_json)
        c = ro_constants.process_files(files, ro)
        tot = c["lfs"] + c["u8"] + c["u16"] + c["u32"] + c["u64"]
        print(f"  [4] ro_constants     : {tot:,} folded (lfs={c['lfs']:,}, u64={c['u64']:,}, u32={c['u32']:,}, u16={c['u16']:,}, u8={c['u8']:,})")
    else:
        print("  [4] ro_constants     : skipped (no --ro-bin/--ro-json)")

    # 5. non_arg_locals
    c = non_arg_locals.process_directory(ppc_dir, repo_root, prefix=args.prefix)
    print(f"  [5] non_arg_locals   : {c['funcs_rewritten']:,} funcs, {c['regs_localized']:,} regs, {c['refs_rewritten']:,} refs, {c['handovers']:,} handovers, {c['readbacks']:,} readbacks")

    # 6. leaf_loop_locals
    c = leaf_loop_locals.process_files(files, args.optout)
    print(f"  [6] leaf_loop_locals : {c['leaf_funcs']:,} leaves, {c['regs_promoted']:,} regs ({c['refs_promoted']:,} refs)")

    # 7. fp_single_opts
    c = fp_single_opts.process_files(files)
    print(f"  [7] fp_single_opts   : copy_pairs={c['copy_pairs']:,}, bin={c['sf_bin']:,}, fma={c['sf_fma']:,}, sqrt={c['sf_sqrt']:,}, fres={c['sf_fres']:,}, frsp={c['sf_frsp']:,}, pure_locals={c['pure_single_regs']:,} (ld={c['sf_loads']:,}, st={c['sf_stores']:,})")

    # 8. dead_ctx_defs
    c = dead_ctx_defs.process_directory(ppc_dir, repo_root, prefix=args.prefix)
    print(f"  [8] dead_ctx_defs    : dead_lr={c['dead_lr']:,}, dead_ctx={c['dead_ctx']:,} (lr_readers={c['lr_readers']:,}/{c['total_funcs']:,})")

    # 9. inline_memcalls
    c = inline_memcalls.process_files(files, prefix=args.prefix)
    print(f"  [9] inline_memcalls  : memcpy={c['memcpy']:,}, memset={c['memset']:,}")

    # 10. loop_barriers_opt
    c = loop_barriers_opt.process_files(files)
    pruned = c["pruned_noload"] + c["pruned_clobber"]
    print(f"  [10] loop_barriers   : pruned {pruned:,} / {c['total_barriers']:,} (no_load={c['pruned_noload']:,}, clobber={c['pruned_clobber']:,})")

    print(f"post_codegen: done in {time.monotonic() - t0:.1f}s")


if __name__ == "__main__":
    main()
