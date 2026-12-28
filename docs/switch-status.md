# Switch port status

Normal Switch builds send diagnostics to stdout and the debugger. Debug and
Profile builds also write SD logs automatically. Select either with
`-DCMAKE_BUILD_TYPE=Debug` or `-DCMAKE_BUILD_TYPE=Profile`. For the standalone
diag Makefile use `make BUILD_TYPE=Debug` or `make BUILD_TYPE=Profile`.
Override the game’s `userdata/dao.log` with `DAO_SD_LOG=1` or `DAO_SD_LOG=0`
in `env.txt` or via nxlink. The diag and memtest tools accept the same
override as their first launch argument.

**Phase:** 5, deko3d renderer (RenderDk, `DAO_RENDER=deko`) and performance (**~60 fps at 720p achieved on stock handheld Switch Lite**).
**Last result (2026-12-28, PGO + LTO + hand-rewritten Eclipse shaders + RenderDk zero-copy/lazy-depth, verified on Switch Lite `10.0.0.119`):**
Stock handheld Switch Lite (`0x92220007`: 460.8 MHz GPU, 1600.0 MHz EMC) at native **1280x720** in Highever Courtyard now runs at **58.8–59.8 FPS** (`16.36–16.70 ms` GPU time, **median 16.6–16.9 ms**, `p95 17.9–18.4 ms`, `p99 19.8–20.7 ms`, **0 frames > 50 ms**, **0 crashes**, **0 GPU faults**, **0 rejected draws**, **0 restores**, **0 audio underruns**; visually verified in `hw-final-pgo-lto-125s.jpg`). That is **+76% to +78.5% FPS** over the 33.5 FPS hardware run 3 baseline (**-44.5% GPU frame time**, `29.5 ms -> 16.36–16.70 ms`).

- **Switch Lite 720p hardware progression (Highever Courtyard, stock `0x92220007` clocks):**
  - Hardware run 3 (baseline): **33.5 FPS**, `29.5 ms` GPU (`scene 19.9 ms`).
  - CPU/codegen + PGO + LTO (`dao-boot-pgo-lto-prev.nro`, `hw-pgo-lto-dao.log`): **44.9 FPS**, `22.04 ms` GPU (`scene 14.14`, `copies 2.84`, `scene w/o Z 2.34`, `reflection 1.58`, `rest 0.69`), CPU `13.75 µs/draw` (`ring waited 8.31 ms`).
  - + Rewritten Eclipse PS + HW 2x2 PCF + poly atten + `xenonreload`/`MakeDepthBytes` skip + `DAO_BILINEAR_MIPS=1`: **51.8 FPS**, `19.07 ms` GPU.
  - + `distortion` 2nd-fetch skip + `twopassblurbloom7` 7->5 bilinear collapse + `PaintOutput` identity-ramp fast copy (`0.69 -> 0.28 ms`) + `nh = ndotv + ndotl` & `nlv > 0` SFU skip: **54.2 FPS**, `18.22 ms` GPU.
  - + `vfx0_volumetexture` `+1.0` LOD bias (`DAO_VFX3D_BIAS=1.0`, `1.45 -> 0.84 ms`): **56.4 FPS**, `17.51 ms` GPU.
  - + Compact 720p/360p color targets & 5.00 zero-restore color swaps (`kD3dClearVs` + `Z_ALWAYS` `overwrite_color0`, `640x352 -> 640x360` clear promotion) + `nfsmw_dk_send_partial=0` + exact uniform `v[rRange]` 3-RCP skip: **57.9 FPS**, `17.01 ms` GPU (`copies 1.98 -> 1.14 ms`).
  - + Compact `1280x720` depth target & lazy depth resolve (`DAO_LAZY_DEPTH=1`, **6.00 swaps / 0.00 restores**) + **final PGO + LTO rebuild** (`dao-boot-pgo-lto.nro`, `hw-final-pgo-lto-60fps.log` & `hw-final-pgo-lto-prod.log`): **58.8–59.8 FPS**, **`16.36–16.70 ms` GPU** (`scene 11.66–12.00`, `scene w/o Z 1.44–1.47`, `reflection 1.44–1.46`, `copies 1.14`, `rest 0.28–0.29`, `clears 0.17–0.19`, `320 0.17–0.19`, `idle 0.30–0.42`), RenderDk CPU **`12.67–12.80 µs/draw`** (`ring waited 2.90–4.18 ms`), `64` cached shaders / `0` runtime compiles.
- **Hand-rewritten pixel shaders (`switch/boot/render_deko.cpp`, all verified in host `uam` and on Switch Lite):**
  - `static1_s2` (`n357`, `7.25 ms`, 29 GPRs, 5120 B), `static1_s1` (`n355`, `0.69 ms`, 29 GPRs), `static1_nolit` (`n342`, `0.53 ms`, 27 GPRs), `prop1_s2` (`n260`, `0.25 ms`, 29 GPRs), `prop1_s1` (`n258`, `0.22 ms`, 29 GPRs): HW 2x2 bilinear PCF (`sampler2DShadow` + `DkCompareOp_Lequal`), SFU-free degree-4 polynomial light attenuation, early `dot(N, lv) > 0` skipping all 5 SFU ops on backfacing lights, `nh = ndotv + ndotl` + `dot(V, lv) * invD`, uniform `if` skipping 3 `MUFU.RCP` when `v[rRange].xyz == 0`, and cubemap skip when `v[rEnv].x == 0`.
  - `ch1armtnt_s2` (`n52`, `0.31 ms`, 32 GPRs): sequential light loop + skips 3D `smpGore` / `smpRemoteMaterialDecal` / `smpCubemap0` when zero.
  - `distortion` (`n154`, `0.59 -> 0.42 ms`, 7 GPRs): skips 2nd distortion-map fetch on neutral pixels.
  - `twopassblurbloom7` (`n385`, `0.51 -> 0.39 ms`, 13 GPRs): collapses adjacent bilinear pairs (5 fetches vs 7).
  - `vfx0_volumetexture` (`n409`, `1.45 -> 0.84 ms`, 8 GPRs): `+1.0` LOD bias (`DAO_VFX3D_BIAS=1.0`, 64 KB mip fits Maxwell L1/L2 cache).
- **RenderDk GPU & memory optimizations (`switch/renderdk/`):**
  - HW 2x2 bilinear PCF (`sampler2DShadow`, `DkCompareOp_Lequal`) in `glsl.{h,cpp}`, `textures.cpp`, `draws.cpp`.
  - `DAO_BILINEAR_MIPS=1` default (`textures.cpp`, bilinear mip selection `DkMipFilter_Nearest`; overridable with `0`).
  - `xenonreload` target 0+1 skip + `MakeDepthBytes` skip + `Resolved::last_copy_skipped` tracking (`draws.cpp`, `targets.cpp`).
  - `PaintOutput` identity-ramp fast copy (`targets.cpp`, `ramp_identity_` -> single-fetch `fs_copy_color_`, `0.69 -> 0.28 ms`, bit-exact; auto-falls back to `kFsRamp` when gamma/grading/FXAA changes).
  - Compact `1280x720` / `640x360` color & depth targets, zero-restore color swaps (`640x360` bloom + `1280x720` `ordinal >= 1`, `kD3dClearVs` + `Z_ALWAYS` `overwrite_color0`, `640x352 -> 640x360` clear promotion, self-learning `swap_banned_`), and lazy depth resolve (`DAO_LAZY_DEPTH=1`, `lazy_depth_` aliasing with self-healing `lazy_depth_stale_` write guard): **6.00 swaps/frame, 0.00 restores, `copies 2.84 -> 1.14 ms`**.
  - `nfsmw_dk_send_partial` default `0` (`draws.cpp`): eliminates 3 mid-scene command flushes/ZCULL rebinds (`prepare 2.67 -> 1.77 µs/draw`).
- **Final builds & hardware test commands:**
  - Final PGO+LTO NRO/ELF: `/data/Builds/Dragon-Age-Origins-Recomp/perf-60fps/final/dao-boot-pgo-lto.{nro,elf}` (previous CPU-only PGO+LTO build archived alongside as `dao-boot-pgo-lto-prev.{nro,elf}`; merged `.gcda` in `perf-60fps/pgo_data/`, hardware logs & screenshots in `perf-60fps/logs/`).
  - Run on hardware: `nxlink -a 10.0.0.119 -s /data/Builds/Dragon-Age-Origins-Recomp/perf-60fps/final/dao-boot-pgo-lto.nro DAO_SD_LOG=0 DAO_STAY_AWAKE=1 DAO_RENDER=deko > build-switch/logs/hw-pgo-lto.log`

**Previous result (2026-12-27, codegen rewrite suite + PGO + LTO + shader/RenderDk/runtime opts, verified in Ryubing and on Switch Lite at 44.9 FPS):**
All 10 Python post-codegen passes (`switch/post_codegen.py`), freestanding Switch PGO (`switch/boot/pgo_switch.cpp` + `switch/pgo_merge.py`), 8-job LTO (`-DDAO_SWITCH_LTO=ON`), shader optimizations (4-tap shadows on 51 shaders, NaN-safe clamp removal on 348 shaders, opaque PS false-discard fix on 306 PS), RenderDk CRC32C geometry + shader caching, lock-convoy-free kernel dispatch, 1600 MHz EMC clock request, and 4-core service offload:

- **AArch64 ELF metrics (all functions, `switch/arm_audit.py --compare`, baseline -> opt -> pgo+lto):**
  - `.text` size: `73.94 MB` -> `54.31 MB (-26.6%)` -> `63.16 MB (-14.6%)`; NRO `72 MB` -> `53 MB` -> `62 MB`.
  - Instructions: `17,471,485` -> `12,631,912 (-27.7%)` -> `14,807,185 (-15.3%, cross-TU LTO inlining & hot loop unrolling)`.
  - Stack spills: `sp_loads` `1,626,224` -> `974,241 (-40.1%)` -> `1,020,002 (-37.3%)`; `sp_stores` `1,572,709` -> `915,127 (-41.8%)` -> `949,205 (-39.7%)`.
  - Float conversions: `fcvt` `489,337` -> `239,464 (-51.1%)` -> `258,654 (-47.1%)` (`fcvt s,d` `-56.2%` / `-51.1%`).
  - Function calls & frame-pointer prologues: `bl` `685,346` -> `502,486 (-26.7%)` -> `534,296 (-22.0%)`; `fp_prologues` `47,197` -> `5,472 (-88.4%)` -> `5,302 (-88.8%)` (`0` in guest code).
  - PGO hot-code clustering: 271 `.gcda` TUs merged (`OBJECT_SUMMARY runs=1, sum_max=41,220,036` from 10,200+ Highever frames); hot gameplay + animation + `RenderDk::Draw` cluster into a ~1 MB `.text.hot` window (`0x640000–0x760000`) via `switch.ld`.
- **Shader & GPU optimizations (`switch/boot/render_deko.cpp`, all 449 shaders verified 0 errors in host `uam`):**
  - `HalveShadowTaps` extended to inline 4-tap expressions: **51** shaders halved (up from 20; now covers `static1_s1`, `prop1_*`, `terrain*`, `spt_*`).
  - `SimplifyFltMaxClamps`: **348** shaders / 4,320 clamps optimized (`log2(clamp(x,1e-20,1))`, `inversesqrt(max(x,1e-20))`, plain `1/x`), cutting 32–96 Maxwell insns and 2–9 GPRs on top shaders (`static1_s2`: 624i 47r -> 560i 41r; `static1_nolit`: 464i 47r -> 400i 38r; `static1_s1`: 528i 41r -> 464i 34r).
  - `HasNonAlphaTestDiscard`: fixed `dao_shaders.lib` false `discards=1` on **306** opaque PS (enables Early-Z and PS-less opaque shadow/depth draws).
  - `LoadShader`: hardware ARMv8 CRC32C (`__crc32cd`) + 1024-entry L1 direct-mapped cache + skip redundant shader generation bumps; `geometry.cpp`: 2-lane `__crc32cd` `HashLine`.
  - `gpu_clock.cpp`: requests Nintendo stock `0x92220007` (460.8 MHz GPU + 1600 MHz EMC, +20% bandwidth) with fallback to `0x92220008`.
- **Runtime & OS optimizations:**
  - `DAORecomp/kernel/objects.cpp`: 96-slot permanent `DispatchWaiter` pool + `NotifyDispatcherUnlocked` (unlock `s_dispatchMutex` before `cv.notify_one()`).
  - `DAORecomp/kernel/function.h`: skip `NoteImport` (libnx `-mtp=soft` TLS read per import) in Switch Release builds.
  - `ppc_switch/ppc_context.h` + `scripts/patch_recompiler.py`: single-branch `PPCSingleToDouble`, fast `PPCRoundSingle` (`#ifndef DAO_EXACT_SINGLE_DENORMALS`), float `PPCCRRegister::compare` overloads, native AArch64 NEON (`vqtbl2q_u8`, `fcvtzs`, `ucvtf`, `vqaddq`, `vrhaddq`, `vcgtq`).
  - 4-core service offload (`InfoType_CoreMask == 0xF`): audio output, background `uam` compiler, and PGO dumper run on core 3 when unlocked, `-2` on stock 3-core Switch.
