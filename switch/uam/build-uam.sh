#!/bin/sh
# Builds libuam.a for the Switch with switch/uam/uam.patch applied (DAO_UAM_DIR in switch/CMakeLists.txt).
# The patch: DKSH output to memory, no Maxwell dual issue, stall 2 before a new block, defined scheduling data
# (the last three fix wrong values in 4x8-pixel warps that only the console shows).
#   switch/uam/build-uam.sh [work dir, default build-switch/deps/uam]
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
dir=${1:-$root/build-switch/deps/uam}
if [ ! -d "$dir/.git" ]; then
    git clone https://github.com/devkitPro/uam.git "$dir"
    git -C "$dir" checkout 5a5afc2
    git -C "$dir" apply "$root/switch/uam/uam.patch"
fi
[ -f "$dir/build-switch/build.ninja" ] ||
    meson setup "$dir/build-switch" "$dir" --cross-file "$root/switch/uam/switch-cross.txt" \
        --buildtype=release -Db_ndebug=true
ninja -C "$dir/build-switch" libuam.a
