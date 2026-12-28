#!/usr/bin/env python3
"""Rewrite unhooked guest-to-guest calls from weak `sub_X` aliases to direct `__imp__sub_X` calls.

Weak noinline aliases prevent GCC from inlining across calls (both intra-TU and under LTO).
Only functions hooked in runtime C/C++ sources (outside comments), external imports, and
direct self-recursive calls (which GCC could turn into a loop lacking PPC_LOOP_BARRIER)
stay on the weak `sub_X` alias.

Idempotent; writes only changed files.
"""
from __future__ import annotations

import pathlib
import re
import sys

from common import FUNC_IMPL_RE, find_hooked_functions, write_if_changed

CALL_RE = re.compile(r"(?<![\w])(sub_[0-9A-F]{8})\(ctx, base\)")
DECL_BEGIN = "// direct_calls.py: the recompiled functions, for direct calls\n"
DECL_END = "// direct_calls.py end\n"


def process_directory(ppc_dir: pathlib.Path, repo_root: pathlib.Path, prefix: str = "") -> dict:
    hooked = find_hooked_functions(repo_root, prefix=prefix)
    sources = sorted(ppc_dir.glob("ppc_recomp.*.cpp"))
    defined = set()
    for path in sources:
        for fn in FUNC_IMPL_RE.findall(path.read_text(encoding="utf-8")):
            if fn.startswith("sub_"):
                defined.add(fn)

    direct = kept = files = 0
    for path in sources:
        lines = path.read_text(encoding="utf-8").split("\n")
        current = None
        changed = False
        for i, line in enumerate(lines):
            hm = FUNC_IMPL_RE.match(line)
            if hm:
                current = hm.group(1)
                continue
            if "(ctx, base)" not in line:
                continue

            def repl(m: re.Match) -> str:
                nonlocal direct, kept, changed
                name = m.group(1)
                if name in hooked or name not in defined or name == current:
                    kept += 1
                    return m.group(0)
                direct += 1
                changed = True
                return f"__imp__{name}(ctx, base)"

            lines[i] = CALL_RE.sub(repl, line)
        if changed and write_if_changed(path, "\n".join(lines)):
            files += 1

    shared = ppc_dir / "ppc_recomp_shared.h"
    text = shared.read_text(encoding="utf-8")
    if DECL_BEGIN in text and DECL_END in text:
        text = text[: text.index(DECL_BEGIN)] + text[text.index(DECL_END) + len(DECL_END) :]
    decls = "".join(f'extern "C" PPC_FUNC(__imp__{name});\n' for name in sorted(defined))
    if write_if_changed(shared, text + DECL_BEGIN + decls + DECL_END):
        files += 1
    return {"direct": direct, "kept": kept, "hooked": len(hooked), "files": files}


def main():
    c = process_directory(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
    print(f"direct_calls: {c['direct']:,} direct, {c['kept']:,} kept weak ({c['hooked']} hooked) in {c['files']} files")


if __name__ == "__main__":
    main()