- **Ryubing Highever walking verification (`120 LUP+RRIGHT 10; 132 LUP+RLEFT 10; 144 LRIGHT+RRIGHT 10`):**
  - Baseline: `30.7 FPS` (`24.9 ms` median), `26.36 µs/draw` in RenderDk, 8 audio underruns/10s.
  - Opt (non-LTO): `50.6–51.7 FPS` (`16.8–19.6 ms` median), `15.73 µs/draw`, 0 rejected draws, 0 audio underruns, 0 crashes.
  - Final PGO+LTO: up to `55.6 FPS` (`16.7 ms` median, 0 frames >50 ms), `16.44 µs/draw`, 0 rejected draws, 0 audio underruns, 0 crashes across 6,000+ frames.
- **Real Switch Lite hardware verification (`10.0.0.119`, stock handheld `0x92220007`, 720p Highever, `hw-pgo-lto-dao.log`, 200 s / 9,000+ frames):**
  - **44.8–44.9 FPS** (up from 33.5 FPS in hardware run 3: **+34.0%**), median frame time **22.3 ms** (`p95 24.6 ms`, `0 over 50 ms`), **0 crashes**, **0 GPU faults**, **0 audio underruns** (`0 of 1876`, max refill gap `25.9 ms`).
  - **Clocks:** `0x92220007` granted (`GPU 460.8 MHz`, `EMC 1600.0 MHz`, up from `307.2 / 1331.2 MHz`).
  - **GPU breakdown (`22.04 ms/frame`, down from `29.5 ms`, -25.3%):** `scene 14.14 ms` (down from `19.9 ms`, -29.0%), `copies 2.84 ms` (10.3 3D-engine copies, 18.6 fragment barriers), `scene without depth 2.34 ms`, `reflection 1.58 ms`, `rest 0.69 ms`, `clears 0.23 ms`, `320 0.18 ms`, `idle 0.22 ms`.
  - **CPU headroom:** **100% GPU-bound** — RenderDk draw recording dropped to **`13.75 µs/draw`** (~10.7 ms for 778 draws), `the ring waited for the GPU 8.31 ms/frame`, `t2 73%`, `t3 82%` (down from 89–93%). Visual check (`hw-pgo-lto-125s.jpg`) clean at 720p.
  - Remaining gap to 60 fps (16.67 ms) on stock 460.8 MHz handheld GPU is **5.37 ms GPU** (`scene 14.14`, `copies 2.84`, `scene without depth 2.34`, `reflection 1.58`).
- **Rebuild PGO+LTO pipeline:**
  1. `cmake -S switch -B <gen> -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake -DDAO_PGO=generate -DDAO_PGO_DIR=<pgo_dir> -DDAO_UAM_DIR=<uam>`
  2. Run on Switch/Ryubing (`DAO_PGO_INTERVAL_S=30`), pull latest `sdmc:/switch/dao/userdata/pgo/dao_pgo_*.stream`
  3. `python3 switch/pgo_merge.py <pgo_dir> <stream>`
  4. `cmake -S switch -B <lto> -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake -DDAO_PGO=use -DDAO_PGO_DIR=<pgo_dir> -DDAO_SWITCH_LTO=ON -DDAO_SWITCH_LTO_JOBS=8 -DDAO_UAM_DIR=<uam>`

**Previous result (2026-11-01, hardware run 5 then Ryubing):** see "Hardware run 5" below. Before that: a uam with the console-only miscompile fixes (`switch/uam/`), the 460.8 MHz handheld GPU clock, a sampling profiler, native guest memcpy/memset and fewer FPCR writes; the scene still renders cleanly under Ryubing. Not yet run on the console.

**Hardware run 3 (2026-11-01, night):** 33.5 frames/s in Highever, GPU 29.5 ms per frame (scene 19.9 ms;
run 1 had 18.3 frames/s, 54.4 ms, scene 41.5 ms): the single-tile scene, the 460.8 MHz clock and the patched
uam. No GPU fault. The user: most of the picture right, the fire/flames still broken; sound sometimes
stutters or plays much slower. The Switch slept before the profile was written (154 s). Ryubing, same
build: 31.6 frames/s (26.7-27.2 before the lfs/stfs flush-mode change).

Audio findings: the XAudio worker's "95% busy" was the measurement (its 5.3 ms frame sleep wasn't counted
as waiting; fixed, `NoteThreadSleep`). On the console, no "not keeping up" warning (fewer than 100
underruns in 124 s) and one late callback at boot. New 10 s line `Audio output, last 10 s: ... underruns,
longest refill gap ..., frames queued` tells the game being late (underruns) from the output thread
held up (gaps above ~60 ms are heard; three 21.3 ms buffers). Don't set `DAO_AUDIO_DUMP` on the console:
the output thread writes the dump to the SD itself. Ryubing: 0-9 underrun frames of 1,876 per 10 s, gaps
up to 31 ms.

Flames, found under Ryubing (it shows them broken too, so not a console-only fault): a draw dump
(`DAO_RENDER_DUMP=3000`) at the Highever fire has 31 flipbook draws (`vfx0_cs_addv.vsh`) and 18 `vfx0_addv`
draws (both PS `vfx0_addv`, SRC_ALPHA/ONE, DXT1/DXT5 sheets, orange vertex colors), plus 3 draws of
`vfx0.vsh` + `vfx0_volumetexture.psh` on a 128x128x4 k_8_8_8_8 volume whose fetch asks for 8 levels (mips at
14B77000). RenderDk uploaded volumes with their base level only, so the volume aliased into a speckled column
(and the console's "dot grid"). Now 3D textures get their mips (textures.cpp, GetGuestTextureLayout's regions:
power-of-two sizes aligned to 32x32x4 blocks, the packed tail with `PackedOffsetZ`, xenos.h). Under Ryubing the
column is a soft glow now (`build-switch/shots/fire-mips.png` vs `fire-crop.png`). Also: `rcpf`/`rsqf` give 0 for
a zero operand now (Xenia); no game shader uses them, so the library is unchanged (and is reproducible: the
regenerated HLSL is byte-identical). Note `FLT_MIN` in shader_common.h is -FLT_MAX: the rcp clamp keeps signs.

Hardware run 5 (2026-11-01): 3D mips, CopyBlock, XNotify fast path. The bonfire still looks wrong; the user
sees the same on torches, chest shimmer and the red enemy aura (all additive particles), plus text that flashes
garbled before it settles and the minimap's right part with a transparency fault. Audio: 0 underruns in steady
play, 18-72 per 10 s while loading, a few spikes (13 at 94 s, 7 at 144 s). Profile (40 s after 110 s) written to
the console's SD (`userdata/profile.bin`), not yet copied off.

Particles FIXED (2026-11-01, Ryubing): `vfx0_cs_addv.vsh` (the flipbook particles: fire, torches, chest shimmer,
red aura; 31 draws at the Highever fire) fetches position and then texcoord into r1. The texcoord's own patched
fetch fails ComputeEntry's write-mask check, and the fallback search by register took the position's fetch: the
texcoord was read at offset 0 (position xyz as u, v, life), so the flipbook frame changed per corner and each quad
smeared across the sheet (streaks, dot grid). The fallback now skips fetches that another element matched as its own
(draws.cpp); the texcoord reads at offset 12 and the bonfire shows flames. Found by two shader edits (fixed cell
scale; own scale without the frame offset: both clean) after the volume, the DXT sheets (decoded with Xenia's
tiling), UntileLevel (equal to Xenia's Tiled2D on every block), the vertex caches, the constants (uploaded every
draw: no change) and uam (the register-allocated IR is right) were ruled out. The dump frame now also prints the
vertex attributes (`aN=buffer/offset/size/type`); `DAO_DUMP_ALL_FILE=1` writes every draw's vertices and indices to
`userdata/dump_all.txt` (the log cuts lines at ~290 characters).

