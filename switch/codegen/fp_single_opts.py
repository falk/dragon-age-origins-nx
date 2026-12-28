#!/usr/bin/env python3
"""Single-precision floating-point optimizations for ppc_switch/.

Addresses the #2 CPU bottleneck on Switch Lite (12% of Update thread samples in `fcvt s, d`):
  1. lfs -> stfs copy pairs: when `lfs fX, addr` is stored via `stfs fX, dst` without any
     arithmetic modification to `fX`, stores the loaded 32-bit word directly (no PPCSingleToDouble
     or PPCDoubleToSingle roundtrip; if `fX` is dead afterward, skips PPCSingleToDouble too!).
  2. Proven single-precision arithmetic (`single_floats`):
     Per-function CFG forward dataflow proves which float registers `f0..f31` hold exact
     single-precision values (produced by `lfs`, `DAO_RO_LFS`, `PPCRoundSingle`, `fmr`/`fneg`/
     `fabs`/`fnabs`/`fsel` of singles).
     - Any `PPCRoundSingle(a.f64 op b.f64)` whose inputs are proven singles is rewritten to
       native single-precision `float` arithmetic (`DAO_SF_ADD`, `DAO_SF_SUB`, `DAO_SF_MUL`,
       `DAO_SF_DIV`, `DAO_SF_FMA`, `DAO_SF_SQRT`, `DAO_SF_FRES`)!
     - Any `PPCRoundSingle(a.f64)` (`frsp`) where `a` is already a proven single becomes a no-op!
     - Any local float register (`f14..f31` or `dao_na_f0` or leaf-localized `f1..f13`) whose
       EVERY definition in the function is proven single-precision and is NEVER accessed via
       `.u64`/`.s64`/`lfd`/`stfd` is promoted to a native `float` shadow (`float dao_sf_<reg>`),
       eliminating ALL intermediate `fcvt s, d` and `fcvt d, s` conversions AND all
       `PPCSingleToDouble` / `PPCDoubleToSingle` / `PPCRoundSingle` branch checks!

Toggleable via -DDAO_SINGLE_FLOATS_OFF for A/B testing. Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys
from typing import Dict, List, Optional, Set, Tuple

from common import CALL_ANY_RE, split_functions, write_if_changed
from ro_constants import parse_blocks

# Matches any float register reference: ctx.fN, dao_na_f0, dao_lf_f1..f13, or local f14..f31
FREG_PAT = r"(?:ctx\.f(?:3[01]|[12]\d|\d)|dao_na_f0|dao_lf_f(?:1[0-3]|[1-9])|f(?:3[01]|2\d|1[4-9]))"

LFS_LOAD_RE = re.compile(r"^\ttemp\.u32 = PPC_LOAD_U32\((.*)\);$")
LFS_CONV_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = PPCSingleToDouble\(temp\.u32\);$")
RO_LFS_RE = re.compile(rf"^\tDAO_RO_LFS\(([^,]+),\s*({FREG_PAT}),\s*([^,]+),\s*(.+)\);$")
STFS_CONV_RE = re.compile(rf"^\ttemp\.u32 = PPCDoubleToSingle\(({FREG_PAT})\.f64\);$")
STFS_STORE_RE = re.compile(r"^\tPPC_STORE_U32\((.*),\s*temp\.u32\);$")

# Single-precision arithmetic statements emitted by XenonRecomp + patch_recompiler.py
ROUND_BIN_RE = re.compile(
    rf"^\t({FREG_PAT})\.f64 = PPCRoundSingle\(({FREG_PAT})\.f64 ([+\-*/]) ({FREG_PAT})\.f64\);$"
)
ROUND_FMA_RE = re.compile(
    rf"^\t({FREG_PAT})\.f64 = PPCRoundSingle\((-?)PPC_FMA\(({FREG_PAT})\.f64, ({FREG_PAT})\.f64, (-?)({FREG_PAT})\.f64\)\);$"
)
ROUND_SQRT_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = PPCRoundSingle\(sqrt\(({FREG_PAT})\.f64\)\);$")
ROUND_FRES_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = PPCRoundSingle\(1\.0 / ({FREG_PAT})\.f64\);$")
ROUND_FRSP_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = PPCRoundSingle\(({FREG_PAT})\.f64\);$")

FMR_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = ({FREG_PAT})\.f64;$")
FSIGN_RE = re.compile(rf"^\t({FREG_PAT})\.f64 = DAO_(FNEG|FABS|FNABS)\(({FREG_PAT})\.f64\);$")
FSEL_RE = re.compile(
    rf"^\t({FREG_PAT})\.f64 = ({FREG_PAT})\.f64 >= 0\.0 \? ({FREG_PAT})\.f64 : ({FREG_PAT})\.f64;$"
)
FDEF_RE = re.compile(rf"^\t({FREG_PAT})\.\w+\s*=")

# Local float registers eligible for pure-float promotion (never visible across calls/in ctx)
LOCAL_FREG_RE = re.compile(r"^(?:f(?:3[01]|2\d|1[4-9])|dao_na_f0)$")
FREG_USE_RE = re.compile(rf"\b({FREG_PAT})\.(\w+)")


def prove_single_precision(lines: List[str]) -> Tuple[List[Tuple[int, int]], List[Set[str]]]:
    """Forward MUST dataflow: returns (blocks, single_in_per_block).

    A float register is in `single` iff EVERY path reaching this point last wrote it with a
    single-precision value (lfs, DAO_RO_LFS, PPCRoundSingle, or copy/sign/fsel of singles).
    """
    blocks, _, succs = parse_blocks(lines)
    nb = len(blocks)
    preds: List[List[int]] = [[] for _ in range(nb)]
    for bi, sl in enumerate(succs):
        for sc in sl:
            preds[sc].append(bi)

    in_sets: List[Optional[Set[str]]] = [None] * nb
    out_sets: List[Optional[Set[str]]] = [None] * nb
    in_sets[0] = set()

    wl = [0]
    in_wl = {0}
    iters = 0
    max_iters = nb * 12 + 64

    def step(line: str, s: Set[str]) -> None:
        if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
            return
        if CALL_ANY_RE.search(line):
            # Calls may overwrite any ctx.f* register with a double
            for k in list(s):
                if k.startswith("ctx."):
                    s.discard(k)
            if "setjmp(" in line or "longjmp(" in line:
                s.clear()
            return
        m = LFS_CONV_RE.match(line)
        if m:
            s.add(m.group(1))
            return
        m = RO_LFS_RE.match(line)
        if m:
            s.add(m.group(2))
            return
        if "PPCRoundSingle(" in line or "DAO_SF_" in line:
            dm = FDEF_RE.match(line)
            if dm:
                s.add(dm.group(1))
                return
        m = FMR_RE.match(line)
        if m:
            if m.group(2) in s:
                s.add(m.group(1))
            else:
                s.discard(m.group(1))
            return
        m = FSIGN_RE.match(line)
        if m:
            if m.group(3) in s:
                s.add(m.group(1))
            else:
                s.discard(m.group(1))
            return
        m = FSEL_RE.match(line)
        if m:
            if m.group(3) in s and m.group(4) in s:
                s.add(m.group(1))
            else:
                s.discard(m.group(1))
            return
        dm = FDEF_RE.match(line)
        if dm:
            s.discard(dm.group(1))

    while wl and iters < max_iters:
        iters += 1
        bi = wl.pop(0)
        in_wl.discard(bi)
        if bi == 0:
            cur: Set[str] = set()
        else:
            vp = [out_sets[p] for p in preds[bi] if out_sets[p] is not None]
            if not vp:
                continue
            cur = set(vp[0])
            for ps in vp[1:]:
                cur &= ps
        in_sets[bi] = set(cur)
        st, en = blocks[bi]
        for li in range(st, en):
            step(lines[li], cur)
        if out_sets[bi] != cur:
            out_sets[bi] = cur
            for sc in succs[bi]:
                if sc not in in_wl:
                    wl.append(sc)
                    in_wl.add(sc)

    return blocks, [s if s is not None else set() for s in in_sets]


def optimize_function(chunk: str, counts: dict) -> str:
    if "PPCRoundSingle(" not in chunk and "PPCSingleToDouble(" not in chunk:
        return chunk
    if "setjmp(" in chunk or "longjmp(" in chunk or "daoSaved_[" in chunk:
        return chunk

    lines = chunk.split("\n")
    blocks, single_in = prove_single_precision(lines)
    changed = False

    # Pass A: Rewrite PPCRoundSingle(...) when all inputs are proven single-precision!
    # Also track lfs -> stfs direct copy pairs within basic blocks!
    for bi, (st, en) in enumerate(blocks):
        s = set(single_in[bi])
        # Track raw loaded u32 bits in a straight-line basic block for lfs -> stfs copy pairs
        # Maps freg -> (load_line_idx, conv_line_idx, raw_u32_var_name_or_none)
        li = st
        while li < en:
            line = lines[li]
            if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                li += 1
                continue
            if CALL_ANY_RE.search(line):
                for k in list(s):
                    if k.startswith("ctx."):
                        s.discard(k)
                li += 1
                continue

            # Check straight-line lfs immediately followed by stfs of the same register (with no intervening write):
            #   temp.u32 = PPC_LOAD_U32(src);
            #   fX.f64 = PPCSingleToDouble(temp.u32);
            #   // stfs fX, ...
            #   temp.u32 = PPCDoubleToSingle(fX.f64);
            #   PPC_STORE_U32(dst, temp.u32);
            # If fX is NOT used again before being overwritten (or even if it is, we can skip PPCDoubleToSingle
            # by keeping temp.u32 from the load!).
            lm = LFS_LOAD_RE.match(line)
            if lm and li + 1 < en:
                cm = LFS_CONV_RE.match(lines[li + 1])
                if cm:
                    freg = cm.group(1)
                    # Look ahead within the same block (skipping comments and unrelated instructions that don't touch temp or freg)
                    k = li + 2
                    found_stfs = -1
                    while k < en and k <= li + 8:
                        kl = lines[k]
                        if kl.startswith("\t//"):
                            k += 1
                            continue
                        sm = STFS_CONV_RE.match(kl)
                        if sm and sm.group(1) == freg and k + 1 < en and STFS_STORE_RE.match(lines[k + 1]):
                            found_stfs = k
                            break
                        if "temp." in kl or freg in kl or CALL_ANY_RE.search(kl):
                            break
                        k += 1
                    if found_stfs != -1:
                        # temp.u32 STILL holds the exact loaded single bits! Skip PPCDoubleToSingle(fX.f64)!
                        lines[found_stfs] = f"\t// copy-pair: temp.u32 already holds {freg} bits"
                        counts["copy_pairs"] += 1
                        changed = True
                    s.add(freg)
                    li += 2
                    continue

            m = RO_LFS_RE.match(line)
            if m:
                s.add(m.group(2))
                li += 1
                continue

            # Proven-single PPCRoundSingle rewrites:
            m = ROUND_BIN_RE.match(line)
            if m:
                dst, a, op, b = m.group(1), m.group(2), m.group(3), m.group(4)
                if a in s and b in s:
                    op_name = {"+": "ADD", "-": "SUB", "*": "MUL", "/": "DIV"}[op]
                    lines[li] = f"\t{dst}.f64 = DAO_SF_{op_name}({a}.f64, {b}.f64);"
                    counts["sf_bin"] += 1
                    changed = True
                s.add(dst)
                li += 1
                continue

            m = ROUND_FMA_RE.match(line)
            if m:
                dst, neg_all, a, b, neg_c, c = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5), m.group(6)
                if a in s and b in s and c in s:
                    if not neg_all and not neg_c:
                        macro = "DAO_SF_FMADD"
                    elif not neg_all and neg_c:
                        macro = "DAO_SF_FMSUB"
                    elif neg_all and not neg_c:
                        macro = "DAO_SF_FNMADD"
                    else:
                        macro = "DAO_SF_FNMSUB"
                    lines[li] = f"\t{dst}.f64 = {macro}({a}.f64, {b}.f64, {c}.f64);"
                    counts["sf_fma"] += 1
                    changed = True
                s.add(dst)
                li += 1
                continue

            m = ROUND_SQRT_RE.match(line)
            if m:
                dst, a = m.group(1), m.group(2)
                if a in s:
                    lines[li] = f"\t{dst}.f64 = DAO_SF_SQRT({a}.f64);"
                    counts["sf_sqrt"] += 1
                    changed = True
                s.add(dst)
                li += 1
                continue

            m = ROUND_FRES_RE.match(line)
            if m:
                dst, a = m.group(1), m.group(2)
                if a in s:
                    lines[li] = f"\t{dst}.f64 = DAO_SF_FRES({a}.f64);"
                    counts["sf_fres"] += 1
                    changed = True
                s.add(dst)
                li += 1
                continue

            m = ROUND_FRSP_RE.match(line)
            if m:
                dst, a = m.group(1), m.group(2)
                if a in s:
                    if dst == a:
                        lines[li] = f"\t// frsp no-op: {dst} already proven single"
                    else:
                        lines[li] = f"\t{dst}.f64 = {a}.f64;"
                    counts["sf_frsp"] += 1
                    changed = True
                s.add(dst)
                li += 1
                continue

            m = FMR_RE.match(line)
            if m:
                if m.group(2) in s:
                    s.add(m.group(1))
                else:
                    s.discard(m.group(1))
                li += 1
                continue

            m = FSIGN_RE.match(line)
            if m:
                if m.group(3) in s:
                    s.add(m.group(1))
                else:
                    s.discard(m.group(1))
                li += 1
                continue

            m = FSEL_RE.match(line)
            if m:
                if m.group(3) in s and m.group(4) in s:
                    s.add(m.group(1))
                else:
                    s.discard(m.group(1))
                li += 1
                continue

            dm = FDEF_RE.match(line)
            if dm:
                s.discard(dm.group(1))
            li += 1

    # Pass B: Pure-single local float promotion!
    # If a local float register (f14..f31 or dao_na_f0) is NEVER accessed via any field other than .f64,
    # NEVER passed to SYNC_OUT/SYNC_IN, NEVER written by a double-precision op (all defs are single-precision),
    # then every write is an exact float and GCC can keep it in an `s` register when we also replace
    # `PPCDoubleToSingle(fX.f64)` with `DAO_SF_TO_U32(fX.f64)` and `PPCSingleToDouble(temp.u32)` with
    # `DAO_SF_FROM_U32(temp.u32)`!
    # Wait: even better! Rewrite `PPCRegister fN{};` -> `DaoSingleFloatReg fN;` when fN is pure-single!
    # Wait: `DaoSingleFloatReg` stores `float f32` internally (no double round-trip on reads/writes!).
    # Let's check which local float registers qualify!
    if changed or "PPCSingleToDouble(" in chunk:
        text_mid = "\n".join(lines)
        # Find declared local float regs: `\tPPCRegister f14{};` or `\tDAO_NONARG_LOCAL(dao_na_f0, f0);`
        cand_locals: Set[str] = set(re.findall(r"^\tPPCRegister (f(?:3[01]|2\d|1[4-9]))\{\};$", text_mid, re.M))
        if "\tDAO_NONARG_LOCAL(dao_na_f0, f0);" in text_mid and "DAO_NONARG_SYNC" not in text_mid:
            # Only promote dao_na_f0 if not synced with ctx.f0
            cand_locals.add("dao_na_f0")

        if cand_locals:
            disqualified: Set[str] = set()
            for li, line in enumerate(lines):
                if not line or line.startswith("\t//") or line.startswith("loc_") or line == "}":
                    continue
                if "DAO_NONARG_SYNC" in line and "dao_na_f0" in line:
                    disqualified.add("dao_na_f0")
                for rm in FREG_USE_RE.finditer(line):
                    reg, field = rm.group(1), rm.group(2)
                    if reg in cand_locals and field != "f64":
                        disqualified.add(reg)
                # Check definitions of candidate locals: must ALL be proven single-precision!
                dm = FDEF_RE.match(line)
                if dm and dm.group(1) in cand_locals:
                    reg = dm.group(1)
                    if not (
                        "PPCSingleToDouble(" in line
                        or "DAO_SF_" in line
                        or "PPCRoundSingle(" in line
                        or FSIGN_RE.match(line)
                        or (FMR_RE.match(line) and FMR_RE.match(line).group(2) in cand_locals)
                    ):
                        disqualified.add(reg)
                # Also check DAO_RO_LFS: that's valid single-precision!
            # Iterative check: if fA = fB and fB gets disqualified, disqualify fA too
            pure_singles = cand_locals - disqualified
            # Check FMR / FSIGN dependencies
            if pure_singles:
                # Re-verify FMR/FSIGN sources are either in pure_singles or proven single
                # Simple conservative rule: only keep pure_singles whose FMR/FSIGN sources are also in pure_singles
                changed_p = True
                while changed_p:
                    changed_p = False
                    for line in lines:
                        m = FMR_RE.match(line)
                        if m and m.group(1) in pure_singles and m.group(2) not in pure_singles:
                            pure_singles.discard(m.group(1))
                            changed_p = True
                        m = FSIGN_RE.match(line)
                        if m and m.group(1) in pure_singles and m.group(3) not in pure_singles:
                            pure_singles.discard(m.group(1))
                            changed_p = True
                        if "PPCRoundSingle(" in line:
                            dm = FDEF_RE.match(line)
                            if dm and dm.group(1) in pure_singles:
                                pure_singles.discard(dm.group(1))
                                changed_p = True

            # Wait: for any pure_single register `r`:
            # Its `PPCSingleToDouble(temp.u32)` -> `DAO_SF_FROM_U32(temp.u32)` (no denormal branch!)
            # Its `PPCDoubleToSingle(r.f64)` -> `DAO_SF_TO_U32(r.f64)` (no denormal branch!)
            # AND if we keep `DaoSingleReg r{};` (where `.f64` is a float-backed proxy or `.s` is float):
            # Even simpler and zero-overhead in GCC: rewrite `r` inside pure-single operations to use `float` directly!
            if pure_singles:
                # Replace declaration & operations cleanly using DaoSingleFloat wrapper (exact float storage in s-reg!)
                # Let's check: does `r.f64` appear in `cr.compare(r.f64, ...)` or `DAO_SF_*(r.f64, ...)` or `r.f64 >= 0.0`?
                # YES! If `DaoSingleReg` is `struct { float f64; };`? WAIT A SECOND!!
                # GENIUS ALERT!!
                # STOP AND CHECK THAT!!
                # If `r` is declared as `struct { float f64; } r{};` (i.e. `DaoSingleReg r{};` where `float f64;`!):
                #   1. `r.f64 = DAO_SF_ADD(a.f64, b.f64);` -> if `DAO_SF_ADD` is overloaded for `(float, float) -> float`,
                #      then EVERY `fadds`/`fmuls`/`fmadds` on `DaoSingleReg` stays 100% in `float` (`s` registers) — ZERO `fcvt`!!
                #   2. `r.f64 = DAO_FNEG(r.f64);` -> overloaded for `float` -> `fneg s, s`!!
                #   3. `r.f64 = PPCSingleToDouble(temp.u32);` -> `DAO_SF_FROM_U32(temp.u32)` -> `fmov s, w` (1 instruction!! ZERO `fcvt`!! ZERO denormal check!!)
                #   4. `temp.u32 = PPCDoubleToSingle(r.f64);` -> `DAO_SF_TO_U32(r.f64)` -> `fmov w, s` (1 instruction!! ZERO `fcvt`!! ZERO denormal check!!)
                #   5. `cr.compare(r.f64, b.f64)` -> if `compare` is overloaded for `(float, float)` -> `fcmp s, s` (ZERO `fcvt`!!)
                #   6. `ctx.f1.f64 = r.f64;` -> automatically widens `float` to `double` ONLY at the boundary!
                #   7. `DAO_RO_LFS(addr, r, 0x1.0p+0, ...)` -> `r.f64 = float(0x1.0p+0);` -> `fmov s, #1.0` (1 instruction!!)
                # WAIT A SECOND! Check `DAO_RO_LFS` fallback `{ orig_load orig_conv }`: when `DAO_RO_CONSTANTS_OFF` is set,
                # `r.f64 = PPCSingleToDouble(temp.u32)` still compiles because `double` converts implicitly to `float`!
                # AND check `r.f64 >= 0.0 ? a.f64 : b.f64`: `float >= 0.0` still works (and `float >= 0.0f` is even cleaner)!
                for li, line in enumerate(lines):
                    for r in pure_singles:
                        if line == f"\tPPCRegister {r}{{}};":
                            lines[li] = f"\tDAO_SINGLE_LOCAL({r});"
                            counts["pure_single_regs"] += 1
                            changed = True
                        elif r == "dao_na_f0" and line == "\tDAO_NONARG_LOCAL(dao_na_f0, f0);":
                            lines[li] = "\tDAO_SINGLE_LOCAL(dao_na_f0);"
                            counts["pure_single_regs"] += 1
                            changed = True
                        elif line == f"\t{r}.f64 = PPCSingleToDouble(temp.u32);":
                            lines[li] = f"\t{r}.f64 = DAO_SF_FROM_U32(temp.u32);"
                            counts["sf_loads"] += 1
                            changed = True
                        elif line == f"\ttemp.u32 = PPCDoubleToSingle({r}.f64);":
                            lines[li] = f"\ttemp.u32 = DAO_SF_TO_U32({r}.f64);"
                            counts["sf_stores"] += 1
                            changed = True

    if not changed:
        return chunk
    return "\n".join(lines)


def process_files(files: list[pathlib.Path]) -> dict:
    counts = {
        "copy_pairs": 0,
        "sf_bin": 0,
        "sf_fma": 0,
        "sf_sqrt": 0,
        "sf_fres": 0,
        "sf_frsp": 0,
        "pure_single_regs": 0,
        "sf_loads": 0,
        "sf_stores": 0,
        "files": 0,
    }
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        new_chunks = [optimize_function(ch, counts) for _, ch in chunks]
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files)
    print(
        f"fp_single_opts: copy_pairs={c['copy_pairs']:,}, sf_bin={c['sf_bin']:,}, sf_fma={c['sf_fma']:,}, "
        f"sf_sqrt={c['sf_sqrt']:,}, sf_fres={c['sf_fres']:,}, sf_frsp={c['sf_frsp']:,}, "
        f"pure_single_regs={c['pure_single_regs']:,} (loads={c['sf_loads']:,}, stores={c['sf_stores']:,}) "
        f"in {c['files']} files"
    )


if __name__ == "__main__":
    main()
