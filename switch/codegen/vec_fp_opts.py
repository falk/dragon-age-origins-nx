#!/usr/bin/env python3
"""Vector byte-swap, vsel, and IEEE FP sign-op rewrites for AArch64 NEON/FP in ppc_switch/.

1. VectorMaskL full 16-byte reverse (simde_mm_shuffle_epi8(EXPR, VectorMaskL)) -> DAO_VEC_BYTESWAP(EXPR)
   Replaces 16-byte table load + tbl with rev64 + ext (2 single-cycle NEON insns, 0 memory traffic).
2. vsel (simde_mm_or_si128(andnot(C, A), and(C, B))) -> DAO_VSEL(C, A, B)
   Guaranteed single NEON BSL instruction.
3. fneg / fabs / fnabs bitwise XOR/AND/OR on union .u64 -> native FP -x / std::fabs(x) / -std::fabs(x)
   Eliminates FP<->INT domain crossings (fmov x,d; eor; fmov d,x -> single fneg/fabs d,d).
   On AArch64, fneg/fabs flip/clear bit 63 in-place, bit-identical even for NaN and +/-0.

Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys

from common import write_if_changed

# Exact 16-byte reverse pattern (only bare VectorMaskL, never VectorMaskL + offset).
VEC_SWAP_SUFFIX = ", simde_mm_load_si128((simde__m128i*)VectorMaskL))"
VEC_SWAP_PREFIX = "simde_mm_shuffle_epi8("

LOAD_SI128 = r"simde_mm_load_si128\(\(simde__m128i\*\)[^)]+\)"
VSEL_RE = re.compile(
    rf"simde_mm_or_si128\("
    rf"simde_mm_andnot_si128\(({LOAD_SI128}),\s*({LOAD_SI128})\),\s*"
    rf"simde_mm_and_si128\(\1,\s*({LOAD_SI128})\)\)"
)
FCTIWZ_RE = re.compile(
    r"\(([A-Za-z0-9_.]+)\.f64 > double\(INT_MAX\)\) \? INT_MAX : simde_mm_cvttsd_si32\(simde_mm_load_sd\(&\1\.f64\)\)"
)
FCTIDZ_RE = re.compile(
    r"\(([A-Za-z0-9_.]+)\.f64 > double\(LLONG_MAX\)\) \? LLONG_MAX : simde_mm_cvttsd_si64\(simde_mm_load_sd\(&\1\.f64\)\)"
)
FCTID_RE = re.compile(
    r"\(([A-Za-z0-9_.]+)\.f64 > double\(LLONG_MAX\)\) \? LLONG_MAX : simde_mm_cvtsd_si64\(simde_mm_load_sd\(&\1\.f64\)\)"
)

FNEG_RE = re.compile(r"^(\t// fneg [^\n]+\n)\t([A-Za-z0-9_.]+)\.u64 = ([A-Za-z0-9_.]+)\.u64 \^ 0x8000000000000000;$", re.M)
FABS_RE = re.compile(r"^(\t// fabs [^\n]+\n)\t([A-Za-z0-9_.]+)\.u64 = ([A-Za-z0-9_.]+)\.u64 & ~0x8000000000000000;$", re.M)
FNABS_RE = re.compile(r"^(\t// fnabs [^\n]+\n)\t([A-Za-z0-9_.]+)\.u64 = ([A-Za-z0-9_.]+)\.u64 \| 0x8000000000000000;$", re.M)


def rewrite_vec_swaps(text: str) -> tuple[str, int]:
    """Replace simde_mm_shuffle_epi8(INNER, simde_mm_load_si128((simde__m128i*)VectorMaskL)) with DAO_VEC_BYTESWAP(INNER)."""
    if VEC_SWAP_SUFFIX not in text:
        return text, 0
    out = []
    pos = 0
    count = 0
    n = len(text)
    while pos < n:
        idx = text.find(VEC_SWAP_PREFIX, pos)
        if idx == -1:
            out.append(text[pos:])
            break
        # Find matching ')' for this simde_mm_shuffle_epi8(
        arg_start = idx + len(VEC_SWAP_PREFIX)
        depth = 1
        j = arg_start
        while j < n and depth > 0:
            ch = text[j]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            j += 1
        if depth == 0:
            call_end = j  # index right after closing ')'
            inner_full = text[arg_start : call_end - 1]
            # Check if inner_full ends with ", simde_mm_load_si128((simde__m128i*)VectorMaskL)"
            suffix_no_close = VEC_SWAP_SUFFIX[:-1]
            if inner_full.endswith(suffix_no_close):
                inner_expr = inner_full[: -len(suffix_no_close)]
                # Recurse on inner_expr just in case (unlikely to nest)
                inner_expr, sub_cnt = rewrite_vec_swaps(inner_expr)
                out.append(text[pos:idx])
                out.append(f"DAO_VEC_BYTESWAP({inner_expr})")
                pos = call_end
                count += 1 + sub_cnt
                continue
        out.append(text[pos : idx + len(VEC_SWAP_PREFIX)])
        pos = idx + len(VEC_SWAP_PREFIX)
    return "".join(out), count


def process_files(files: list[pathlib.Path]) -> dict:
    counts = {"vec_swap": 0, "vsel": 0, "fctiwz": 0, "fneg": 0, "fabs": 0, "fnabs": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        new_text, n_swap = rewrite_vec_swaps(text)
        counts["vec_swap"] += n_swap

        new_text, n_vsel = VSEL_RE.subn(r"DAO_VSEL(\1, \2, \3)", new_text)
        counts["vsel"] += n_vsel

        new_text, n_fct = FCTIWZ_RE.subn(r"DAO_FCTIWZ(\1.f64)", new_text)
        new_text, n_fctdz = FCTIDZ_RE.subn(r"DAO_FCTIDZ(\1.f64)", new_text)
        new_text, n_fctd = FCTID_RE.subn(r"DAO_FCTID(\1.f64)", new_text)
        counts["fctiwz"] += n_fct + n_fctdz + n_fctd

        new_text, n_fneg = FNEG_RE.subn(r"\1\t\2.f64 = DAO_FNEG(\3.f64);", new_text)
        counts["fneg"] += n_fneg

        new_text, n_fabs = FABS_RE.subn(r"\1\t\2.f64 = DAO_FABS(\3.f64);", new_text)
        counts["fabs"] += n_fabs

        new_text, n_fnabs = FNABS_RE.subn(r"\1\t\2.f64 = DAO_FNABS(\3.f64);", new_text)
        counts["fnabs"] += n_fnabs

        if write_if_changed(path, new_text):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files)
    print(f"vec_fp_opts: vec_swap={c['vec_swap']:,}, vsel={c['vsel']:,}, fctiwz={c['fctiwz']:,}, "
          f"fneg={c['fneg']:,}, fabs={c['fabs']:,}, fnabs={c['fnabs']:,} in {c['files']} files")


if __name__ == "__main__":
    main()
