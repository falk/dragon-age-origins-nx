"""Finds the recompiled functions that must keep r14-r31 and f14-f31 in ctx (XenonRecomp's
context_functions, see scripts/patch_recompiler.py), in code generated with non_volatile_as_local:

- functions that read one of those registers before writing it, other than saving it on the
  stack: MSVC's __finally/__except funclets, which run on their parent's registers;
- functions that call setjmp: after a longjmp they get ctx back, not their locals.

The scan is linear (it doesn't follow gotos), so it errs towards listing a function.
usage: find_context_functions.py <generated dir>   prints the addresses, one per line
"""
import glob
import re
import sys

FUNC = re.compile(r'^PPC_FUNC_IMPL\(__imp__sub_([0-9A-F]+)\)', re.M)
REG = re.compile(r'(?<![\w.])([rf](?:1[4-9]|2[0-9]|3[01]))\.\w+')
ASSIGN = re.compile(r'([rf](?:1[4-9]|2[0-9]|3[01]))\.\w+ = (.*);$')


def needs_context(body):
    if 'setjmp(' in body:
        return True
    written = set()
    for line in body.split('\n'):
        s = line.strip()
        if not s or s.startswith('//'):
            continue
        m = ASSIGN.match(s)
        read = m.group(2) if m else s
        if 'PPC_STORE' in s and 'ctx.r1.u32' in s:
            read = ''  # a prologue saving the register
        if any(r not in written for r in REG.findall(read)):
            return True
        if m:
            written.add(m.group(1))
    return False


def main():
    found = []
    for path in sorted(glob.glob(sys.argv[1] + '/ppc_recomp.*.cpp')):
        text = open(path).read()
        starts = [(m.start(), m.group(1)) for m in FUNC.finditer(text)]
        for i, (pos, address) in enumerate(starts):
            end = starts[i + 1][0] if i + 1 < len(starts) else len(text)
            if needs_context(text[pos:end]):
                found.append(int(address, 16))
    for address in sorted(found):
        print(f'0x{address:08X}')


if __name__ == '__main__':
    main()
