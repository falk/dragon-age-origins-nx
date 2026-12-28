#!/usr/bin/env python3
"""Inline constant-size small memcpy (sub_829CA7F0) and memset (sub_829CA750) calls in ppc_switch/.

When `r5` (byte count) is set to a small constant (0 < N <= 64) immediately before calling
`sub_829CA7F0` (memcpy) or `sub_829CA750` (memset), emits `DAO_INLINE_MEMCPY(N)` /
`DAO_INLINE_MEMSET(N)` so GCC lowers the copy/fill into 1-4 AArch64 LDP/STP instructions with
zero call overhead! Both routines preserve `ctx.r3` (return value = dest) and clobber only
volatile scratch registers (which callers don't rely on across a CRT call).

Toggleable via -DDAO_INLINE_MEMCALLS_OFF. Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys

from common import split_functions, write_if_changed

MEMCPY_CALLS = {"": "\tsub_829CA7F0(ctx, base);", "tu6": "\tsub_82A946D0(ctx, base);"}
MEMSET_CALLS = {"": "\tsub_829CA750(ctx, base);", "tu6": "\tsub_82A94630(ctx, base);"}
R5_CONST_RE = re.compile(r"^\tctx\.r5\.(?:s64|u64) = (\d+);$")
R5_TOUCH_RE = re.compile(r"\bctx\.r5\b")
MAX_INLINE_BYTES = 64


def rewrite_function(chunk: str, counts: dict, memcpy_call: str, memset_call: str) -> str:
    if memcpy_call not in chunk and memset_call not in chunk:
        return chunk
    lines = chunk.split("\n")
    changed = False
    for i, line in enumerate(lines):
        is_cpy = line == memcpy_call
        is_set = line == memset_call
        if not (is_cpy or is_set):
            continue
        # Scan backward within the same basic block (at most 12 lines) for the last assignment to ctx.r5
        size_val = None
        for k in range(i - 1, max(-1, i - 13), -1):
            kl = lines[k]
            if not kl or kl.startswith("\t//"):
                continue
            if kl.startswith("loc_") or "goto " in kl or "if (" in kl or "(ctx, base)" in kl or "PPC_CALL_INDIRECT" in kl:
                break
            m = R5_CONST_RE.match(kl)
            if m:
                size_val = int(m.group(1))
                break
            if R5_TOUCH_RE.search(kl):
                break
        if size_val is not None and 0 < size_val <= MAX_INLINE_BYTES:
            if is_cpy:
                lines[i] = f"\tDAO_INLINE_MEMCPY({size_val});"
                counts["memcpy"] += 1
            else:
                lines[i] = f"\tDAO_INLINE_MEMSET({size_val});"
                counts["memset"] += 1
            changed = True
    if not changed:
        return chunk
    return "\n".join(lines)


def process_files(files: list[pathlib.Path], prefix: str = "") -> dict:
    memcpy_call = MEMCPY_CALLS.get(prefix, MEMCPY_CALLS[""])
    memset_call = MEMSET_CALLS.get(prefix, MEMSET_CALLS[""])
    counts = {"memcpy": 0, "memset": 0, "files": 0}
    for path in files:
        text = path.read_text(encoding="utf-8")
        hdr, chunks = split_functions(text)
        new_chunks = [rewrite_function(ch, counts, memcpy_call, memset_call) for _, ch in chunks]
        if write_if_changed(path, hdr + "".join(new_chunks)):
            counts["files"] += 1
    return counts


def main():
    ppc_dir = pathlib.Path(sys.argv[1])
    files = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    c = process_files(files)
    print(f"inline_memcalls: memcpy={c['memcpy']:,}, memset={c['memset']:,} in {c['files']} files")


if __name__ == "__main__":
    main()
