#!/usr/bin/env bash
# DAO's HLSL (from dao_hlsl) to SPIR-V with glslang, validated with spirv-val.
#
# DXC is the compiler XenosRecomp's HLSL is written for; until it is available, glslang's HLSL
# front end takes it with shims: `texture` is a keyword there (renamed), `select` (HLSL 2021)
# becomes the component-wise ternary of older HLSL, and any() gets scalar overloads.
#
# Then each SPIR-V goes through SPIRV-Cross (GLSL 460, combined samplers on the texture's
# binding, as RenderDk does on the console) and devkitPro's uam to a DKSH, which checks that
# deko3d takes every shader. SPIRV_CROSS defaults to the copy RenderDoc ships.
#
#   switch/shaders/dao_spirv.sh <out>   (reads <out>/hlsl; writes <out>/{spv,glsl,dksh},
#                                        <out>/logs/spirv.log)
set -u
spirv_cross=${SPIRV_CROSS:-$HOME/.local/opt/renderdoc_1.46/share/renderdoc/plugins/spirv/spirv-cross}
uam=${UAM:-${DEVKITPRO:-/opt/devkitpro}/tools/bin/uam}
out=${1:?usage: dao_spirv.sh <out>}
mkdir -p "$out/spv" "$out/glsl" "$out/dksh" "$out/logs"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
log="$out/logs/spirv.log"
: > "$log"
ok=0
bad=0
for f in "$out"/hlsl/*.hlsl; do
    name=$(basename "$f" .hlsl)
    case $name in
        *.psh.*) stage=frag ;;
        *) stage=vert ;;
    esac
    {
        printf '#define texture texture_\n'
        printf '#define select(c, a, b) ((c) ? (a) : (b))\n'
        # glslang emits OpAny for any() of a scalar, which SPIR-V only allows on vectors.
        printf 'bool dao_any(bool x) { return x; }\n'
        printf 'bool dao_any(float x) { return x != 0; }\n'
        for n in 2 3 4; do
            printf 'bool dao_any(bool%s x) { return any(x); }\n' $n
            printf 'bool dao_any(float%s x) { return any(x != 0); }\n' $n
        done
        printf '#define any(x) dao_any(x)\n'
        cat "$f"
    } > "$work/s.hlsl"
    if glslangValidator -D -V -S "$stage" -e main "$work/s.hlsl" -o "$out/spv/$name.spv" > "$work/o.txt" 2>&1 &&
        spirv-val "$out/spv/$name.spv" >> "$work/o.txt" 2>&1 &&
        "$spirv_cross" "$out/spv/$name.spv" --version 460 --no-es --combined-samplers-inherit-bindings \
            --output "$out/glsl/$name.glsl" >> "$work/o.txt" 2>&1 &&
        "$uam" -s "$stage" -o "$out/dksh/$name.dksh" "$out/glsl/$name.glsl" >> "$work/o.txt" 2>&1; then
        ok=$((ok + 1))
    else
        bad=$((bad + 1))
        rm -f "$out/spv/$name.spv" "$out/dksh/$name.dksh"
        { echo "== $name"; grep -v "^$work" "$work/o.txt" | head -4; } >> "$log"
    fi
done
echo "$ok compiled, $bad failed (see $log)"
