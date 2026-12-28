#!/usr/bin/env python3
"""Turns guest-to-guest calls of unhooked functions into direct calls of __imp__sub_X (ppc_switch/).

    switch/direct_calls.py <ppc_switch dir> <repo root>

Every generated call goes through sub_X, a weak noinline alias of __imp__sub_X so a runtime hook
(GAME_HOOK) can replace it; that also keeps GCC from inlining any callee. Functions a hook names
in the runtime's sources keep the alias; indirect calls (the function table) are unchanged.
Run after every code generation and after adding a hook. Idempotent; writes only changed files.
"""
import pathlib
import re
import sys

CALL = re.compile(r"(?<![\w])(sub_[0-9A-F]{8})\(ctx, base\)")
HOOK = re.compile(r"\b(?:GAME_HOOK|GAME_HOOK_ONE|PPC_FUNC|PPC_FUNC_IMPL)\((sub_[0-9A-F]{8})\b")
DECL_BEGIN = "// direct_calls.py: the recompiled functions, for direct calls\n"
DECL_END = "// direct_calls.py end\n"


def hooked_functions(root):
    names = set()
    for folder in ("DAORecomp", "DAORecompLib", "switch"):
        for path in (root / folder).rglob("*"):
            if path.suffix in (".cpp", ".h", ".hpp", ".inl") and path.is_file():
                names.update(HOOK.findall(path.read_text(errors="replace")))
    return names


def write_if_changed(path, text):
    if path.read_text() != text:
        path.write_text(text)
        return True
    return False


def main():
    ppc, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    hooked = hooked_functions(root)
    functions = set()
    sources = sorted(ppc.glob("ppc_recomp.*.cpp"))
    for path in sources:
        functions.update(re.findall(r"^PPC_FUNC_IMPL\(__imp__(sub_[0-9A-F]{8})\)", path.read_text(), re.M))

    direct = kept = files = 0
    for path in sources:
        current = None

        def replace(m):
            nonlocal direct, kept
            name = m.group(1)
            # A self-call stays on the alias: GCC would turn a direct one into a loop without PPC_LOOP_BARRIER.
            if name in hooked or name not in functions or name == current:
                kept += 1
                return m.group(0)
            direct += 1
            return f"__imp__{name}(ctx, base)"

        lines = path.read_text().split("\n")
        for i, line in enumerate(lines):
            head = re.match(r"^PPC_FUNC_IMPL\(__imp__(sub_[0-9A-F]{8})\)", line)
            if head:
                current = head.group(1)
            elif "(ctx, base)" in line:
                lines[i] = CALL.sub(replace, line)
        files += write_if_changed(path, "\n".join(lines))

    shared = ppc / "ppc_recomp_shared.h"
    text = shared.read_text()
    if DECL_BEGIN in text:
        text = text[:text.index(DECL_BEGIN)] + text[text.index(DECL_END) + len(DECL_END):]
    decls = "".join(f'extern "C" PPC_FUNC(__imp__{name});\n' for name in sorted(functions))
    files += write_if_changed(shared, text + DECL_BEGIN + decls + DECL_END)
    print(f"direct calls: {direct}, through the alias (hooked or not recompiled): {kept}; "
          f"{len(hooked)} hooked names; {files} files written")


if __name__ == "__main__":
    main()
