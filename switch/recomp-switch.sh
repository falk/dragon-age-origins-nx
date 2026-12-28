#!/bin/bash
# Generates the Switch build's guest code (ppc_switch/) from config/DAO.toml with the
# recompiler options that keep registers in C++ locals: ctr, xer, the reservation, the
# condition registers and the non-volatile registers (r14-r31, f14-f31, v14-v31, v64-v127),
# and no MSR. The Windows build's ppc/ keeps them all in the context.
#
# Two passes: the functions that share their caller's non-volatile registers (MSVC funclets)
# or call setjmp are found in a first generation (switch/find_context_functions.py) and kept
# in ctx in the second (context_functions, scripts/patch_recompiler.py).
#
# Left off: skip_lr (the runtime logs lr for imports and bad calls) and non_argument_as_local
# (__chkstk at 0x83115E74 takes its size in r12).
#
# usage: switch/recomp-switch.sh [default.xex]   (needs a Linux XenonRecomp build, see below)
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
xex=$(realpath "${1:-$HOME/Games/DAORecomp-switchdev/game/default.xex}")
recomp=${XENONRECOMP:-$root/build/installer/xenonrecomp/XenonRecomp/XenonRecomp}
out=$root/ppc_switch
gen=$root/config/DAO_switch.gen.toml   # paths in the TOML are relative to its directory
trap 'rm -f "$gen"' EXIT
python3 -I "$root/scripts/patch_recompiler.py" "$root/tools/XenonRecomp/XenonRecomp/recompiler.cpp"
make_toml() {  # make_toml <context functions file or empty>
python3 -I - "$root/config/DAO.toml" "$gen" "$xex" "$out" "${1:-}" <<'PY'
import os, re, sys
source, gen, xex, out, context = sys.argv[1:]
text = open(source).read()
base = os.path.dirname(gen)
text = re.sub(r'^file_path = .*$', f'file_path = "{os.path.relpath(xex, base)}"', text, count=1, flags=re.M)
text = re.sub(r'^out_directory_path = .*$', f'out_directory_path = "{os.path.relpath(out, base)}"', text, count=1, flags=re.M)
for key in ('skip_msr', 'ctr_as_local', 'xer_as_local', 'reserved_as_local', 'cr_as_local', 'non_volatile_as_local'):
    text, n = re.subn(rf'^{key} = false$', f'{key} = true', text, flags=re.M)
    assert n == 1, key
if context:
    addresses = open(context).read().split()
    text = re.sub(r'^(setjmp_address = .*)$', lambda m: m.group(1) + '\ncontext_functions = [' + ', '.join(addresses) + ']',
                  text, count=1, flags=re.M)
open(gen, 'w').write(text)
PY
}
run() { "$recomp" "$gen" "$root/tools/XenonRecomp/XenonUtils/ppc_context.h" | { grep -v "^Recompiling functions" || true; }; }
mkdir -p "$out"
make_toml
run
context=$root/build-switch/context_functions.txt
mkdir -p "$(dirname "$context")"
python3 -I "$root/switch/find_context_functions.py" "$out" > "$context"
echo "$(wc -l < "$context") context functions"
make_toml "$context"
run
python3 -I "$root/switch/loop_barriers.py" "$out"
python3 -I "$root/switch/post_codegen.py" "$out" --repo "$root" \
    ${DAO_RO_BIN:+--ro-bin "$DAO_RO_BIN"} ${DAO_RO_JSON:+--ro-json "$DAO_RO_JSON"}
echo "Generated $(ls "$out" | wc -l) files in $out"
