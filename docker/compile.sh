#!/usr/bin/env bash
# Runs inside the dao-nx-builder container. Keeps all generated files under /work
# without modifying the read-only /src checkout.
set -euo pipefail

JOBS="${JOBS:-$(nproc)}"
LTO="${LTO:-ON}"
LTO_JOBS="${LTO_JOBS:-$JOBS}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
TARGET="${TARGET:-dao-boot_nro}"
NXLINK_HOST="${NXLINK_HOST:-}"
PGO_MODE="${PGO_MODE:-AUTO}"
SKIP_RECOMP="${SKIP_RECOMP:-0}"

export DEVKITPRO=/opt/devkitpro
export CCACHE_DIR=/work/ccache
mkdir -p /work/src /work/out /work/xex /work/ccache

echo "==> Syncing repository sources into /work/src"
# Preserve ppc_switch and tools/XenonRecomp across incremental runs; refresh source trees from /src.
for dir in DAORecomp DAORecompLib config scripts switch xenia; do
    rm -rf "/work/src/$dir"
done
tar -C /src \
    --exclude='*/__pycache__' \
    --exclude='*.pyc' \
    -cf - DAORecomp DAORecompLib config scripts switch xenia | tar -C /work/src -xf -

mkdir -p /work/src/tools
ln -sfn /opt/dao-deps/xenia-canary /work/src/tools/xenia-canary

# Prepare clean XenonRecomp copy and apply scripts/patch_recompiler.py.
PATCH_HASH=$(sha256sum /work/src/scripts/patch_recompiler.py /work/src/switch/tools/dump_xex_ro.cpp | sha256sum | awk '{print $1}')
if [[ ! -x /work/host-build/XenonRecomp/XenonRecomp || ! -x /work/host-build/dump_xex_ro || "$(cat /work/host-build/.patch_hash 2>/dev/null || true)" != "$PATCH_HASH" ]]; then
    echo "==> Patching and building host XenonRecomp + dump_xex_ro"
    rm -rf /work/src/tools/XenonRecomp /work/host-build
    cp -a /opt/dao-deps/XenonRecomp /work/src/tools/XenonRecomp
    python3 -I /work/src/scripts/patch_recompiler.py /work/src/tools/XenonRecomp/XenonRecomp/recompiler.cpp

    cmake -S /work/src/tools/XenonRecomp -B /work/host-build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_CXX_COMPILER=clang++
    cmake --build /work/host-build --target XenonRecomp XenonUtils -j "$JOBS"

    clang++ -std=c++17 -O2 \
        /work/src/switch/tools/dump_xex_ro.cpp \
        -I/work/src/tools/XenonRecomp/XenonUtils \
        -I/work/src/tools/XenonRecomp/thirdparty/simde \
        /work/host-build/XenonUtils/libXenonUtils.a \
        /work/host-build/thirdparty/disasm/libdisasm.a \
        -o /work/host-build/dump_xex_ro
    printf '%s\n' "$PATCH_HASH" > /work/host-build/.patch_hash
else
    echo "==> Reusing cached host XenonRecomp + dump_xex_ro"
    if [[ ! -d /work/src/tools/XenonRecomp ]]; then
        cp -a /opt/dao-deps/XenonRecomp /work/src/tools/XenonRecomp
        python3 -I /work/src/scripts/patch_recompiler.py /work/src/tools/XenonRecomp/XenonRecomp/recompiler.cpp
    fi
fi

# Extract decrypted .rdata/BINKCONS image for ro_constants pass and run Switch codegen.
XEX_HASH=$(sha256sum /input/default.xex /work/src/config/DAO.toml /work/src/config/DAO_switch_tables.toml \
    /work/src/scripts/patch_recompiler.py /work/src/switch/recomp-switch.sh \
    /work/src/switch/loop_barriers.py /work/src/switch/post_codegen.py \
    /work/src/switch/codegen/*.py | sha256sum | awk '{print $1}')

if [[ "$SKIP_RECOMP" != "1" ]] && [[ ! -f /work/src/ppc_switch/.recomp_hash || "$(cat /work/src/ppc_switch/.recomp_hash)" != "$XEX_HASH" ]]; then
    echo "==> Dumping decrypted XEX read-only sections for ro_constants"
    /work/host-build/dump_xex_ro /input/default.xex /work/xex/image.bin /work/xex/image.json

    echo "==> Recompiling default.xex -> ppc_switch/ (+ 10 post-codegen passes)"
    rm -rf /work/src/ppc_switch
    XENONRECOMP=/work/host-build/XenonRecomp/XenonRecomp \
    DAO_RO_BIN=/work/xex/image.bin \
    DAO_RO_JSON=/work/xex/image.json \
        bash /work/src/switch/recomp-switch.sh /input/default.xex
    printf '%s\n' "$XEX_HASH" > /work/src/ppc_switch/.recomp_hash
else
    echo "==> Reusing cached ppc_switch/"
fi

# Determine PGO mode.
CMAKE_PGO_ARGS=()
if [[ "$PGO_MODE" == "AUTO" ]]; then
    if [[ -d /input/pgo ]] && compgen -G "/input/pgo/*.gcda" >/dev/null; then
        PGO_MODE="use"
    else
        PGO_MODE="OFF"
    fi
fi
if [[ "$PGO_MODE" == "use" ]]; then
    echo "==> PGO enabled (use) from /input/pgo"
    CMAKE_PGO_ARGS+=(-DDAO_PGO=use -DDAO_PGO_DIR=/input/pgo)
elif [[ "$PGO_MODE" == "generate" ]]; then
    echo "==> PGO enabled (generate)"
    CMAKE_PGO_ARGS+=(-DDAO_PGO=generate -DDAO_PGO_DIR=/work/pgo_gen)
else
    CMAKE_PGO_ARGS+=(-DDAO_PGO=OFF)
fi

CMAKE_EXTRA_ARGS=()
if [[ -n "$NXLINK_HOST" ]]; then
    CMAKE_EXTRA_ARGS+=(-DDAO_NXLINK_HOST="$NXLINK_HOST")
fi

BUILD_DIR="/work/build-switch-${BUILD_TYPE,,}"
echo "==> Configuring Switch build ($BUILD_TYPE, LTO=$LTO, LTO_JOBS=$LTO_JOBS, PGO=$PGO_MODE)"
cmake -S /work/src/switch -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DDAO_UAM_DIR=/opt/dao-deps/uam \
    -DDAO_SWITCH_LTO="$LTO" \
    -DDAO_SWITCH_LTO_JOBS="$LTO_JOBS" \
    "${CMAKE_PGO_ARGS[@]}" \
    "${CMAKE_EXTRA_ARGS[@]}"

echo "==> Building target $TARGET (-j $JOBS)"
cmake --build "$BUILD_DIR" --target "$TARGET" -j "$JOBS"

# Export artifacts.
for f in dao-boot.nro dao-boot.elf dao-probe.nro dao-memtest.nro; do
    if [[ -f "$BUILD_DIR/$f" ]]; then
        cp -f "$BUILD_DIR/$f" "/work/out/$f"
    fi
done
echo "==> Build complete:"
ls -lh /work/out/