p11 (Ryubing, 40 s at the Highever fire, after the particle fix): Update 47% busy, command processor 32%, Render
30%, guest audio thread 82A46B58 28% (sub_82A72160 56% of it). Command processor: memmove 24% (from PushDifferences:
the push copies and the shadow; only 15 registers and 4.5 pushes per draw, so Ryubing's JIT inflates it),
`RegistersWritten` 10%, PushDifferences 9%. Update: NtSetEvent 7.6% and NtClearEvent 4.4% inclusive, mostly
`pthread_mutex_lock` (LookupHandle's global `s_handleMutex` plus a shared_ptr copy per call; contended locks are host
syscalls under Ryubing). Render: sub_82663EE8 (a vector<16-byte>::insert(n) copy loop) 7.9% self. Not changed:
needs the console profile first. The fetch fix changed only `vfx0_cs_addv`'s layout among the 24 in the dump frame.

Particles, ruled out under Ryubing with the extended draw dump (now: VS/PS c0-c3, the first 4 vertices, the
vertex remap codes): the flipbook constants (`mml_vContactSheetParams` 2,2,4: a 2x2 sheet), the quads (squares
7-9 units), the UVs (0/1 corners, life in z), the vertex colors (R/B swapped turns the fire blue: the order is
right), the texture (a dumped 64x64 DXT1 sheet decodes to 4 soft puffs with RenderDk's tiling) and the mips
(`DAO_TEXTURE_LOD_BIAS=-4` sharpens them but they stay separate sprites). `vpkd3d128` matches rexglue/Xenia.
Still open: the output side (blend, target format) and the `vfx0_volumetexture` draws.

XenosRecomp (all 499 shaders): a vector and a scalar op of one ALU instruction read the registers as they were
before the instruction (Xenia computes both, then stores both). The translator wrote the vector result first, so a
scalar op reading the same register and component saw the new value. Now it snapshots the register (`rS`) when the
vector write overlaps the component the scalar reads: 33 shaders, among them static1*, prop1*, ch1*/ch2*, cloth1,
face0_ds2, instancing1 and pssm* (e.g. static1's light attenuation `rcp(r10.x)`). Not in the particle shaders.

Text: Scaleform's glyph cache (one 1024x1024 k_8 texture, sampled by `sf_text.psh`) is rewritten on the CPU
when new text appears; as a stable texture it was rechecked every 32-39 frames, so new glyphs showed stale for up
to a second. Textures `sf_text` samples are now checked every frame (`every_frame`: 1 MB hashed per frame,
~0.2-0.3 ms on the console while text is shown).
Mid-frame updates: a once-per-frame check still misses glyphs written after the first text draw of a frame.
The game sends a coherency request (COHER_STATUS_HOST with the texture-cache bit, base 0x0A30 and size 0x0A2F)
for each CPU-written range; the command processor (ring thread only) now passes it to
`RenderDk::InvalidateTextureRange`. That marks the overlapping textures (base or mip range) for a whole-fingerprint
recheck at their next bind, even within the frame. Under Ryubing the glyph cache (15A97000) is hit when text
appears; the steady cost is one 1280x720 texture (12D96000) about 3 times a frame, so 1.35 MB hashed per frame
instead of 0.09 MB. Frame rate unchanged (27 fps). The texture report line counts "coherency invalidations".

Volumes: fingerprinted from their stored bytes (base and mip ranges) before untiling, as 2D textures; an unchanged
volume is no longer untiled with all its mips on every recheck (`ReadVolume` was 4.5% of the command processor in p10).

Minimap (open): drawn by Scaleform (`sf_strip` + `sf_textcolor`): the 512x512 DXT1 area map (`18885000`, decodes
cleanly, unexplored parts dark in the art), a 32x32 soft round alpha mask and a 256x1 white-to-black gradient (clamp
to edge), plus the player marker drawn to a 160x160 texture (resolve dump: just the marker). None has a hard edge,
so the lighter rectangle comes from how the layers combine. Found: the layer is the draw of the 32x32 round
alpha texture (`189D7000`, 54 indices, `sf_strip` + `sf_textcolor`, stencil ref 4): skipped
(`DAO_RENDER_SKIP=189D7000`, now also matching t0's address) the rectangle goes; skipping the gradient doesn't.
That layer darkens the map toward the rim; one screen-aligned quadrant beside the marker stays undarkened, while
the layer's geometry is rotated ~45 degrees with the map (mvp in vc0-vc3, xy16 positions in twips, texgen in
vc4/vc5). Not the constant pushes (`nfsmw_dk_constants_per_differences=0`: same) nor the geometry store
(`nfsmw_dk_geometry_mb=0`: same). The full draw (18 triangles, non-indexed) is the minimap's view cone: a 90 degree
wedge from the player (texgen vc4/vc5 puts its apex at the round texture's centre, alpha fading outward), drawn white at
60% (`cmul` pc2), atlas pc4 = 0,0,1,1. With the map turned 45 degrees its edges are horizontal and vertical, so it
reads as a rectangle beside the marker. Everything RenderDk gets for it is consistent: probably the game's own view
cone, not a fault (to confirm against the Xbox 360 or PC game). Dump
tools: `DAO_DUMP_TEXTURE=<hex address>[,...]` writes those textures' first 256 KB at the dump frame
(`DAO_RENDER_DUMP`); the dump also lists VS/PS c0-c3, the first 4 vertices and the vertex remap codes.

Performance, a subagent's analysis (Ryubing profiles p9/p10 plus the console's hw-run5.log):
- On the console the render thread (t3, DragonAge::Render) is 89-93% busy: guest CPU time matters there; under
  Ryubing the same thread looks idle in profiles (Ryubing hides compiler-level gains).
- `?fffffffff7b00000` in the reports is a zero return address at a thread's root, not work.
- GCC treated each volatile guest load as clobbering all memory (ctx too), so context registers were spilled and
  reloaded around every load. Guest loads are now `asm volatile` with an "m" operand (`switch/gcc_compat.h`,
  `DAO_GUEST_ASM_LOADS`, DAOGuest only): 8-13% fewer instructions and about half the context traffic in the hot
  functions measured (reverb `sub_82A72160` 5834 -> 5355 instructions).
- Fewer flush-mode (FPCR) writes: double-precision ops and vector int/float conversions don't change FTZ
  (`DOUBLE_MODELESS`, scripts/patch_recompiler.py); flush-mode references in ppc_switch 22780 -> 15287.
- `Event::Reset` skips the dispatcher lock when the event is already clear (NtClearEvent/KeResetEvent).
- Under Ryubing: unchanged 27 frames/s over 240 s, the scene renders; to be measured on the console.
- Fused multiply-add (2026-11-01): scalar fmadd/fmsub/fnmadd/fnmsub (and their single forms) as `PPC_FMA`
  (patch_recompiler.py FUSED; rexglue-sdk-nx uses std::fma): one rounding as on the console, one A57
  instruction. The PC build without FMA (sandybridge) keeps multiply + add. ppc_switch: 28,435 uses; the ELF
  has 29,872 fused instructions (was 1,470) and 64,700 fewer fmul/fadd/fsub; reverb `sub_82A72160`
  5355 -> 5288 instructions. Ryubing p12: renders, 27-28 frames/s and thread loads unchanged (Ryubing hides
  this). VMX vmaddfp stays unfused (as rexglue-sdk-nx).
- Command processor: PM4_COND_WRITE to a register now tells the render sink (`NoteWritten`), like REG_RMW.
- Ruled out (p11/p12, Ryubing): NtSetEvent's 7.6% inclusive on Update is stale frame pointers (the samples'
  own PCs are unrelated guest code); `sub_82663EE8` (render, 7.9%) has every sample on its first instruction
  (JIT block-entry skid); the render thread's memmove is the game's memcpy through the host hook.
- `non_argument_as_local`: not worth it. In the hot audio code values already stay in registers (the ctx
  stores are write-only); it needs an audit of r12/r11 entry arguments (__chkstk, __save/__rest, EH funclets),
  which sa2-nx's notes show is large.
- Occlusion queries (dao-android's lead: the game culls with them; `d3d_queries.cpp` turns that off). Now
  wired to RenderDk's async queries behind `DAO_OCCLUSION_QUERIES=1` (command_processor.cpp `ZpassEvent`,
  render_deko.cpp). DAO's protocol (sub_82CC6EE0): a 64-byte record per tile, begin snapshot at +32, end at +0
  with ZPass_A/B = 0xFFFFFEED until written; the game sums end - begin of ZPass_A + ZPass_B, little-endian,
  and may spin on a pending one (the CP polls and submits while idle). Ryubing: renders, nothing missing,
  but 1,170 draws per frame instead of 700 (the query boxes) and 18 instead of 27 frames/s: off by default.
- NEON (with BLACK-XBERecomp's and chaostheory-nx's notes): VMX already lowers to NEON (no simde calls in the
  ELF; vspltw is one `dup`, the lvx byte swap one `tbl`); memcpy/memset run natively. Both projects found
  hand-packing scalar guest code into NEON gains little (chaostheory-nx's dot3: 110 -> 115 instructions);
  their wins were native rewrites of specific hot routines. Ryubing can't pick those: its samples land on the
  function's first instruction (`sub_82663EE8`: 24 of 24), so the target list needs the console profile.
  vmaddfp stays unfused (rexglue-sdk-nx); scalar FMA is right for PowerPC (Black's "no FMA" is about x87).
- rlwinm as a left shift (`slwi`, 32,753 sites; patch_recompiler.py OLD_RLWINM; sa2-nx's rotate_word_shifts
  idea): GCC made ror + and of the rotate form. Guest code 13,343,470 -> 13,320,809 instructions (ror 40,009 ->
  8,741). Ryubing: reaches the scene, 700 draws, same frames/s.
- Flush-mode switches (2026-11-01): counted (a temporary counter on every FPCR write, Ryubing, Highever): 1.03
  million per second, 37,700 per frame, from functions that interleave single-precision scalar math with VMX
  (`sub_82595468` 30%, `sub_8256F528`, `sub_822CFD90`, `sub_8254C390`, the reverb `sub_82A72160`). sa2-nx's SA2
  made 1,368 per frame; its flow proofs removed checks, not switches. Now single-precision arithmetic (fadds,
  fsubs, fmuls, fdivs, fmadds and its variants, fsqrts, frsp, fres) rounds through `PPCRoundSingle`
  (patch_recompiler.py SINGLE_ARITHMETIC): exact in either mode (a result in the single's denormal range is rounded
  at 2^-149 by hand; a host test over 16 million values in all four rounding modes matched plain rounding without
  flush-to-zero, apart from double-denormal inputs as with DOUBLE_MODELESS). Disable sites in ppc_switch
  13,820 -> 6 (FCTID), enable sites -> 1,307; switches 37,700 -> 18 per frame, the same 701 draws. The fast path is
  fabs, compare, branch and the conversions; the slow path's nearbyint is an inline `frinti`.
- Forced inlining: GCC had left the context helpers out of line in large functions (36,143 calls to
  PPCRoundSingle, 15,456 to PPCSingleToDouble, 13,284 to PPCDoubleToSingle, 2,237 to the CR's double compare),
  each a call that clobbers the caller-saved FP registers. They are now `PPC_FORCE_INLINE` with their denormal
  paths as cold out-of-line functions: an lfs is ldr, rev, tst, b.ne, fmov, fcvt. Guest code 15.4 -> 18.4 million
  instructions, mostly the cold stubs at the function ends. Ryubing: 700 draws, 27 frames/s.
- Dispatcher lock (2026-11-01, temporary counters, Ryubing, Highever): 23,000 acquisitions per second, 9,200
  contended (40%); 13,500 per second were polls (timeout 0, threads 2, 7, 8) that all found nothing signalled.
  Such a poll now returns the timeout without the lock when the objects' state says unsignalled
  (`MaybeSignaled`, atomic peeks for events, semaphores and timers; other objects and alertable polls take the
  lock as before; a poll racing with a signal is ordered before it). Result: 6,300 acquisitions per second,
  3,800 contended; critical-section waits 2,000 -> 220 per second; the polls' rate is unchanged (13,900, so no
  loop spins faster). The remaining contention is the blocking waits themselves (per-object locks would be the
  next step, if the console profile shows svcArbitrateLock). Ryubing: 701 draws, 27-28 frames/s.
- Resolves (frame dump, Highever): 12 per frame, all used; only the minimap marker's 160x160 is resolved twice
  in a row (negligible).
- Profiling for the console: the sampler's frame chain is intact in guest code (x29 is never a general
  register; 37,656 of 51,457 guest functions keep a frame record, the rest are leaves: lr has the caller).
  ~1 ms round-robin over ~26 threads gives each ~35 samples/s: profile 120 s for 1%-level functions
  (`DAO_PROFILE=120,90`). New: `profile_report.py --waits` (where a thread blocks: the system call's caller
  and the frames above), and a per-10 s frame-time line (median, p95, p99, max, frames over 50 ms) from
  render_deko.cpp; Ryubing: median 37 ms, p95 44, max 56-68.
- Reference pass (2026-11-01): dao-android's runtime differs from ours only in Android memory mapping and an older
  command processor (one register write per value; ours batches); its 14 game hooks are all in ours (16);
  same recompiler options. daodroid's runtime is Xenia-Vulkan glue and a profiler. Nothing left to port.
- Not done: waking waiters after the dispatcher unlock, `NoteImport`'s thread-local access in release builds.

Boot: test runs (DAO_PROFILE or DAO_INPUT_SCRIPT) keep the console awake (`appletSetMediaPlaybackState`);
`DAO_STAY_AWAKE=1/0` overrides. Run 4 slept at 15 s with nobody at the controls.

Command processor (p9): its memmove is `dkCmdBufPushConstants` copying changed constants (inherent; unchanged
ones are already skipped 64 bytes at a time) and the volume reads, which made a memcpy call per texel: now a
fixed-size copy (`CopyBlock`, textures.cpp). `RegistersWritten`'s 10% are all on its first instruction: skid
from the packet reads before it, not its own work.

Locks (p9, Ryubing): the Eclipse workers spend ~48% of their samples in svcArbitrateLock, the update thread 11%,
on the kernel's one dispatcher mutex (objects.cpp `LockDispatcher`: WaitMultiple, Event::Set, XNotifyGetNext),
entered from contended guest critical sections (they already spin 1000 rounds first). The code under the lock
is short; Ryubing runs each system call on the host, which inflates this. Per-object locks or notifying after
the unlock (thread-local waiters: a thread could exit while being notified) would be the change, if the console
profile shows the same; on the console the GPU is the limit (run 3: 29.5 ms GPU at 33.5 fps).
`static1_s2.psh` (the top GPU shader) is the game's lighting: 8 shadow-map compares, three light vectors, a normal
map; the translation adds only rcp/rsq clamps. Cheaper only with visible trade-offs (fewer shadow taps).

Earlier flame notes (`vfx0_volumetexture.psh`, 3D textures 256x256x4 k_8 and 128x128x4 k_8_8_8_8, both tiled): ruled
out by reading code: the pixel shader (no division; sample * constants * vertex color, alpha test), the
3D untiling (`OffsetTiling3D` equals Xenia's `Tiled3D` on every texel of both sizes), the upload
(`dkCmdBufCopyBufferToImage`, depth = slices) and the wrap modes. Next, one console run with
`DAO_DK_VOLUMES_EMPTY=1`: plain flames = the volume path; still broken = the vertex side (texture
coordinates; the Xenos multiply rule 0 * Inf = 0 and NaN differences, which Ryubing's host GPU hides).

Shaders: hardware run 3 found the DKSH cache rejected (made before the uam fixes; correct) and compiled 64
shaders on the spot (34 PS, 30 VS): 16.3 s of command-processor stalls in the first minute, ~350 ms each at
the scene load. Now `DAO_DK_COMPILE_BACKGROUND_ONLY` (default on, 0 = off; rexglue-sdk-nx 678f3ff's
`deko_compilar_solo_en_fondo`): a shader missing from the cache compiles on the worker while its draws are
skipped. Ryubing with no cache: no compile on the spot, draws back in full (701) once the worker caught up
(~20 s there; uam is ~20x slower under Ryubing than on the console). The console saved a new cache (69
entries); Ryubing's cache is accepted by the same build (same uam), so either can seed the other.
p9 (Ryubing, after the lfs/stfs change): samples right after an FPCR write 10.8% -> 4.6% (Update),
12.1% -> 0.8% (Render), 25.4% -> 7.9% (audio).

**Resume here:**
0. (2026-11-03) hw-run9 with `DAO_PROFILE` (`build-switch/hw/dao-boot.nro`: five CPU hooks plus the
   vertex remap folding, both checked under Ryubing): compare fps by draws with hw-run8, Update/Render busy
   shares and the GPU ms per frame (`DAO_DK_FOLD_REMAPS=0` for the A/B). Before commit: drop the
   `DAO_RENDER_LOOP_SPIN` switch in gpu/video.cpp. Ryubing A/Bs: check `pgrep -a Ryujinx` first (other
   projects' runs halve fps when they overlap).
1. Hardware run 3 (`build-switch/hw/dao-boot.nro` is built with everything below):
   `nxlink -a 10.0.0.119
   -s build-switch/hw/dao-boot.nro 'DAO_PROFILE=40,110' > build-switch/logs/hw-run3.log`.
   Check: the glitches and the GPU fault (patched uam), the `GPU clock:` line, frames/s, then
   `switch/profile_report.py userdata/profile.bin build-switch/hw/dao-boot.elf` for the
   console's own hot spots (Ryubing's JIT hides FPCR and memory costs).
2. Single-tile scene is the default now (2026-11-01, -45% draws): measure it on the console
   (`DAO_SCENE_TILES=0` for the old two tiles) and check other areas for clear artifacts.
3. Flames: fixed under Ryubing (texcoord fetch, see "Particles FIXED"); confirm fire, torches, chest shimmer and
   the red aura on the console. Earlier: 3D textures have their mips now; check the Highever fire
   on the console (`build-switch/hw/dao-boot.nro`, ELF `build-switch/logs/hw-run4.elf`).
   `DAO_DK_VOLUMES_EMPTY=1` remains as a switch that replaces 3D textures.
   `build-switch/hw/dao-boot.nro` (20:54) also has lock-free polls, single-precision math without flush-mode switches, the coherency invalidations (text flash), fused multiply-add, the slwi shifts, frame-time lines (and opt-in `DAO_OCCLUSION_QUERIES=1`); run it with `DAO_PROFILE=120,90`: compare frames/s and the profile
   (keep its ELF as `build-switch/logs/hw-run6.elf`); the old run 5 profile is still on the console's SD.
4. GPU time (the console's limit): the hot pixel shaders are `static1_s2` (~21 ms per frame),
   `static1_nolit`, `static1_s1`, `ch1_s2`. Ideas from sa2-nx (reading only): fewer full
   barriers (30.5 fragment barriers per frame), skipping duplicate resolves, a shipped DKSH
   cache (first boot compiles ~16 s).
5. CPU: run `build-switch/o3/dao-boot.nro` on the console with the same profile and compare
   it with the -O2 one. Not done: LTO/PGO, hot functions first in `.text`.
6. Hardware runs: Switch in hbmenu netloader (Y); the netloader closes when the NRO exits.
   Nothing else may listen on TCP 28771.

Later (user's call): blacklist-nx plans one shared English fork of rexglue-sdk-nx for all rexglue ports
(notes: `~/Projects/blacklist-nx/docs/sdk-english-translation.md`); `switch/renderdk` could move onto it.

Ryubing notes: the emulator is shared with other projects (the runner refuses to start a
second instance; wait). Its SD card is `~/.config/Ryujinx/sdcard`: game files in
`switch/dao/game/` (hard links of `~/Games/DAORecomp-switchdev/game`), optional log (`DAO_SD_LOG=1`) in
`switch/dao/userdata/dao.log`, environment in `switch/dao/env.txt` (`KEY=VALUE` lines).
Under Ryubing the guest runs slower than on hardware; scripted presses
must be held (3 s) since the update thread polls input only every few seconds at times.
Ryubing can't run libgcc's unwinder (any C++ throw ends the process; `__cxa_throw` is
wrapped to log the type and a frame-pointer chain) and doesn't deliver data aborts (its
PC is the translated block's start; registers are exact).

Plan: [switch-port-plan.md](switch-port-plan.md). Newest entries first below.

## Manifest (2026-10-30)

| Input | Version |
| --- | --- |
| This repo | `eb2360a` (branch `switch`, from `main`) |
| Disc image | `da1.iso` (repo root, gitignored), 7,838,695,424 bytes; SHA-1 `dc3b3b67486ca3ee22993c9a97a39422a137f13c`, SHA-256 `348563a3acf856551e2b88029a68b0f286017d97fdeb66da8cf9ca718a049053` |
| Base build | `default.xex` SHA-1 `532c0ec164f44bc8784cc0e8f6f67f72c1ed3751`, matches `installer/deps.py` `GAME_XEX_SHA1` (EN/IT/ES disc, media ID 186A1115) |
| devkitA64 | r30 (gcc 16.1.0, binutils 2.46.0, newlib 4.6.0.20260123) |
| libnx | 4.12.0 |
| deko3d | 0.5.0 |
| UAM | 1.1.0 + `switch/uam/uam.patch` (no dual issue, stall 2 before a block, defined sched) |
| switch-tools | 1.13.1 (`elf2nro`, `nacptool`, `nxlink`) |
| switch-ffmpeg | 7.1 |
| ripgrep | 15.2.0 |
| Emulator | Ryubing `~/Experiments/kisak-ops/ryubing/publish/Ryujinx`, profile `~/.config/ryubing-multipass`, runner `kisak-switch-v2` `0744755`; version not yet recorded |

Donor checkouts (`/home/falk/Projects/references/`):

| Checkout | Revision | License |
| --- | --- | --- |
| `dao-android` | `02034e9` | MIT (DAORecomp contributors) |
| `daodroid` | `a57f6ff` | MIT |
| `rexglue-sdk-nx` | `678f3ff` | BSD-3-Clause (includes `RenderDk`, Xenia-derived) |
| `ds2-nx` | `61e819e` | GPL-3.0 app code; its SDK patches BSD-3-Clause, shader translator changes MIT |
| `xbox360-nx` | `7c19300` | GPL-3.0 |

Still missing: the patched UAM, DXC and SPIRV-Cross versions, the Ryubing version.

## Log

### 2026-11-03 (GPU: uam output audit, vertex input remaps folded)

Audit of what uam makes of the hot shaders. Method: a debug uam build (`/tmp/uamdbg`, not kept) that prints
the final nv50 IR after register allocation (`UAM_PRINT_FINAL=1`; Mesa's INFO sent to stderr), run on the
library GLSL as the console sees it (spec define prepended). Outputs in `build-switch/shader-audit/`.
- Pixel shaders (`static1_s2`, `static1_nolit`, `static1_s1`, `ch1_s2`): compiled reasonably. The Xenos
  saturate/clamp emulation is ~9% of instructions, of which only ~2.5% can be dropped safely. Not changed.
- Early Z already works for them: no alpha test, and the discard is folded out by the spec constant.
- Vertex shaders were the waste: every input fetch goes through `remapInput`, a loop with branches over
  the 16 `g_InputRemap` codes read from the shared constants (bytes 296-359). About half of each vertex
  shader was that loop.

Fix: fold the remap codes into the vertex shader (switch/renderdk draws.cpp `FoldInputRemaps`).
- Each `floatBitsToUint(g_UboShared_1.v[N].c)` read in that byte range is replaced with the draw's code
  (from `VertexInputDk::remaps`) as a literal; Mesa then folds the loop away.
- Only the codes a shader reads count: `RemapKey` is a 32-bit XXH3 of those (never 0). It goes into the
  loaded-shader key, the DKSH cache key (`CacheDksh::Key::remaps`, stored in the formerly zero padding of
  each 24-byte entry, so old caches still load) and the name (`VS n.. ... R%08X`).
- A missing folded variant compiles on the worker; the generic shader draws meanwhile.
- `DAO_DK_FOLD_REMAPS=0` turns it off.
- Host check: all 136 library vertex shaders compile folded, 74583 -> 37336 instructions in total. The C++
  fold gives the same DKSH as a python reference fold. Estimate: ~2 ms per frame for `static1` alone at
  ~500k vertices on the console.
- Ryubing, 300 s (`ryu-fold.log`, guest log `ryu-fold-dao.log`): Highever at 27-28 fps (Ryubing is CPU
  bound), 701 draws per frame, 0 rejected, no faults. Shaders: 90 from the cache, 30 compiled in the
  background, none on the spot.
- Picture A/B (`build-switch/fold-ab/`): frame 5000 dumped with folding on and with `DAO_DK_FOLD_REMAPS=0`.
  The shadow map is bit-identical; the scene matches (same geometry and objects). The remaining small
  differences are in lit areas and the character, consistent with torch flicker and the idle animation
  (the dump frame isn't the same game time in both runs).
- `build-switch/hw/dao-boot.nro` rebuilt with it (and the five CPU hooks): hw-run9 measures both.
- Checked after blacklist-nx's lead (they folded a per-fetch texture sign word, PS -56%): our XenosRecomp
  applies signs at build time, so there is no such word. Our other per-draw words are `g_Booleans` (byte
  256) and `g_SwappedTexcoords` (260). 47 PS read them, none of the hot four (`static1_s1/s2`, `_nolit`,
  `ch1_s2`). Folded (debug uam, `/tmp/boolfold`): PS 28083 instructions -> 14326 with all bits 0, 24277 with
  all 1; VS -1 to -3%. Mostly uniform branches that skip their bodies at run time, so the real saving is
  far below the count. Not done; worth it only if the console's per-shader GPU profile shows `static1`,
  `face0` or `ch1*` (the boolean users) high.

### 2026-11-02 (branch review: fixes)

A whole-branch review (as for a PR). Ten findings, all checked against the code:

- Rename over an existing file fails on Horizon's FS. New `dao::ReplaceFile` (files.cpp): on
  `__SWITCH__`, when the rename fails and the target is a regular file, it removes the target and
  renames again. Used by WriteFileAtomically, SaveSetting (xam.cpp) and FileRenameInformation
  (xboxkrnl_io.cpp).
- vfs.cpp CaseInsensitive had two problems:
  - A missing component returned the whole path as spelled, so a create under an existing folder
    spelled in another case made a second folder. It now keeps the resolved prefix and appends
    the rest as given.
  - The listing cache was never invalidated. `VfsForgetListings()` clears it after NtCreateFile
    creates something and after a rename. It doesn't re-read on every miss, because mod overlays
    miss on every lookup.
- render_deko.cpp: clearing the shader cache (8192 entries) on a pixel-shader load freed the
  words m_vsCode points to. The current vertex shader's node is now extracted and put back
  (node handles don't move it).
- sampler.cpp: registration takes a mutex, since two threads naming themselves at once took the
  same slot. Not fixed: a stale handle of an exited thread. Pausing it fails and the sample is
  skipped; a reused handle value would sample another thread under the old name. Diagnostics
  only.
- memory_switch.cpp, two fixes:
  - CommitPhysical marked a physical chunk present (the lock-free fast path) before its views
    were mapped. Backing now has its own bit (viewMask kBacked), and present is set only after
    the views are mapped.
  - A failed virtual commit subtracted backing bytes it never added (stats underflow). The bytes
    are now counted as soon as the backing exists.
- memory_switch_exc.cpp: the Spanish donor identifiers and static_assert texts are now in English
  (REX_EXC_SLOTS/STACK/DUMP, g_rex_exc_stacks/dumps/busy, .Lrex_exc_next/taken).
- thread.cpp, the POSIX SampleHostStack (desktop Linux only):
  - A timed-out caller could return while the SIGUSR1 handler was still unwinding into its stack
    frame, and the handler's late sem_post would complete the next request. Now the handler
    takes the request with an atomic exchange. A caller that times out and finds the request
    taken waits for the post.
  - Added the missing `<csignal>`, `<sys/syscall.h>` and `<unistd.h>` includes. Checked with
    clang -fsyntax-only only; no desktop build tree exists.
- command_processor.cpp WAIT_REG_MEM: after 64 yields it sleeps 20 us. Horizon's yield only gives
  way to threads of the same priority, so a higher-priority CP thread could starve the writer
  until the 2 s timeout. Left as is: the CP thread's priority and core mask. Changing them needs a
  console measurement.
- deko_present.cpp includes gpu/command_processor.h instead of redeclaring SetSwapHook. Fixed
  stale comments in sdl_pad_switch.cpp (face buttons go by position) and platform.h
  (posix_memalign comes from boot/libc_supplement.c).
- Not changed: the wait and read statistics in objects.cpp. Each blocking wait costs two clock
  reads and a few atomic adds (about 1k per second, well under 0.1%), and they feed the
  "Busy threads" line the profiling uses.

Result: game and hw trees build with no errors. Ryubing, 300 s (ryu-review.log): Highever at
27-28 fps, 700 draws per frame, frame 7800, no faults, no new warnings. (The `VdSwap #5000`
marker never matches: the swap line prints every 600 frames.)

Spanish: the Haiku scan found leftovers in switch/renderdk (comment fragments, the donor's file
names, GLSL `efectos`/`saturado`, `NFSMW_DEKO3D_DEPURAR`) and `.Lrex_exc_pide`; translated, the new
names added to UPSTREAM_NAMES.tsv. A word-list check of all ~32.7k added lines finds none left. The
opencode free models (account-wide limit reached) checked nothing.

Hardware run 8 (`build-switch/logs/hw-run8.log`, ELF `hw-run8.elf`; everything above plus the
guest-memory codegen). It ran 240 s and exited cleanly: no faults or timeouts. Steady-play fps by
draws per frame (10 s windows with < 30 textures created):

| Draws | hw-run6 | hw-run8 |
|---|---|---|
| 250-399 | 39.7 (27 windows) | 41.8 (7) |
| 400-499 | 36.3 (11) | 40.5 (2) |
| 500+ | 31.8 (7) | 32.1 (5) |

So +5-10% where t2 bounds the frame; 500+ draws are bound by the GPU too (27-28 ms per frame). t2 is
still 96-100% busy in steady play. Profile (copied off over ftpd as `build-switch/logs/hw-run8-profile.bin`, report
`hw-run8-profile.txt`): busy Update 90%, Render 76%, GPU CP 37%, Guest 16 36%, workers 10-11% each.
- Update has no hot spot: the top function is 3.4% of its own samples, a flat game-logic profile.
- Render: `sub_8264EDC8` is 51% of the render thread's own samples. It is the render thread's command
  loop: it calls sub_8264DFB8 while a counter is > 0, and otherwise spins on that counter and a quit
  byte with no yield (a dedicated hardware thread on the 360). That is about 0.4 of a core spent waiting,
  on a CPU where Update is the limit. Candidate fix: a hook that yields and then sleeps briefly when idle.
- Workers: `sub_82595468` 7-10%.

Update thread by instruction (sampled PCs disassembled, `/tmp/daoprof/pcs.py`): about 34% guest-memory
loads, about 12% `fcvt s,d` (the generated code computes single precision in double and rounds after
every operation), about 7% context loads and stores. Memory-bound game logic; NEON only pays off in
float leaf functions.

Work from that profile (built, not yet run on the console or Ryubing; Ryubing was busy with another
project):
- Render command loop hook (`RenderCommandLoopHook`, gpu/video.cpp, replaces `sub_8264EDC8`): the same
  loop, but when idle it spins 64 times, yields 64 times, then sleeps 20 µs per poll.
- NEON/float rewrites (new `DAORecomp/cpu/hot_functions.cpp`, `GAME_HOOK_ONE`, disc build only; host tests in `/tmp/neontest`, not kept):
  - `sub_82FDA900` (3.1% of Update): 2x3 affine matrix multiply. 40 instructions instead of about 970.
    Falls back to the original if A and B overlap.
  - `sub_8310E7E8` (1.5%): a box against up to 32 planes, 4 planes per NEON pass.
  - `sub_82FDAD60` (0.7%): a rect through the affine matrix, bounds of its corners. Scalar float with
    explicit fma (8 values, operand order differs per corner).
  - Each float operation rounds once, as on the console (the generated fmadds rounds twice, through
    double). Denormals follow the host's flush mode.
  - Host test (x86 with SIMDe; its `vfmaq_laneq_f32` is not fused, so the code uses `vfmaq_f32` with
    `vdupq_laneq_f32`) against the generated originals, random and edge values with NaN and infinity:
    12M matrix values, 2M box tests, 4M rects, all bit-identical. Note: PPC `bge` is "not less", taken
    on unordered, which the first versions got wrong for NaN.
  - `sub_8305F5F8` (3.4%, the top Update function): a UI node's bounds (children through the
    virtual +40 with the parent matrix times the child's, then the node's own via sub_8308F418 and
    sub_82FDAD60). Plain C++ with the same guest frame (the callees write into it). Host test with
    random trees (recursion, null children, empty/NaN/infinite rects): 300k trees identical; two
    mutations (one NaN-only) are caught.
  - Ryubing with all five hooks: 6000 frames, no faults; frames/s within the emulator's noise (an A/B
    with `DAO_RENDER_LOOP_SPIN=1`, the game's own loop, gave the same 25-27). The console decides.
  - Skipped: `sub_825F3B48` (slerp: the generated code makes
    frsqrte/fres exact, so a NEON estimate would change results), `sub_82694548` (small, frsqrte).
  - Larger idea, not done: float type tracking in the recompiler, so single-precision chains skip the
    double round trip (the 12% `fcvt`).

### 2026-11-02 (CPU: guest memory codegen, build cache)

Why: hw-run6.log has the update thread (t2) 96-99% busy and render (t3) 82-87% in steady play. Not
spinning: ~1,000 Sleep(0) yields/s in all threads, ~70 object waits/s on t2; so guest code. The console
profiles of runs 6/7 are still on its SD (Switch offline).

- Guest stores as `asm volatile` with an "=m" operand (gcc_compat.h, `DAO_GUEST_ASM_STORES`): a volatile
  store made GCC spill and reload ctx as the volatile loads did. Plain guest loads (`DAO_GUEST_PLAIN_LOADS`,
  CMake option, default ON; OFF = the asm loads) with `PPC_LOOP_BARRIER()` at every loop head
  (`switch/loop_barriers.py`, run by recomp-switch.sh; a label a later goto jumps back to: 42,261). The
  barrier is an "+m" on the 4 GB guest window, so ctx and host locals stay in registers while polling
  loops reread guest memory (renut-nx's step 3 / marathon-nx's `PPC_LOOP_BARRIER`, written anew).
  Measured on ppc_recomp.53.cpp (A57, -O2): 124,988 -> 117,632 instructions with asm stores, 111,203 with
  plain loads too (-11%); `sub_82595468` (update thread's top) 9,052 -> 7,379; `sub_8259DEB8` 9,703 -> 5,638.
  Plain stores were worse (117,059 and ctx reloads back: GCC doesn't keep plain may_alias stores off ctx).
  Ryubing: Highever, 700 draws, 27 fps, no hang over 280 s (Ryubing hides the gain). Console: to measure.
  Risk to watch: a hang = a polling loop that doesn't go through a label (none known).
  loop_barriers.py leaves a marker line in ppc_recomp_shared.h; with plain loads CMake refuses a ppc_switch
  without it (a regeneration rewrites the header), and rechecks when the header changes.
- Donors (references/, reading only): `katamari-nx` (GPL-3.0) and `renut-nx` (no license), both
  ChanseyIsTheBest. renut credits masseffect-nx with +15-20% fps from non-volatile guest memory. Still
  open from them: PGO+LTO (renut docs/pgo-lto.md: `-fprofile-info-section`, no
  `-freorder-blocks-and-partition`, xxHash `XXH_FORCE_MEMORY_ACCESS=0`), hot functions as copies with
  registers in locals (katamari: 1,499 functions; needs the console profile), four-core mode (audio threads
  on core 3), stwcx. without the trailing dmb, read-only image loads as constants, dead ctx writes.
- stwcx./stdcx. (547 sites) through `PPC_RESERVED_CAS` (patch_recompiler.py, ppc_context.h): on AArch64
  an acquire-release CAS (`ldaxr`/`stlxr`, no `dmb ish` after it as `__sync_bool_compare_and_swap` had).
  isync isn't emitted, so the CAS's acquire stands in for the lock idiom's isync; sync/lwsync stay fences.
  Other hosts keep `__sync`. Applied to the existing ppc_switch by the same text change (no regeneration).
  Ryubing: Highever, 701 draws, 28 fps, no faults.
- Direct calls (`switch/direct_calls.py`, not applied): every guest call goes through `sub_X`, a weak noinline
  alias; only 15 functions are hooked (GAME_HOOK; 13 in the ELF), 323,414 call sites. On one file only 135 of
  ~1,100 calls have a target in the same file and the code is unchanged (same `bl`): worth it only with LTO
  (then with `-fno-semantic-interposition`, since the guest code is -fPIC). Next with an LTO A/B on the console.
  Self-calls stay on the alias: a direct one could become a tail-recursion loop with no PPC_LOOP_BARRIER.
- `-fno-math-errno`: drops 13 cold sqrt calls but the file grows 1%; not taken.
- `references/xbox360-switch-performance.md` (cross-port summary): of its codegen list DAO has register
  locals, no MSR lock, FPCR reduction, non-volatile memory + loop barriers, CAS without barrier, native
  memcpy/memset. Left: LTO/PGO (NFSMW gain, ME none), `-O3` (ME keeps it; build-switch/o3 unmeasured),
  machine copies of hot functions (console profile), Sleep(0) as a yield with core migration (minor here).
- XboxXBE-Recomp (BLACK-XBERecomp, chaostheory-nx) already has plain memory with `X86_BARRIER` on back
  edges and registers as locals; narrowing that barrier to the guest window: -0.1%/-0.0% on two SC3 files.
- Build: ccache through CMake (`DAO_CCACHE`; PCH sloppiness, 25 GB; build dirs don't share hits: the PCH
  embeds its build dir, hw and game differ by 2,244 bytes); guest code with `-g1` (`DAO_GUEST_DEBUG`; line tables for addr2line) instead of -g.
  Measured: clean build 434 s cold (451 steps, the libraries too), 5 s from the cache (435/435 hits);
  ELF 430 -> 212 MB, NRO unchanged in size. A regenerated ppc_switch still misses for every changed file.

### 2026-11-02 (GPU frame time: copies and the profiler)

Goal: the console's GPU frame (21.5 ms steady, 25 typical) toward 16 ms. Not yet measured on the console.

- Front buffer: VdSwap's null swap packet doesn't patch the fetch constant, so Present read a stale
  base (0x10000000) and never matched the frame's last copy (129FE000); the lazy front buffer never
  fired and one full 1280x720 copy ran every frame (~0.7 ms on the console). `render_deko.cpp` Swap now
  puts the packet's front buffer (physical) into the swap texture: Ryubing reports 1.00 front buffers
  painted from their target per frame, 0 copied, picture correct.
- Repeated resolves: a copy with the same source, rect and destination, no draw into the target
  (`ImageDk::drawn_at`) and no clear, band, restore or swap since is skipped (`Resolved::last_copy`).
  Highever: 0.5 per frame (the second 160x160 copy to 141B2000). Reported as "repeated copies skipped".
- The per-draw GPU profile (`nfsmw_dk_profile_gpu_s`) is now off by default: its measured frame was a
  175-200 ms hitch every 20 s. Profiling runs pass `nfsmw_dk_profile_gpu_s=20` (env.txt or nxlink argument).
- Copies per gameplay frame, from a dump: target 400 to 136B3000 five times (two of them are never
  sampled before being overwritten; skipping them needs frame-to-frame prediction), four 640x360, one
  160x160 (plus the repeat), the final one now lazy.
- Where the rest is (hw-run6, 28 profiled frames, average per frame): `static1_s2` (n357, world
  geometry) 6.75 ms in 70 draws, 47 registers, 8 shadow-map taps per pixel (the NFSMW cheap-PCF
  specialization doesn't apply to DAO's shaders); n342 1.34; n355 1.17; `xenonreload` (n444) 0.99
  (writes the scene color to RT0 and a depth-as-color copy to RT1, so it can't simply be dropped);
  n23 0.89; `bloomblend` (n9) 0.76; `distortion` (n154) 0.63. Getting to 16 ms needs one of: fewer
  shadow taps in `static1_s2` (4 instead of 8), a lower scene resolution (guest render-target sizes,
  as NFSMW's `scene_WxH`), or a depth prepass; each needs a console measurement.
- Done since: 4 shadow taps instead of 8. The game's PCF is two 4-tap lines summed; at library
  load (`render_deko.cpp` HalveShadowTaps) the second line reuses the first, so the average holds
  and half the fetches go (20 library shaders, `static1_s2` among them; the dksh cache key gets a
  salt). `DAO_SHADOW_TAPS=8` keeps the full filter. Every transformed shader passes glslang; Ryubing
  in Highever looks the same at a glance. Console cost not yet measured (run with
  `nfsmw_dk_profile_gpu_s=20` and compare n357 with 6.75 ms per frame).
- `xenonreload` into its own target: when RT0 still holds, unchanged, the whole texture last resolved
  from it (`TargetHoldsResolved`: same image, no draw, clear, band or restore since), the reload's RT0
  write is masked off and the pixel shader is variant 8 (`kVariantWithoutOutput0`: the `oC0`
  statements removed, so the color read goes too); RT1 (depth as color) is still written. Highever:
  1.00 per frame, picture right. Was 0.99 ms per frame on the console, about half of it reads.
- Copies never sampled (`CopyIsDead`, targets.cpp): each copy of 256x256 or more is keyed by its
  destination, its place among the frame's copies there and how many the previous frame made; one
  never sampled before the next copy over it for 120 frames running is skipped (the texture is marked
  as holding the target, so the reload stays exact). A sample of a skipped one (ResolvedTexture, the
  per-draw sampler scan, restores) bans that key: that frame shows the previous copy there. Highever:
  2.00 skipped per frame (copies on the 3D engine 12.5 -> 10.4); one ban at the menu-to-game switch.
  Compared with sa2-nx (GPL, read only): its console figures, 0.6-0.78 ms per Mpixel copied and
  0.075 per Mpixel cleared, match ours (4.2 ms of copies); its duplicate-resolve sharing doesn't
  apply (DAO has no back-to-back resolves to two textures besides the front buffer).
- Review: the same-block guard was added to HalveShadowTaps (no current shader needed it). The
  copy-repeat counter leaves depth copies, clears and swaps out (they don't touch color targets).

### 2026-11-01 (late: hardware run 6, merge, audio, button letters)

- Hardware run 6 (`build-switch/logs/hw-run6.log`, ELF `hw-run6.elf`; its `profile.bin` is still on
  the console's SD): 45 frames/s in a steady scene (median 21.8 ms), 34-41 in play, 24 in the
  densest (840 draws). GPU-bound: GPU 21.5 ms of a 21.8 ms frame. Update thread 98-99% busy (run 5:
  64-79%, its short sleeps 2,500/s -> 120/s): spin or real work, the profile's `--threads --waits`
  will tell. GPU per frame: resolve copies 4.2 ms (13.7 a frame, none swapped), `static1_s2`
  7.3 ms, full-screen 1280x720 passes ~0.5-1 ms each (~5 ms; not texture-bound, fill or
  barriers), `screencolorclear` quads 1.07 ms (could be real clears). RenderDk records ~20 us
  per draw (15 ms at 840 draws: the GPU waits ~5 ms there). The per-draw GPU profile pass makes
  its own 175-200 ms hitch every 20 s.
- Merged origin/main (texture packs, neural rendering removed, bloom at the console's
  resolution). `WriteFileAtomically` (files.cpp): the console's file system doesn't rename over
  an existing file, so a changed generated file (the Options movie after the merge) failed to
  write and the Graphics tab was gone; now removes the old file first on Switch.
- Audio (apu/audio.cpp, Switch only): the XAudio worker's queue limit 8 -> 12 and the lag at
  which its callbacks are dropped 20 -> 100 ms. Run 6 had ~16 "worker was N ms late" drops;
  underruns were at boot (93 frames) and around loads only.
- Button letters: the face buttons go by position (sdl_pad_switch.cpp: Switch B is the game's
  A, south; Y west, X north, A east), and the pictures follow: `InstallSwitchButtonArt`
  (menu_movies.cpp) writes `atl_shared_dxt5_dat.xml` from the player's guiexport.erf with the
  four face buttons' OffsetAndScale swapped (Left<->Top, Bottom<->Right) to
  userdata/generated, served at the override path; the engine reads loose atlas XMLs there.
  The overlay reads the disc's XML, so `overlay.h` names the swapped pictures directly.
  Note: "Sign In to Dragon Age Servers" on the title screen is the north (Xbox Y) button.

### 2026-11-01 (phase 5: console glitches, GPU clock, profiling, CPU work)

- Hardware runs 1 and 2 (Switch Lite, Highever at night): 18 frames/s, GPU-bound (~54 ms per
  frame: scene 41.5 ms, copies 5.9 ms). Console-only: round blobs where Ryubing draws soft
  fire streaks and window shafts, a black floor, flicker; "deko3d queue is in error (a GPU
  fault)" at 211 s, and at 69 s with color and depth compression off (compression ruled
  out). Summary: `build-switch/logs/hw-run1-summary.md`; pictures `~/dao-progress/17*`, `18*`.
- Ruled out from the code: color/depth size mismatch, shader scratch (all 0), the shared
  constant block (all reads inside 496 bytes), point sprites (only boot-time 1-vertex points).
- Likely cause: stock uam 1.1.0. The donors' DKSH says "uam 1.1.0 + SwitchWakerHD (patches
  1-7)"; sa2-nx documents console-only uam bugs that look like ours (dual issue: 4x8-pixel
  flicker with wrong lighting; a stall of 1 instead of 2 before a block: specks; an
  uninitialized `sched`). `switch/uam/build-uam.sh` builds uam with those three fixed
  (`switch/uam/uam.patch`, our own code); `DAO_UAM_DIR` points at it; the DKSH cache's
  compiler id changed, so old caches are rejected. Self-test and scene fine under Ryubing.
- GPU clock: `switch/boot/gpu_clock.cpp` asks apm for configuration 0x92220008 (handheld
  GPU 460.8 MHz, memory unchanged), polls the clocks 1.5 s and reverts if they don't hold
  (after rexglue-sdk-nx `switch_apm.cpp`, BSD-3). Docked it does nothing. `DAO_GPU_BOOST=0`.
- Profiler: `DAO_PROFILE=<s>[,<delay>]` (`switch/boot/sampler.cpp`, approach after
  rexglue-sdk-nx `switch_perf.cpp`) samples the named threads' pc, lr and frame chain every
  ~1 ms into `userdata/profile.bin`; `switch/profile_report.py <bin> <elf> [--threads]
  [--callers fn]`. A thread named twice keeps one slot. Cvars can be set from the
  environment (`rex/cvar.h` `FromEnv`); nxlink arguments `DAO_*=` become environment.
- Command processor (76% of its thread under Ryubing): register runs (SET_CONSTANT,
  LOAD_ALU_CONSTANT, type-0 runs) are byteswapped and copied in bulk (`WriteRegisterRun`):
  61%, then 55%.
- Guest memcpy (sub_829CA7F0) and memset (sub_829CA750) run natively
  (`DAORecomp/kernel/crt_hooks.cpp`; TU6 addresses by the CRT's +0xC9EE0 shift; no TU6 image here,
  and the switch tables show the shift changing again before 0x829D7468, so each hook checks its
  routine's first instructions in guest memory once and runs the recompiled code if they differ,
  logging `CRT hook: no routine at ...`; the disc build passes the check). memcpy was 7-17% of the game and render threads, memset 30% of
  an audio thread; after: memmove 3%, memset 9%.
- Fewer FPCR writes: XenonRecomp switched out of the vector unit's flush mode before every
  scalar float instruction, also pure bit moves (lfd, stfd, fmr, fneg, fabs, fnabs, stfiwx).
  `scripts/patch_recompiler.py` (MODELESS) drops the switch for those: 53,300 switch sites ->
  42,255. lfs/stfs keep it (the single/double conversion flushes denormals). sa2-nx measured
  20-26% of its console game thread right after `msr fpcr`; Ryubing can't show the gain.
  Desktop `ppc/` is not regenerated (same script, applies on its next generation).
- lfs/stfs no longer switch flush mode either (`SINGLE_CONVERSIONS` in
  `scripts/patch_recompiler.py`): `PPCSingleToDouble`/`PPCDoubleToSingle` give the scalar FPU's
  result in either mode (a denormal single is built from its mantissa; a result in the single's
  denormal range is rounded at 2^-149 by hand). Checked against the plain conversion with
  flushing off: all denormal singles and 20M random values under x86 FTZ+DAZ, the same under
  qemu-aarch64 with FPCR.FZ. Profile p8 (Ryubing, gameplay): samples right after an `msr fpcr`
  were 11% of Eclipse::Update, 12% of DragonAge::Render, 25% of the audio thread (the mixer
  sub_82A72160 itself: 42 of its 114 samples just after one). lfs caused 919 of the 1,204
  unconditional switches back. Sites: unconditional 2,419 -> 1,311, conditional 39,836 -> 21,469.
- Frames in flight (`DAO_FRAMES_IN_FLIGHT`, default 1, 0 = off; RenderDk `Swap`): at the end of a
  frame the GPU's previous frame is waited for, as rexglue-sdk-nx 678f3ff's
  `deko_fotogramas_en_vuelo`. With three work slots the game could run two or three frames ahead:
  no faster when GPU-bound, only later to the screen (~110 ms more at 18 frames/s). Ryubing:
  27.2 frames/s, unchanged.
- Profile p8 (`build-switch/logs/profile-p8.{bin,elf}`, 30 s of Highever gameplay under Ryubing):
  no thread saturated (Update 42% busy, command processor 29%, Render 26%, audio 20%). Command
  processor: memmove 24% of it, deko3d copying pushed constants into the command buffer
  (PushDifferences already pushes only changed registers). The frame-pointer chain is unreliable
  through guest code (no frame records): use self time and pc-level samples (addr2line on the ELF).
- Reference check (2026-11-01): rexglue-sdk-nx 678f3ff's deferred color/depth clears, ZCULL and
  hardware compression of color and depth targets are all in RenderDk already.
- Command processor: the ALU constants (registers 0x4000-0x47FF) are no longer mirrored into
  the guest's MMIO window (the game addresses it only below 0x2000). No change under Ryubing:
  the remaining memmove (~25% of the thread) is constant pushes into deko3d's command memory,
  which Ryubing probably inflates (GPU-mapped memory); judge it from a console profile.
- Resolves (one frame dumped, `DAO_RENDER_DUMP`): 11 color copies. The scene texture
  0x136B3000 is resolved 5 times (two EDRAM tiles of 512 + 208 rows, then three full
  1280x720 between post passes), the rest is the 640x360 bloom chain. No duplicates to skip;
  the next GPU lever would be a lower internal resolution, which for DAO means patching the
  game's render target sizes (NFSMW's donor switch is game-specific).
- Guest code at -O3 (`-DDAO_GUEST_OPT=-O3`, build `build-switch/o3`): runs correctly, code
  +1.2% (56.3 MB), no difference under Ryubing (every thread within noise). The default
  stays -O2 until a console profile compares them.
- `DAO_SCENE_TILES=1` is the largest CPU/vertex saving found: 700 draws per frame instead of
  1269 (-45%; D3D replays the scene per predicated tile), 27 instead of 25 frames/s under
  Ryubing. RenderDk ignores the 2xMSAA, so the tile is the whole cost. Its white player
  silhouette and dark near floor are fixed (RenderDk `D3dClearOverlaps`, draws.cpp):
  - Cause: with tiling, the tiles' resolves clear the scene (RB_COPY_CONTROL 0x00100340).
    Without it D3D clears by drawing (VS 7DBBAE71) on the same EDRAM bases with another
    pitch and MSAA mode: the 1280x720 1x scene with a 640x720 4x draw, and the 800x800
    shadow map's depth with a 360x720 4x draw (9 of its 10 tiles per row) plus a strip on
    the target itself. RenderDk keeps one image per base, format and pitch, so those clears
    hit images of their own: the scene kept the last frame's depth (the depth test left a
    player-shaped hole, white from earlier contents) and the shadow map's left 720 columns
    held a stale 0.30 (the near cascade all in shadow).
  - Fix: each clear draw's rectangles in EDRAM tiles (80x16 samples), cleared in every other
    target of the same kind they overlap (whole tile rows map to any pitch; narrower ones to
    targets with as many tiles per row). The depth halves of D3D's color clears
    (`D3dClearAlias`: right after the color half on its base, or a negative depth) are not
    depth clears and are skipped.
  - Checked with the frame dump (`DAO_RENDER_DUMP=9150`; it now also logs RB_DEPTH_INFO,
    RB_SURFACE_INFO, window offset, stencil reference, RB_COLORCONTROL and the alpha
    reference per draw, and every overlap clear): the 1-tile scene matches the 2-tile one
    (`build-switch/dumps/e1`, `e2`, `build-switch/shots/e-cmp.png`).
  - Detour worth remembering: the white was not the hair pass (VS A271A877 = `hair0.vsh`;
    `build-switch/shaders/index.txt` maps dump hashes to shader names) nor the player
    (`char1.vsh`): skipping either kept it. `DAO_RENDER_SKIP` takes the dump's hashes, not
    the GPU profile's.
  - Now the default (`DAO_SCENE_TILES=0` for two tiles). Left: the console's frame time, and
    a look at other areas; the overlap clears add about 10 clears a frame.
- Command processor, 2026-11-01 (Ryubing profile in Highever, `build-switch/logs/profile-p6/p7`;
  keep a copy of the ELF with each profile, a rebuild changes the symbols): busy 40% -> 32%.
  `WriteRegisterRun`'s byte swap was scalar (one `rev` a word, the compiler kept it so for
  possible aliasing): NEON, 16 registers a step (23% -> 7% self). `LoadShader` recomputed the
  library key (byte swap, copy, vertex masking, XXH3) for nearly every draw: cached by a hash
  of the guest words (render_deko.cpp `m_loaded`; its memset gone). What is left there is
  mostly the copying of changed constants (`PushDifferences`), inherent.
- Console GPU (hw-run1.log, frame 1932, 44 ms in the scene): the two tile passes are 15.8 and
  10.7 ms with ~500k vertices each, the second for 208 rows, so the single-tile default should
  save about 10 ms of GPU a frame as well as the CPU. The single most expensive draw is
  `vfx0_volumetexture.psh` (6 ms, a volume effect's overdraw; one 3D fetch, mips present):
  content. Shader names from a profile's `nN`: `switch/shader_names.py
  build-switch/shaders/dao_shaders.lib <N>...`.
- Samplers: the fetch constant's LOD bias is applied now (it was ignored; Xenia's
  sampler_info.cc), and `DAO_TEXTURE_LOD_BIAS=<levels>` (default 0) adds a bias: daodroid's
  finding (+1: 50-55 -> 60 fps on a phone, no visible loss on its screen). Opt-in, a quality
  trade to judge on the console's screen.
- Remaining hot guest code is spread out (tree lookups, vector inserts, the audio mixer's VMX
  loop sub_82A72160 at ~50% of its thread); no single cheap hook left.

### 2026-10-31 (phase 5: audio, live input, the game's debug scripts)

- Audio: `switch/boot/audio_output_switch.cpp` plays the game's 5.1 frames through libnx
  audout (48 kHz stereo s16; fronts full, center and backs -3 dB, LFE dropped; layout after
  rexglue-sdk-nx, BSD-3). main.cpp no longer sets `DAO_AUDIO=null`. Heard under Ryubing.
  `DAO_AUDIO_OFF` leaves it out; `DAO_AUDIO_DUMP=<wav>` records what's played.
- `DAO_INPUT_LIVE=<file>` (input.cpp): lines appended while the game runs are pressed
  (`<BUTTONS> [hold]`), or run a game script: `SCRIPT <name> [value]`.
- Scripts run through the cheats code (ui/cheats.cpp, now built on the Switch without its
  overlay; `cheats::RunWithoutMenu`), from the mode update hook (`switch/boot/mode_hook.cpp`),
  in exploration or combat. The game ships 211 designer debug scripts
  (`designerscripts.erf`): `zz_pre_battle` (Ostagar camp, night), `zz_jump_to_map` (world
  map), `zz_killallhostiles`, `zz_addparty`, `zz_bhn_debug` (Highever debug dialogue), ...
- Faster guest code: the Switch build compiles `ppc_switch/` (`switch/recomp-switch.sh`, from
  `config/DAO.toml`) with ctr, xer, the reservation and the condition registers as C++ locals and
  no MSR. Under Ryubing: Ostagar 18.3 -> 21.5 frames/s, Continue to Highever 113 -> 91 s, the
  Ostagar load 39 -> 29 s. Not usable: non_volatile_as_local (217 functions continue another one
  and read its r14-r31; the game read guest address 0 at boot) and non_argument_as_local
  (`__chkstk` at 0x83115E74 takes r12). Host threads that call guest code (GPU, vblank, XAudio)
  now get 16 MB stacks too (`kernel::StartHostThread`).
- Hardware staging (hekate USB mass storage, ~4 MB/s): `sdmc:/switch/dao/{game,shaders,userdata,
  env.txt,dao-boot.nro}`; the userdata has the Highever autosave and the profile.
- Volume texture smear: its untiling matches Xenia's Tiled3D for every texel, and
  vfx0_volumetexture.psh reads only the volume (smpDecalVolume), fog and a color multiplier, no
  depth. Probably the game's own dust volumes; to confirm against a PC capture.
- Saves work: Continue (`every 8 START 3 from 30 until 60; 72 A 3`) loads the Highever
  autosave in ~40 s, so tests no longer replay character creation.

### 2026-10-31 (phase 5: character creation renders clean, Highever playable)

- PM4 EVENT_WRITE_EXT is 0x5A (0x59 is EVENT_WRITE_CFL; the donor had the same typo). D3D
  turns the screen extents it writes into each draw's bin mask; unread, every scene draw
  ran in the first tile only and the bottom 208 rows stayed empty. Extents as in Xenia.
- Depth resolves of the second tile land in the first tile's texture too
  (`RenderDk::TileBase`, shared by Copy and DepthCopy).
- D3D's built-in vertex shaders: their COLOR outputs are aliased to TEXCOORD
  (`AliasColors` in dao_builtins.cpp), since the hardware links by register.
- D3D clears by draw (VS 7DBBAE71...): a color draw covers the lower rows, and a depth-only
  draw on the same EDRAM base (4x MSAA, half the pitch) fills the rest with a depth value
  whose bits are the clear color. Separate depth and color images lost that part: the
  distortion map stayed black over rows 88-351 and `distortion.psh` shifted the scene by
  10 % (the "ghost head" at the top). `RenderDk::D3dClearAlias` (draws.cpp) clears the color
  rows the depth part covers, mapped through EDRAM tile indices.
- Single-tile scene (default since 2026-11-01, `DAO_SCENE_TILES=0` for D3D's two tiles): one
  1280x720 tile instead of two. Its missing character and dark near floor were D3D's clears by
  draw on other pitches, now applied to the overlapping targets (`RenderDk::D3dClearOverlaps`).
- Game flow under Ryubing: character creation needs Y (Quick Play) on Appearance and Voice; then
  the difficulty dialog, the Highever load, the courtyard with HUD, and dialogue with choices.
  Script: `every 8 START 3 from 30 until 60; every 8 A 3 from 64 until 330; 360 Y 3; 390 Y 3;
  every 8 A 3 from 410 until 1100` (Highever by ~440 s; 1110 s without a crash, 0 rejected draws).
- Blue fire: vfx0_addv fetches position and then COLOR0 into r1, and the patched-fetch lookup
  (by destination register) gave the color the position's swizzle, without D3DCOLOR's red/blue
  swap. The element's own instruction is used now when its patched fetch writes the same
  components; the search remains for the rest (EA958ACB's patched fetches write other components
  than its container's at the same index). The donor (rexglue-sdk-nx) has the same lookup.
- `DAO_RENDER_SKIP=<hash>,...` (render_deko.cpp): leaves out draws with these VS/PS hashes, to
  find which draws make an artefact.
- Open: a misty smear (vfx0_volumetexture, PS 46E3EF53, a 3D texture) over heads in dialogue,
  maybe stronger than it should be; loading time (CPU bound, profile next).

### 2026-10-31 (phase 5: the 3D scene renders)

- Tiled resolves: DAO draws the 1280x720 scene in two EDRAM tiles (1280x512, then 1280x208
  with window offset -512); D3D moves the second tile's resolve base by rows * pitch. Copy
  (targets.cpp) now finds the resolved texture that base falls inside (same format and
  width, whole rows, multiple of 32) and copies into it at that row.
- Unnormalized texture fetches (`tx_coord_denorm`, xenonreload.psh) are scaled by the
  slot's 1/size in the translator.
- Rectangle lists, points and lines are never culled (Xenia's `IsPrimitivePolygonal`).
  The xenonreload pass, which redraws the scene color and depth into EDRAM after the
  resolve, is a full-screen rect list that was culled: the 3D view was black.
- Result: `build-switch/shots/cull-1.png`, the character in the dungeon set at character
  creation; dump `build-switch/shots/dump-cull.png`.
- Loading (for faster iteration): counters every 10 s in the guest log (file reads, waits,
  busy threads). Reads take 40-60 ms per 10 s (~150 reads of ~128 KB): the SD card isn't
  the limit. The main thread is 93-100 % busy through the loading screen: loading is CPU
  bound in the recompiled code (kisak-switch saw the same; inflate there). Next: profile
  the loader's hot functions.
- Open: a faded copy of the scene shows, offset upward (fixed in the next entry).

### 2026-10-31 (phase 5: D3D's own shaders in the library)

- New `switch/shaders/dao_builtins.cpp`: wraps D3D's built-in shaders (microcode dumped
  from the ring as `{vs,ps}_<key>.bin`, no container) in a synthetic 2008 container
  (an element per vfetch, 16 TEXCOORD interpolators, float4 array `C`, a Sampler2D per
  tfetch constant) and translates them like dao_hlsl. Run after dao_hlsl, before
  dao_spirv.sh: `dao_builtins build-switch/builtins build-switch/shaders shader_common.h`.
  The dumps live in `build-switch/builtins/` (not in git).
- The pixel constant block is now 256 registers, not 224 (D3D's blit reads c255):
  shader_common.h, draws.cpp `kUboBytesPs`, render.h `shadow_ps_`, the translator.
- Library: 449 shaders. Ryubing (`build-switch/logs/ryu-builtins.log`): 0 draws without a
  vertex shader (was ~39k), 0 rejected. Character creation shows the smoky background
  now (`build-switch/shots/builtins-1.png`); the 3D character is still not visible, and a
  faded copy of the UI shows offset to the lower right. Next: the frame dump, the blit's
  position (half-pixel/NDC on the D3D quad) and the character pass.

### 2026-10-31 (phase 5: donor code in English)

- `switch/renderdk/` and the Spanish parts of `switch/shaders/XenosRecomp/` (DS2's changes)
  are translated to English: identifiers, files (`destinos.cpp` -> `targets.cpp`,
  `dibujos.cpp` -> `draws.cpp`, `texturas.cpp`, `geometria.cpp`, `nucleo.cpp`, `compilador.cpp`,
  `decodificador.h`, `peticion.h`, `presentador.h`), log/cvar strings, comments, and the
  embedded GLSL/HLSL (names the translator emits: `{}_Tex`, `{}_Smp`, `{}_Pair`, `g_UboShared`,
  `g_UboReads`, `tfetch2DVertex`, ...). Upstream -> local names: `switch/renderdk/UPSTREAM_NAMES.tsv`.
  Tools in `build-switch/translate/` (tokenizer, word map, collision and keyword checks).
  Checked: `-Wshadow` warnings identical to the original (3), every embedded GLSL compiles with
  glslang, all 499 shaders translate and compile, Ryubing run to character creation with no
  errors (`build-switch/logs/ryu-english2.log`, shot `build-switch/shots/english-1.png`).
- `primitive.vsh` translates now (undeclared interpolator exports go to `oUnused`): 499/499.
- 3D scene: the frame dump (`DAO_RENDER_DUMP=<frame>`, now `userdata/dump_00`) shows resolve 02
  (0x136B3000, 1280x720) holds the correctly rendered character scene; the later resolves are
  black except the UI, so the scene is lost in the composite. Most likely the skipped D3D
  textured blit (rect list, VS 7dbbae71/aebd6232 + PS 7b61d76c).

### 2026-10-31 (phase 5: RenderDk draws the game under Ryubing)

- `switch/renderdk/`: RenderDk from rexglue-sdk-nx `f961303` (BSD-3), with DS2's SDK
  patches 0002, 0008, 0010, 0011, 0014, 0016-0019 applied (BSD-3, per DS2's README), and
  from `678f3ff`: the compiler with a geometry stage, rect lists (`GlslRects`), and
  k_4_4_4_4 textures. DAO's own changes: `GlslFromLibrary` (library GLSL, no SPIRV-Cross on
  the console); a physical-only `rex::memory::Memory` shim (0xA0000000 view); minimal
  `presenter.h` (ui and ui/deko3d); `dao/glue.cpp` (provider, a 1280x720 swapchain presenter,
  log, cache folder `userdata/cache/dao_dksh.bin`); `dao/uam_api.cpp` over the kisak uam
  build (`DAO_UAM_DIR`, `build-switch/libuam.a`, thin archive); `std::thread` for the SD
  writer; constant pushes in pieces of at most 256 bytes (Ryubing aborts on larger inline
  updates: "Destination is too short" in `ConstantBufferUpdater.Update`).
- `switch/boot/render_deko.cpp` (`DAO_RENDER=deko`): loads `<root>/shaders/dao_shaders.lib`,
  identifies loaded shaders by key, tracks generations, calls `Copy`/`Draw`/`Present`.
  The command processor now mirrors VGT_DRAW_INITIATOR/DMA_BASE/DMA_SIZE into the
  registers and calls `RenderSink::Wait()` after WAIT_REG_MEM.
- Under Ryubing (`build-switch/logs/ryubing-deko4.log`, shots `build-switch/shots/deko*`):
  title screen, DLC notice, character-creation loading screen and the character
  creation menus (with portrait) render correctly. Every draw with library shaders is
  recorded, 0 rejected; ~32 fps in character creation (116 of ~190 draws/frame).
- Open: the 3D scene in character creation is black with a white smear (no rejections:
  look at render targets, resolves, depth). 65 draws/frame use D3D's built-in shaders
  (48 point lists from VS 2029f18a with no visible output; textured blits VS
  7dbbae71/aebd6232 + PS 7b61d76c; resolve VS 6008f6eb) and are skipped.
  Not yet on hardware.
- Run it: `DAO_RENDER=deko` in `env.txt`, library on the SD at `switch/dao/shaders/`
  (from `dao_hlsl` -> `dao_spirv.sh` -> `dao_pack`).

### 2026-10-31 (phase 5: shaders to DKSH, ring draws)

- All 498 translated shaders reach DKSH on the PC without DXC: `switch/shaders/dao_spirv.sh`
  compiles XenosRecomp's HLSL with glslang (shims: `texture` renamed, `select` as a ternary,
  scalar `any()` overloads), validates with spirv-val, converts with SPIRV-Cross (RenderDoc's
  copy, `--combined-samplers-inherit-bindings` as RenderDk does) and compiles with uam.
  Translator fixes in `switch/shaders/XenosRecomp`: conditional jumps on bool registers the
  CTAB doesn't name (`b129`), `cube` on a constant or abs operand. `primitive.vsh` still fails.
- Ring reader: `gpu::RenderSink` (command_processor.h) gets DRAW_INDX/DRAW_INDX_2, IM_LOAD/
  IM_LOAD_IMMEDIATE, EVENT_WRITE, register-write ranges and swaps; `RegisterMirror()`.
  Desktop unaffected (no sink).
- Shader identity: `switch/shaders/dao_microcode.h` keys microcode with D3D's patches blanked
  (vertex fetches, interpolator exports, the no-op D3D puts over exports the PS doesn't read);
  `dao_hlsl` writes `index.txt` (499 lines, 444 keys).
- `DAO_RENDER=probe` (`switch/boot/render_probe.cpp`), 7 min under Ryubing (log
  `build-switch/logs/ryubing-probe2.log`): reached a 3D scene after character creation
  (~207 draws/frame, 149 shader loads/frame, 43 events/frame), no crash in 9,600 frames.
  45 of the game's shaders seen, all in the library. 5 not: D3D's built-ins, raw microcode in
  the image at 0x820B0848..0x820B2FA8 (used by e.g. `sub_82CC4888`) plus a 27-dword PS on the
  heap. They draw a constant 48 point lists per frame from the logos on, and ~32 more in game
  (likely D3D's clear rectangles, primitive 8). Unmatched dumps go to `userdata/unmatched/`.
- Next: library pack (SPIR-V + GLSL + ShaderEntry metadata per container), RenderDk with a
  GLSL input path (as `GlslDeTraductor` in rexglue-sdk-nx 678f3ff, BSD: SPIRV-Cross runs
  offline only, so the console needs uam alone; uam source is local at
  `~/Experiments/kisak-switch-ops/deps/uam`), then a decision on the D3D built-ins.

### 2026-10-31 (phase 5 start: deko3d)

- deko3d presents under Ryubing: `switch/boot/deko_present.cpp` (device, 1280x720 swapchain
  with 2 images, one present per game swap from the null command processor's new swap hook,
  `gpu::SetSwapHook`). Nothing renders the game's draws yet: each frame is a clear whose
  colour cycles with the frame count; captures of Ryubing's Xvfb display (`ffmpeg -f x11grab
  -i :99`, auth file from `pgrep -af Xvfb`) show it changing. `DAO_PRESENT=0` turns it off.
- DAO's shaders: all 499 are in `packages/core/data/shaders.erf` (ERF V2.1, zlib entries,
  44-byte table rows), every one a 2008-format Xenos container (367 pixel `0x102A1100`, 132
  vertex `0x102A1101`), the format XenosRecomp reads. No other archive lists `.fxo` files.
- `switch/shaders/`: XenosRecomp as DS2 trimmed it for deko3d (MIT, hedge-dev; from ds2-nx
  `61e819e` `shaders/XenosRecomp`, the only MIT part of ds2-nx: its `ds_*.cpp`, library
  format and `ds_dksh` are GPL-3.0 and stay reading material) and DAO's own front end
  `dao_hlsl.cpp` (ERF -> containers -> HLSL). 498 of 499 translate; `primitive.vsh` fails
  ("vertex export without a declared interpolator"). Build: clang++ -std=c++2b with system
  fmt (linked, not header-only) and xxhash, `-lz -lfmt`; output in `build-switch/shaders/`.
- Blocked: HLSL -> SPIR-V needs DXC (glslang rejects XenosRecomp's HLSL: `texture` is a
  keyword there); downloading the DXC release was not permitted without the user. The DKSH
  step also needs SPIRV-Cross (not installed; uam is, from devkitPro).
- The 19-minute Ryubing run (title -> New Game -> character creation, scripted A) had no crash
  and 60 VdSwaps/s throughout; no log line after the naming keyboard shows whether it got
  into gameplay.

### 2026-10-31

- The "stall" after the title: the null command processor ignored PM4 predication. The D3D
  worker crash (null callback at `82CDC5D4`) has not recurred since (5 runs, up to 590 s);
  likely the same cause (stale buffers replayed). D3D's predicated tiling
  submits a frame's buffers once per tile between `SET_BIN_SELECT`s (0x62); every tile
  re-ran the frame's swap, so the swap count that `EVENT_WRITE_SHD` writes into D3D's
  fences ran ahead of D3D's own frame count and the render thread's "frames in flight"
  (`sub_82CD48A0`, issued - completed as unsigned) wrapped: it waited out the 5 s hang check
  each frame (one VdSwap a minute). Fixed as Xenia does (`gpu/command_processor.cpp`: bin mask/select, predicated
  packets skipped when no bin is selected, predicated swaps always).
- Guest threads on Horizon: priority 0x3B (the only time-sliced band; at libnx's 0x2C a
  spinner starves the thread it waits for) and a preferred core from the guest affinity
  over cores 0-2 (every pthread otherwise starts on the default core). Scheme from
  rexglue-sdk-nx (`SwitchScheduleGuestThread`, `switch/boot/platform_switch.cpp`).
- Thread exit on Switch longjmps back to `GuestThread::Run` (a C++ throw ends the process
  under Ryubing). Barriers: `lwsync` -> acq_rel fence, `sync`/`eieio` -> seq_cst
  (`scripts/patch_recompiler.py`, `ppc/` regenerated; additions only, 99 + 29 fences).
  `patch_file` now treats a file with its marker as patched, so `.orig` is never replaced
  by a patched copy.
- Input: `boot/shim/SDL3/SDL.h`'s gamepad over libnx's pad (`boot/sdl_pad_switch.cpp`:
  player 1 or handheld, face buttons by letter, ZL/ZR triggers, handheld rumble); the shim's
  event union had `which` over `type`. `<root>/env.txt` and `DAO_*=...` arguments set the
  environment. Thread dumps show the guest back chain from the last import, and the memory:
  under Ryubing malloc peaks at 899 MB of a 3214 MB heap (title to character creation), so
  the hardware's ~3189 MB application budget leaves room.

### 2026-10-30

- Headless boot NRO (`dao-boot`, `switch/boot/`): the runtime on dao-android's POSIX
  branches plus daodroid's headless main and stubs, under Ryubing. Fixes on the way:
  `pthread_detach` is ENOSYS in libnx (newlib's `__syscall_thread_detach` hook supplied:
  a reaper joins detached threads once they exit); the runtime is linked whole-archive
  (else `import_stubs.cpp`'s weak stubs win over the real imports, as daodroid found);
  newlib gaps (`pread`/`pwrite`/`posix_memalign`/`_getentropy_r` from rexglue-sdk-nx,
  `sysconf`/`iconv`); FFmpeg's NEON files (GAS on, as daodroid); Xenia's mutex on
  `std::recursive_mutex` (no futex); the MMIO windows 0x7FC00000-0x7FFFFFFF committed
  (plain memory on Windows); the null host's interrupt callback made real (without it the
  render thread stalls after frame 1).
- Phase 3a passes on hardware (Switch Lite, hbloader via netloader, application mode:
  limit max 3189 MB). Under hbloader `envGetOwnProcessHandle()` = 0x581FA and
  `svcMapProcessCodeMemory` accepts it; the pseudo handle and 0x8000 give 0xE401 there too.
  Numbers: Init 14 ms (image + function table, 51.7 MB, 2 mappings); Shutdown 22-47 ms;
  8-thread fault storm 95 view mappings by the handler, registers/NEON intact; all 512 MB
  physical backed + touched via A: 208 mappings, 863 MB mapped, 576 MB backing, slow-path
  commit 110 ms total. Resource-limit memory stayed at 3185 MB throughout: libnx sizes
  the heap to almost all memory up front, so aliases and view mappings aren't charged;
  the ceiling is the heap, not mapped bytes (unlike xbox360-nx's concern).
- First hardware run: 70/80. All three failing checks were test bugs: the storm wrote
  each address through all three views (only the last can survive); `TestViews` and
  `TestCrossThread` leaked fixed physical allocations, so `AllocFixed(0, 0x1FFF0000)`
  collided; the 512 MB mapped-delta check ignored chunks the storm had already backed
  (now: mapped delta == backing delta). Also `physicalBackingBytes` wasn't reset on Shutdown.
- Reviewed the 3a diff (resume step 3). Shared `memory.cpp`/`memory.h` changes are fine
  (all `#ifdef __SWITCH__`). Fixed: `sw::FaultIn` had no bounds check (an E-view fault at
  `0xFFFFF000+` indexed chunk 128 past the arrays); `memory_switch.cpp` header still
  described the abandoned eager, handler-less design; `memory_switch_exc.cpp` had an
  unterminated comment (SDK crash-log paragraph) swallowing a declaration. memtest now
  prints to screen before `nxlinkStdio()`, which blocks while the connect times out.
- Build gotcha: `--target dao-memtest` links only the ELF; the NRO is `dao-memtest_nro`.
  The NRO on disk was from 18:01, so the 18:24 hardware run may have used an old build.
  Rebuilt 22:14 with `DAO_NXLINK_HOST=10.0.0.83`. Switch didn't answer ping at 22:13.

- Phase 3a (Sonnet subagent, uncommitted): `DAORecomp/kernel/memory_switch.{h,cpp}`
  (DAO layout over one 4 GB virtmem reservation; physical backing committed in 4 MB
  chunks; A/C/E views mapped lazily per chunk on first touch, E offset 0x1000;
  read-only requests kept RW), `memory_switch_nx.{h,cpp}` and `memory_switch_exc.cpp`
  (BSD-3 copies from rexglue-sdk-nx with notices; exception handler with an 8-slot
  stack pool claimed by ldaxr/stlxr, since libnx has one exception stack). Shared
  files: `memory.h` adds `GuestMemory::Shutdown()`; `memory.cpp` `Init`,
  `PageHeap::Commit`, `KernelAlloc` route to `sw::` under `#ifdef __SWITCH__`, Windows
  path unchanged. Test: `switch/memtest/` -> `build-switch/game/dao-memtest.nro`
  (64 MB: links the whole guest library for the function table). Prints to screen,
  nxlink stdio (PC IP compiled in via `-DDAO_NXLINK_HOST=10.0.0.83`, overriding the
  netloader's, as kisak-switch-v2's `KISAK_SWITCH_LOG_HOST`) and
  `sdmc:/switch/dao-memtest.log`; waits for + when nxlink is absent. Notes:
  `build-switch/logs/phase3a-findings.md`.
- Ryubing: `envGetOwnProcessHandle()` = 0 and `MapProcessCodeMemory` returns 0xE401
  for handles 0x8000, 0xFFFF8001 and 0. The code-alias path cannot run there as
  launched (direct NRO, no hbloader handle). Options: hardware only, or launch through
  hbloader inside Ryubing (untried). A CPU-only fallback cannot give coherent views.
- Switch Lite (10.0.0.119): uploads succeed. First build had no nxlink stdio or screen
  refresh (looked like a crash, returned to hbmenu). Later build: no callback within
  5 min. Host ufw is active; `switch/open-nxlink-port.sh` written, not yet run.
- Desktop link still fails on `Advapi32.lib` (case-sensitive sysroot has other
  spellings); only needed for Phase 5 reference captures.

- Phase 2: `switch/CMakeLists.txt` (separate project, devkitPro toolchain) builds
  `ppc/` + `build_info.cpp` into `libDAOGuest.a` with GCC 16.1 `-O2
  -fno-strict-aliasing -ffp-contract=off`: 0 errors/warnings after `switch/gcc_compat.h`
  (GCC lacks `__builtin_assume`, `__builtin_rotateleft32/64`, `__builtin_debugtrap`).
  `ppc_context.h` already had aarch64 paths (NEON via simde, FPCR, timebase). No
  shared or desktop file changed. Weak-alias hooks work under GCC (guest functions are
  C++-mangled; only `__imp__` is `extern "C"`). 253 unresolved symbols (251 kernel
  imports, `PPCQueryTimebase`, `DaoGpuRegisterWrite`) stubbed by
  `switch/tools/gen_stubs.py`. Probe under Ryubing: 51,943 mapping entries, none null,
  sorted, all in code range; a test override replaces `sub_829D4038` through the table.
  Cold build 5m22s on 16 jobs (78 CPU-min); `libDAOGuest.a` 510 MB, NRO 64 MB (debug
  info in the ELF). Not done: `-O3`, clang comparison, `ppc_tu6`, hardware run.
- Decision: route A (user agreed). Plan updated; `rexglue-sdk-nx` worktree at `f961303`
  in `references/rexglue-sdk-nx-f961303`.
- Spike A done (details `build-switch/spike-a/FINDINGS.md`, gitignored). `RenderDk`'s
  closure: 63 rexglue-sdk-nx files, ~26.7k lines; no kernel, translator or untiler.
  Its 7 sources compile for aarch64 (devkitA64, `-std=c++23`) with ~40 lines of shims
  (spdlog stub, trimmed `xmemory.h`). Missing: uam + SPIRV-Cross (shader compile
  path, not fetched), Presenter base (copy `presenter.cpp` or a fake). Adapter
  estimate: ~1.5-2k DAO-owned lines (ring-reader draw/shader/resolve/query packets
  600-900, shader library loader ~400, shims ~300, glue ~200) plus ~14-16k copied
  BSD lines. DAO's register mirror and guest-memory translation fit as they are.
  DS2 builds against SDK commit `f961303` (its `sdk` submodule), not `678f3ff`: its
  patches 0002 etc. fail partly on `678f3ff`. Pin `f961303` for renderer work.
  Shared unknowns (both routes): DAO's shaders through the offline pipeline,
  behaviour on DAO's draws (EDRAM, MSAA, memexport), performance.
- Spike B done (details `build-switch/spike-b/FINDINGS.md`, gitignored). ReXGlue v0.10.0
  translates `default.xex` with DAO's hints (34 functions, setjmp/longjmp, data-in-code,
  607 switch tables, converted by `convert_hints.py`) plus 7 boundaries: 47 s, 51,097
  functions vs XenonRecomp's 51,455 (51,079 shared). Differences are naming/splitting,
  except 330 unreachable-looking stubs (vtable thunks, `blr`, short leaves; 7,100 bytes)
  ReXGlue doesn't emit: an indirect call into one would be fatal; fix by bulk hints from
  XenonRecomp's list (not tried). All 13 base-build hook targets are emitted; the "18
  missing" were TU6 names. 0x822E0978 is real (127 KB script-table filler).
  Porting cost: 249 kernel imports/stubs onto ReXGlue's kernel (largest item), 16
  function hooks (weak-alias equivalent exists), MMIO hook -> ReXGlue `MMIOHandler`,
  indirect-call table -> `FunctionDispatcher`, ~150 macro uses renamed `PPC_*`->`REX_*`.
  ReXGlue has no `.xexp` support: TU6 needs a host-side patched XEX (unverified route).
  Not determined: vector/FP context layout differences; whether ReXGlue's runtime
  builds for Switch without its kernel.
- Diagnostic NRO (`switch/diag/`) under Ryubing: title takeover, 3285 MB total memory,
  alias 0x80000000-0x200000000, heap 0x200000000-0x380000000, ASLR 0x8000000-0x1000000000
  (64 GB), 4 GB guest reservation ok. HOS shows 3.0.0 (no loader sets it under the
  emulator). Exit by + not exercised (no input). `~/.config/Ryujinx` has no keys;
  `switch/run-ryubing.sh` uses the `ryubing-multipass` profile.
- Installer: `ppc/` generated (206 files, 253 MB). The desktop build then failed at the
  final link: `lld-link: error: could not open 'Advapi32.lib'` (the sysroot has
  `advapi32.lib`, `ADVAPI32.lib`, `AdvAPI32.Lib`; no source, object or prebuilt library
  in `tools/`, `build/` or `thirdparty/` names `Advapi32`). Not investigated further;
  doesn't block the Switch work. Log `build-switch/logs/install.log`.
- Started `install.py --iso da1.iso --dest ~/Games/DAORecomp-switchdev
  --accept-msvc-license` (user accepted the MSVC build tools license) to generate `ppc/`.
- License decided: stay MIT. GPL-3.0 donor code is reading material only; the ring
  reader extends DAO's `gpu/command_processor.cpp` using Xenia's BSD packet handling.
- Hashed the user's dump `da1.iso`; its `default.xex` matches the supported base build.
- Created branch `switch`. Added `AGENTS.md` and `CLAUDE.md` (imports it).
- Pinned toolchain and donor revisions (above); moved donor checkouts out of `/tmp`.
- License finding: this repo is MIT. `RenderDk` and the Switch platform layer are in
  rexglue-sdk-nx (BSD-3-Clause), DS2's SDK patches are BSD-3-Clause and its shader
  translator changes MIT, so both routes can stay MIT if GPL-3.0 application code
  (`ds2-nx/deadspace2/src/`, `xbox360-nx`) is used as reference only, not copied.
