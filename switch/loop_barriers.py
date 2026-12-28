#!/usr/bin/env python3
"""Puts PPC_LOOP_BARRIER() at every loop head of the generated guest code (ppc_switch/).

    switch/loop_barriers.py <ppc_switch dir>

With plain (non-volatile) guest loads, GCC may hoist a load out of a loop, so a guest loop
polling memory another thread writes would never see the write. A loop head is a label that a
goto later in the same function jumps back to (the code is emitted in address order). The
barrier (switch/gcc_compat.h) clobbers the guest memory window only, so ctx stays in registers.
Idempotent; writes only the files that change.
"""
import pathlib
import re
import sys

LABEL = re.compile(r"^(loc_[0-9A-F]+):\s*$")
GOTO = re.compile(r"goto (loc_[0-9A-F]+);")
FUNC = re.compile(r"^PPC_(?:FUNC_IMPL|WEAK_FUNC)\(")
BARRIER = "\tPPC_LOOP_BARRIER();"
MARKER = "// loop_barriers.py: loop heads have PPC_LOOP_BARRIER\n"


def heads(lines):
    """Indices of the label lines that are the target of a later goto in the same function."""
    found, labels = set(), {}
    for i, line in enumerate(lines):
        if FUNC.match(line):
            labels = {}
            continue
        m = LABEL.match(line)
        if m:
            labels[m.group(1)] = i
            continue
        for target in GOTO.findall(line):
            if target in labels:
                found.add(labels[target])
    return found


def process(path):
    text = path.read_text()
    lines = text.split("\n")
    out, count = [], 0
    marked = heads(lines)
    for i, line in enumerate(lines):
        out.append(line)
        if i in marked and (i + 1 >= len(lines) or lines[i + 1] != BARRIER):
            out.append(BARRIER)
            count += 1
    if count:
        path.write_text("\n".join(out))
    return len(marked), count


def main():
    root = pathlib.Path(sys.argv[1])
    total = added = files = 0
    for path in sorted(root.glob("ppc_recomp.*.cpp")):
        n, c = process(path)
        total += n
        added += c
        files += bool(c)
    # The marker CMake checks for plain loads; a regeneration rewrites this header and drops it.
    shared = root / "ppc_recomp_shared.h"
    text = shared.read_text()
    if MARKER not in text:
        shared.write_text(text + MARKER)
    print(f"loop heads: {total}, barriers added: {added} in {files} files")


if __name__ == "__main__":
    main()
