#!/usr/bin/env python3
"""Simplify 32-bit rlwinm / rlwimi rotate-and-mask expressions in ppc_switch/.

XenonRecomp emits 32-bit rlwinm as:
    X.u64 = __builtin_rotateleft64(Y.u32 | (Y.u64 << 32), sh) & 0xMASK;
where MASK <= 0xFFFFFFFF and 0 <= sh < 32.
GCC lowers that 64-bit duplicated rotate to orr + ror + and (3 instructions).

For any 32-bit value y = Y.u32, rotating the duplicated 64-bit word (y | (y << 32))
left by sh (0 <= sh < 32) produces low 32 bits equal to rotl32(y, sh):
  - sh == 0:                      (y & mask)                    -> single AND
  - (mask & ((1 << sh) - 1)) == 0: uint32_t((y << sh) & mask)   -> LSL/UBFIZ + AND (or single UBFIZ)
  - (mask >> (32 - sh)) == 0:      ((y >> (32 - sh)) & mask)    -> LSR/UBFX (single instruction!)
  - otherwise (wrap-around):       (dao_rotl32(y, sh) & mask)   -> 32-bit ROR + AND

Mathematically bit-identical for all 2^32 inputs and all sh in [0, 31], mask in [0, 0xFFFFFFFF].
Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys

from common import write_if_changed

ROTL64_RE = re.compile(
    r"__builtin_rotateleft64\(\s*([A-Za-z0-9_.]+)\.u32\s*\|\s*\(\1\.u64\s*<<\s*32\)\s*,\s*(\d+)\s*\)\s*&\s*(0x[0-9A-Fa-f]+)"
)


def simplify_match(m: re.Match, counts: dict) -> str:
    reg = m.group(1)
    sh = int(m.group(2))
    mask = int(m.group(3), 16)
    if mask > 0xFFFFFFFF or sh < 0 or sh >= 32:
        counts["kept_64"] += 1
        return m.group(0)
    if mask == 0:
        counts["zero"] += 1
        return "0u"
    if sh == 0:
        counts["mask_only"] += 1
        return f"({reg}.u32 & 0x{mask:X}u)"
    if (mask & ((1 << sh) - 1)) == 0:
        counts["left_shift"] += 1
        if mask == ((0xFFFFFFFF << sh) & 0xFFFFFFFF):
            return f"uint32_t({reg}.u32 << {sh})"
        return f"(uint32_t({reg}.u32 << {sh}) & 0x{mask:X}u)"
    if (mask >> sh) == 0:
        counts["right_shift"] += 1
        rsh = 32 - sh
        if mask == (0xFFFFFFFF >> rsh):
            return f"({reg}.u32 >> {rsh})"
        return f"(({reg}.u32 >> {rsh}) & 0x{mask:X}u)"
    counts["rotl32"] += 1
    return f"(__builtin_rotateleft32({reg}.u32, {sh}) & 0x{mask:X}u)"


def process_files(files: list[pathlib.Path]) -> dict:
    counts = {"mask_only": 0, "left_shift": 0, "right_shift": 0, "rotl32": 0, "zero": 0, "kept_64": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        new_text = ROTL64_RE.sub(lambda m: simplify_match(m, counts), text)
        if write_if_changed(path, new_text):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files)
    total = c["mask_only"] + c["left_shift"] + c["right_shift"] + c["rotl32"] + c["zero"]
    print(f"rlwinm_opts: {total:,} rewritten "
          f"(mask={c['mask_only']:,}, shl={c['left_shift']:,}, shr={c['right_shift']:,}, "
          f"rotl32={c['rotl32']:,}, kept64={c['kept_64']:,}) in {c['files']} files")


if __name__ == "__main__":
    main()
