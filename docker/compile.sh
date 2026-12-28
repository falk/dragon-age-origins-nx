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
TU6_MODE="0"
PPC_DIR="/work/src/ppc_switch"
CMAKE_TU6_ARGS=(-DDAO_SWITCH_TU6_ONLY=OFF)
XEX_IMG_DIR="/work/xex"
HASH_INPUTS=(
    /input/default.xex
    /work/src/scripts/patch_recompiler.py
    /work/src/switch/recomp-switch.sh
    /work/src/switch/loop_barriers.py
    /work/src/switch/post_codegen.py
    /work/src/switch/codegen/*.py
)
if [[ -s /input/default.xexp ]]; then
    TU6_MODE="1"
    PPC_DIR="/work/src/ppc_switch_tu6"
    CMAKE_TU6_ARGS=(-DDAO_SWITCH_TU6_ONLY=ON)
    XEX_IMG_DIR="/work/xex-tu6"
    HASH_INPUTS+=(/input/default.xexp /work/src/config/DAO_tu6.toml /work/src/config/DAO_tu6_switch_tables.toml /work/src/scripts/prefix_symbols.py)
else
    HASH_INPUTS+=(/work/src/config/DAO.toml /work/src/config/DAO_switch_tables.toml)
fi
mkdir -p "$XEX_IMG_DIR"
XEX_HASH=$(sha256sum "${HASH_INPUTS[@]}" | sha256sum | awk '{print $1}')

if [[ "$SKIP_RECOMP" != "1" ]] && [[ ! -f "$PPC_DIR/.recomp_hash" || "$(cat "$PPC_DIR/.recomp_hash")" != "$XEX_HASH" ]]; then
    echo "==> Dumping decrypted XEX read-only sections for ro_constants (TU6=$TU6_MODE)"
    if [[ "$TU6_MODE" == "1" ]]; then
        /work/host-build/dump_xex_ro /input/default.xex "$XEX_IMG_DIR/image.bin" "$XEX_IMG_DIR/image.json" /input/default.xexp
        echo "==> Recompiling default.xex + default.xexp -> ppc_switch_tu6/ (+ 10 post-codegen passes)"
        rm -rf "$PPC_DIR"
        XENONRECOMP=/work/host-build/XenonRecomp/XenonRecomp \
        DAO_RO_BIN="$XEX_IMG_DIR/image.bin" \
        DAO_RO_JSON="$XEX_IMG_DIR/image.json" \
            bash /work/src/switch/recomp-switch.sh --tu6 /input/default.xexp /input/default.xex
    else
        /work/host-build/dump_xex_ro /input/default.xex "$XEX_IMG_DIR/image.bin" "$XEX_IMG_DIR/image.json"
        echo "==> Recompiling default.xex -> ppc_switch/ (+ 10 post-codegen passes)"
        rm -rf "$PPC_DIR"
        XENONRECOMP=/work/host-build/XenonRecomp/XenonRecomp \
        DAO_RO_BIN="$XEX_IMG_DIR/image.bin" \
        DAO_RO_JSON="$XEX_IMG_DIR/image.json" \
            bash /work/src/switch/recomp-switch.sh /input/default.xex
    fi
    printf '%s\n' "$XEX_HASH" > "$PPC_DIR/.recomp_hash"
else
    echo "==> Reusing cached $PPC_DIR"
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

BUILD_SUFFIX="${BUILD_TYPE,,}"
if [[ "$TU6_MODE" == "1" ]]; then
    BUILD_SUFFIX="tu6-${BUILD_SUFFIX}"
fi
BUILD_DIR="/work/build-switch-${BUILD_SUFFIX}"
echo "==> Configuring Switch build ($BUILD_TYPE, TU6=$TU6_MODE, LTO=$LTO, LTO_JOBS=$LTO_JOBS, PGO=$PGO_MODE)"
cmake -S /work/src/switch -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DDAO_UAM_DIR=/opt/dao-deps/uam \
    -DDAO_SWITCH_LTO="$LTO" \
    -DDAO_SWITCH_LTO_JOBS="$LTO_JOBS" \
    "${CMAKE_TU6_ARGS[@]}" \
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

# Optional automatic dao_shaders.lib generation when /input/shaders.erf is provided.
if [[ -s /input/shaders.erf ]]; then
    SHADER_TOOLS_HASH=$(sha256sum /work/src/switch/shaders/dao_hlsl.cpp /work/src/switch/shaders/dao_pack.cpp \
        /work/src/switch/shaders/dao_microcode.h /work/src/switch/shaders/XenosRecomp/* | sha256sum | awk '{print $1}')
    if [[ ! -x /work/host-build/dao_hlsl || ! -x /work/host-build/dao_pack || "$(cat /work/host-build/.shader_tools_hash 2>/dev/null || true)" != "$SHADER_TOOLS_HASH" ]]; then
        echo "==> Building host shader tools (dao_hlsl, dao_pack)"
        FMT_INC=/opt/dao-deps/xenia-canary/third_party/fmt/include
        FMT_SRC=/opt/dao-deps/xenia-canary/third_party/fmt/src/format.cc
        XXH_INC=/opt/dao-deps/xenia-canary/third_party/xxhash
        XR_DIR=/work/src/switch/shaders/XenosRecomp
        clang++ -std=c++20 -O2 -DXXH_INLINE_ALL \
            -include "$XR_DIR/pch_min.h" \
            -I"$XR_DIR" -I/work/src/switch/shaders -I"$FMT_INC" -I"$XXH_INC" \
            /work/src/switch/shaders/dao_hlsl.cpp "$XR_DIR/shader_recompiler.cpp" "$FMT_SRC" \
            -lz -o /work/host-build/dao_hlsl
        clang++ -std=c++20 -O2 -DXXH_INLINE_ALL \
            -include "$XR_DIR/pch_min.h" \
            -I"$XR_DIR" -I/work/src/switch/shaders -I"$FMT_INC" -I"$XXH_INC" \
            /work/src/switch/shaders/dao_pack.cpp \
            -o /work/host-build/dao_pack
        printf '%s\n' "$SHADER_TOOLS_HASH" > /work/host-build/.shader_tools_hash
    fi

    SHADERS_HASH=$(sha256sum /input/shaders.erf /work/host-build/.shader_tools_hash | sha256sum | awk '{print $1}')
    if [[ ! -s /work/shaders/dao_shaders.lib || "$(cat /work/shaders/.shaders_hash 2>/dev/null || true)" != "$SHADERS_HASH" ]]; then
        echo "==> Building dao_shaders.lib from shaders.erf (-j $JOBS)"
        rm -rf /work/shaders
        mkdir -p /work/shaders/spv /work/shaders/glsl /work/shaders/logs
        /work/host-build/dao_hlsl /input/shaders.erf /work/shaders /work/src/switch/shaders/XenosRecomp/shader_common.h
        find /work/shaders/hlsl -maxdepth 1 -name '*.hlsl' -print0 | xargs -0 -P "$JOBS" -I{} bash -c '
            f="$1"
            name=$(basename "$f" .hlsl)
            case "$name" in *.psh.*) stage=frag ;; *) stage=vert ;; esac
            tmp=$(mktemp -d)
            trap "rm -rf \"$tmp\"" EXIT
            {
                printf "#define texture texture_\n"
                printf "#define select(c, a, b) ((c) ? (a) : (b))\n"
                printf "bool dao_any(bool x) { return x; }\n"
                printf "bool dao_any(float x) { return x != 0; }\n"
                for n in 2 3 4; do
                    printf "bool dao_any(bool%s x) { return any(x); }\n" "$n"
                    printf "bool dao_any(float%s x) { return any(x != 0); }\n" "$n"
                done
                printf "#define any(x) dao_any(x)\n"
                cat "$f"
            } > "$tmp/s.hlsl"
            if glslangValidator -D -V -S "$stage" -e main "$tmp/s.hlsl" -o "/work/shaders/spv/$name.spv" >/dev/null 2>&1 \
                && spirv-val "/work/shaders/spv/$name.spv" >/dev/null 2>&1 \
                && /opt/dao-deps/bin/spirv-cross "/work/shaders/spv/$name.spv" --version 460 --no-es \
                    --combined-samplers-inherit-bindings --output "/work/shaders/glsl/$name.glsl" >/dev/null 2>&1; then
                exit 0
            else
                rm -f "/work/shaders/spv/$name.spv" "/work/shaders/glsl/$name.glsl"
                exit 0
            fi
        ' _ {}
        /work/host-build/dao_pack /work/shaders
        printf '%s\n' "$SHADERS_HASH" > /work/shaders/.shaders_hash
    else
        echo "==> Reusing cached dao_shaders.lib"
    fi
    mkdir -p /work/out/shaders
    cp -f /work/shaders/dao_shaders.lib /work/out/shaders/dao_shaders.lib
fi

echo "==> Build complete:"
ls -lh /work/out/ /work/out/shaders/ 2>/dev/null || true
