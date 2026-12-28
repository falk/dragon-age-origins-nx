#!/usr/bin/env bash
# Build Dragon Age: Origins for Nintendo Switch from a clean checkout and default.xex.
#
# Usage:
#   mkdir -p assets && cp /path/to/default.xex assets/default.xex
#   bash docker/build.sh
#
# Or pass Disc 1 (default.xex or .iso) and optional Disc 2 (.iso, STFS folder/file, or default.xexp):
#   bash docker/build.sh /path/to/DragonAgeOrigins_Disc1.iso
#   bash docker/build.sh /path/to/DragonAgeOrigins_Disc1.iso /path/to/DragonAgeOrigins_Disc2.iso
#
# Optional environment variables:
#   DISC2        Path to Ultimate Edition Disc 2 (.iso, STFS folder/file, or default.xexp)
#   SHADERS_ERF  Path to packages/core/data/shaders.erf (auto-detected if beside default.xex or in assets/)
#   JOBS         Parallel compile jobs (default: 4)
#   LTO          ON or OFF (default: ON)
#   LTO_JOBS     Parallel LTO link jobs (default: min(JOBS, 8))
#   DEBUG=1      Build Debug (SD logging on)
#   PROFILE=1    Build Profile (SD logging on, debug symbols)
#   BUILD_TYPE   Release, Debug, or Profile (overrides DEBUG/PROFILE if set)
#   PGO_DIR      Directory of merged *.gcda files for PGO=use (optional)
#   PGO_MODE     AUTO (default), OFF, generate, or use
#   NXLINK_HOST  PC IPv4 address for nxlink stdio on hardware (optional)
#   TARGET       CMake target to build (default: dao-boot_nro)
#   WORK_DIR     Persistent Docker work/cache directory (default: out/docker/work)
#   OUT_DIR      Output directory for built NRO/ELF (default: out)
#   IMAGE_TAG    Docker image name (default: dragon-age-origins-nx-builder:local)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

INPUT="${1:-assets/default.xex}"
DISC2_INPUT="${2:-${DISC2:-${TITLE_UPDATE:-}}}"
if [[ -z "$DISC2_INPUT" ]]; then
    for cand in "$ROOT/assets/disc2.iso" "$ROOT/assets/default.xexp" "$ROOT/assets/disc2"; do
        if [[ -e "$cand" ]]; then
            DISC2_INPUT="$cand"
            break
        fi
    done
fi
if [[ ! -f "$INPUT" || ! -s "$INPUT" ]]; then
    echo "Missing $INPUT. Copy default.xex from your extracted Xbox 360 disc into $ROOT/assets/default.xex (or pass a path to default.xex / .iso) and rerun docker/build.sh." >&2
    exit 1
fi

JOBS="${JOBS:-4}"
if [[ ! "$JOBS" =~ ^[1-9][0-9]*$ ]]; then
    echo "JOBS must be a positive integer." >&2
    exit 2
fi

if ! security=$(docker info --format '{{json .SecurityOptions}}' 2>/dev/null); then
    echo "Start Docker and check that 'docker info' works in this shell." >&2
    exit 1
fi
# In rootless Docker, container root maps to the user running the daemon.
USER_SPEC="$(id -u):$(id -g)"
if [[ "$security" == *rootless* ]]; then
    USER_SPEC="0:0"
fi

if [[ -z "${BUILD_TYPE:-}" ]]; then
    if [[ "${DEBUG:-0}" == "1" ]]; then
        BUILD_TYPE="Debug"
    elif [[ "${PROFILE:-0}" == "1" ]]; then
        BUILD_TYPE="Profile"
    else
        BUILD_TYPE="Release"
    fi
fi

if [[ -z "${LTO:-}" ]]; then
    if [[ "$BUILD_TYPE" == "Debug" ]]; then
        LTO="OFF"
    else
        LTO="ON"
    fi
fi
DEFAULT_LTO_JOBS=$(( JOBS < 8 ? JOBS : 8 ))
LTO_JOBS="${LTO_JOBS:-$DEFAULT_LTO_JOBS}"
TARGET="${TARGET:-dao-boot_nro}"
PGO_MODE="${PGO_MODE:-AUTO}"
NXLINK_HOST="${NXLINK_HOST:-}"
IMAGE_TAG="${IMAGE_TAG:-dragon-age-origins-nx-builder:local}"
WORK_DIR="${WORK_DIR:-$ROOT/out/docker/work}"
OUT_DIR="${OUT_DIR:-$ROOT/out}"

mkdir -p "$WORK_DIR" "$OUT_DIR"
WORK_DIR="$(realpath "$WORK_DIR")"
OUT_DIR="$(realpath "$OUT_DIR")"
INPUT_REAL="$(realpath "$INPUT")"

# If given an Xbox 360 ISO, extract default.xex (and shaders.erf) into $WORK_DIR/input/.
SHADERS_PATH="${SHADERS_ERF:-}"
if [[ "${INPUT_REAL,,}" == *.iso ]]; then
    mkdir -p "$WORK_DIR/input"
    XEX_PATH="$WORK_DIR/input/default.xex"
    echo "==> Extracting default.xex and packages/core/data/shaders.erf from ISO using scripts/xiso.py"
    python3 -I "$ROOT/scripts/xiso.py" "$INPUT_REAL" extract "$WORK_DIR/input" default.xex packages/core/data/shaders.erf
    [[ -s "$XEX_PATH" ]] || { echo "Failed to extract default.xex from $INPUT_REAL" >&2; exit 1; }
    if [[ -z "$SHADERS_PATH" && -s "$WORK_DIR/input/packages/core/data/shaders.erf" ]]; then
        SHADERS_PATH="$WORK_DIR/input/packages/core/data/shaders.erf"
    fi
else
    XEX_PATH="$INPUT_REAL"
    if [[ -z "$SHADERS_PATH" ]]; then
        for cand in "$ROOT/assets/shaders.erf" "$(dirname "$XEX_PATH")/packages/core/data/shaders.erf"; do
            if [[ -s "$cand" ]]; then
                SHADERS_PATH="$cand"
                break
            fi
        done
    fi
fi

if [[ "$(head -c 4 "$XEX_PATH" | tr -cd 'A-Z0-9')" != "XEX2" ]]; then
    echo "Expected an Xbox 360 XEX2 executable at $XEX_PATH." >&2
    exit 1
fi

EXPECTED_SHA1="532c0ec164f44bc8784cc0e8f6f67f72c1ed3751"
ACTUAL_SHA1="$(sha1sum "$XEX_PATH" | awk '{print $1}')"
if [[ "$ACTUAL_SHA1" != "$EXPECTED_SHA1" ]]; then
    echo "Warning: default.xex SHA-1 is $ACTUAL_SHA1 (expected $EXPECTED_SHA1 for EN/IT/ES Disc 1, media ID 186A1115)." >&2
fi

XEXP_PATH=""
if [[ -n "$DISC2_INPUT" ]]; then
    DISC2_REAL="$(realpath "$DISC2_INPUT")"
    echo "==> Extracting Disc 2 / Title Update content from $DISC2_REAL"
    python3 -I "$ROOT/switch/tools/extract_disc2.py" "$DISC2_REAL" "$OUT_DIR"
    if [[ -s "$OUT_DIR/title_update/default.xexp" ]]; then
        XEXP_PATH="$OUT_DIR/title_update/default.xexp"
    fi
fi

echo "==> Building Docker image $IMAGE_TAG"
IIDFILE="$WORK_DIR/builder.id"
docker build --platform linux/amd64 --build-arg JOBS="$JOBS" --iidfile "$IIDFILE" \
    -t "$IMAGE_TAG" -f docker/Dockerfile .
IMAGE_ID="$(cat "$IIDFILE")"

DOCKER_MOUNTS=(
    -v "$ROOT:/src:ro"
    -v "$WORK_DIR:/work"
    -v "$XEX_PATH:/input/default.xex:ro"
)
if [[ -n "$XEXP_PATH" ]]; then
    DOCKER_MOUNTS+=(-v "$XEXP_PATH:/input/default.xexp:ro")
fi
if [[ -n "$SHADERS_PATH" ]]; then
    SHADERS_REAL="$(realpath "$SHADERS_PATH")"
    [[ -s "$SHADERS_REAL" ]] || { echo "SHADERS_ERF not found or empty: $SHADERS_PATH" >&2; exit 1; }
    DOCKER_MOUNTS+=(-v "$SHADERS_REAL:/input/shaders.erf:ro")
fi
if [[ -n "${PGO_DIR:-}" ]]; then
    PGO_REAL="$(realpath "$PGO_DIR")"
    [[ -d "$PGO_REAL" ]] || { echo "PGO_DIR not found: $PGO_DIR" >&2; exit 1; }
    DOCKER_MOUNTS+=(-v "$PGO_REAL:/input/pgo:ro")
fi

echo "==> Running Switch build inside container (--network none, JOBS=$JOBS, BUILD_TYPE=$BUILD_TYPE, LTO=$LTO)"
docker run --rm --platform linux/amd64 --network none --user "$USER_SPEC" \
    -e JOBS="$JOBS" \
    -e LTO="$LTO" \
    -e LTO_JOBS="$LTO_JOBS" \
    -e BUILD_TYPE="$BUILD_TYPE" \
    -e TARGET="$TARGET" \
    -e PGO_MODE="$PGO_MODE" \
    -e NXLINK_HOST="$NXLINK_HOST" \
    "${DOCKER_MOUNTS[@]}" \
    "$IMAGE_ID" bash /src/docker/compile.sh

if [[ -f "$WORK_DIR/out/dao-boot.nro" ]]; then
    cp -f "$WORK_DIR/out/dao-boot.nro" "$OUT_DIR/dragon-age-origins-nx.nro"
    echo "Built $OUT_DIR/dragon-age-origins-nx.nro"
fi
if [[ -f "$WORK_DIR/out/dao-boot.elf" ]]; then
    cp -f "$WORK_DIR/out/dao-boot.elf" "$OUT_DIR/dragon-age-origins-nx.elf"
fi
if [[ -f "$WORK_DIR/out/shaders/dao_shaders.lib" ]]; then
    mkdir -p "$OUT_DIR/shaders"
    cp -f "$WORK_DIR/out/shaders/dao_shaders.lib" "$OUT_DIR/shaders/dao_shaders.lib"
    echo "Built $OUT_DIR/shaders/dao_shaders.lib"
else
    echo "Note: shaders.erf was not found (checked assets/shaders.erf and <xex dir>/packages/core/data/shaders.erf); skipped dao_shaders.lib."
fi
for f in dao-probe.nro dao-memtest.nro; do
    if [[ -f "$WORK_DIR/out/$f" ]]; then
        cp -f "$WORK_DIR/out/$f" "$OUT_DIR/$f"
    fi
done
