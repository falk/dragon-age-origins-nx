# Dragon Age: Origins — Switch / deko3d port plan

Written 2026-10-30. This is an implementation plan, not a claim that the port builds
or runs. No Switch build or hardware validation has been performed yet.

## Objective and initial scope

Build the Xbox 360 recompilation as a native AArch64 Horizon NRO using libnx and
deko3d. The first playable milestone is the supported base disc, a working title
screen, character creation, gameplay, controller input, music/voices, and save/load.
Aim for 30 fps at 540p initially; measure before promising a resolution or clock profile.

Keep the existing desktop build working. Initially exclude the desktop launcher,
neural rendering, HDR, temporal upscalers, frame generation and desktop integrations.
Title updates, DLC, mods and advanced graphics features follow base-game validation.
Keep extraction and recompilation on the host; use the player's own supported disc.

## Renderer: native deko3d

deko3d is the renderer, not one option among several. The game's PM4 command ring is
read on a host thread, the Xenos draw, resolve and clear state goes to a native deko3d
renderer, and Xenos shaders are translated to DKSH ahead of time on the host:

```text
PM4 ring reader -> Xenos draw / resolve / clear state -> RenderDk -> deko3d
Xenos microcode -> HLSL -> DXC SPIR-V -> SPIRV-Cross GLSL -> patched UAM -> DKSH library
```

This is the path DS2 NX uses, and its notes say the NFSMW, GTA IV and Mushihimesama
Futari Switch ports use it too. DS2 reports a full playthrough at 540p and a stable
30 fps at stock clocks; its older table shows heavy fights at 12-16 fps, limited by
the game's main thread. DS2's patch list shares renderer and runtime fixes with
Gears 2, Dead Space 3 and Dante's Inferno ports. These are donor reports, not
results reproduced here.

Not pursued:

- Xenos GPU emulation on the console. DS2 estimates it at a few frames per second.
- Hooking the game's Direct3D entry points with a hand-written per-game renderer
  (the plume-based ports). DAO has no such layer; its desktop build renders through
  Xenia, so this would mean writing a new renderer from scratch.
- OpenGL through switch-mesa. Horizon homebrew has no Vulkan driver, so DAODroid's
  Vulkan renderer does not carry over either.

Use one owner for ring consumption, register state, interrupts and presentation.
Preserve the CPU-side GPU effects even when a draw cannot be rendered. Log missing
features explicitly; silently skipping draws cannot count as a completed milestone.

## Decision: route A, DAO's runtime + adapted `RenderDk` (2026-10-30)

Both routes were spiked in Phase 1 (results in `docs/switch-status.md`).

- **A (chosen):** `RenderDk` compiles for aarch64 with ~40 lines of shims. DAO adds
  ~1.5-2k lines (ring-reader draw/shader/resolve/query packets, shader library loader,
  shims, glue) and copies ~14-16k BSD lines. DAO's register mirror and guest-memory
  translation fit unchanged. DAO keeps its kernel, hooks, TU6 support and one codegen
  shared with desktop.
- **B (rejected):** ReXGlue translates `default.xex` well with DAO's hints, but B means
  re-hosting 249 kernel imports/stubs, hooks, MMIO and indirect calls on ReXGlue's
  runtime; ReXGlue has no `.xexp` support (TU6), and it skips 330 small stubs an
  indirect call could reach.

Other rexglue-sdk-nx parts (Switch memory, XMA audio, input, presenter) stay available
to copy under BSD. Renderer work uses SDK commit `f961303`, the one DS2's patches apply to
(checkout `/home/falk/Projects/references/rexglue-sdk-nx-f961303`).

## Test targets: Ryubing and hardware

Ryubing (the Ryujinx fork) is set up locally. The Chaos Theory port runs its NROs
there through `kisak-switch-v2`'s `scripts/platform/switch/run-ryubing-until.sh`
(Xvfb, NVIDIA Vulkan, a shared emulator lock); `chaostheory-nx/switch/ryubing.sh`
is the wrapper to copy. The emulated SD card is `~/.config/Ryujinx/sdcard/`; options
go in an `env.txt`, scripted pad input in `pad.txt`, periodic screenshots to a log
folder. Ryujinx has no homebrew loader, so a relaunch has to be restarted by the script.

Use the emulator for fast, automated iteration: boot progress, headless runs, scripted
routes, shader coverage and capture comparisons. It does not replace hardware:

- Gates that name hardware (Phases 1 and 3) and every performance number need the
  console. Emulator timing says nothing about Switch CPU or GPU cost.
- Ryujinx differs from the console in ways the Chaos Theory port hit: it ignores the
  vertex attribute BGRA bit and UAM's Maxwell scheduling data, gives NaN for
  derivatives inside per-pixel branches, keeps write-combined view pages apart, and
  crashes on libavformat's socket layer. Memory mapping and permissions may also be
  more permissive than Horizon's. Keep A/B switches for such cases and confirm
  rendering fixes on hardware.

## Lessons from the donor ports

From `xbox360-nx/docs/platform-notes.md` and `ds2-nx/deadspace2/PORTING.md` (GPL docs,
read only). Each is a fact they measured on the console; apply them where the phase
says.

- **Mapping limits (Phase 3).** Horizon limits how much memory a process may map
  (`LimitableResource_Memory`), and every view of a chunk counts: eager mapping of
  every chunk into every view turned 472 MB into 1,782 MB and failed. Commit physical
  memory in 4 MB chunks on demand and map a view on first touch. Committing 4 KB at a
  time exhausts mapping slots instead (DS2's `2001-0103` crash).
- **Read-only pages (Phase 3).** An unmapped "read-only" page faults on every read
  (Halo 3: ~113,000 faults/s). Keep read-only requests read-write; only no-access
  stays unmapped. Track GPU coherence by hashing, not write faults.
- **One exception stack (Phase 3).** libnx has one exception stack and dump per
  process; concurrent faults crash or, worse, resume a thread with another thread's
  registers. Use a pool of slots claimed atomically; avoid global locks in the fault
  path. A "process stayed alive" test does not prove this works.
- **Free memory (all phases).** `InfoType_UsedMemorySize` counts the whole heap under
  hbloader; read the resource limit instead. Full-memory title takeover is required.
- **Thread priorities (Phases 3-4).** Only priority 0x3B is time-sliced; every other
  priority is cooperative, and a busy thread starves equal or lower priorities on its
  core even with other cores idle. Guest threads at 0x3B; host threads (audio, ring,
  presentation) slightly higher. Lower a hog, don't raise the starved thread. A
  preferred core doesn't pin; three cores are available, not six hardware threads.
- **Thread hygiene (Phases 3-4).** `std::thread::detach()` can throw on Horizon (libnx
  4.12); use persistent workers or catch it. Decide to sleep or wake only under the
  lock; give every new wait a timeout that logs, so a lost wake-up is a log line,
  not a hang.
- **Busy waits (Phases 4, 7).** Recompiled D3D code spins (waiting for the GPU to read
  the ring, polling flags with `Sleep(0)`). Hook the polling functions to sleep until
  woken, then call the original. A Horizon sleep often lasts far longer than asked;
  ring waits yield first, then sleep.
- **Locks the guest takes often (Phase 7).** DS2's biggest CPU cost was a process-wide
  `mtmsrd` mutex from ReXGlue's codegen and kernel object-table locks. DAO's XenonRecomp
  output keeps `msr` per context (no global lock; checked in `ppc/ppc_context.h`), but
  profile kernel object lookups early with stack sampling.
- **Shaders (Phase 5).** Dump shaders when the game creates them (XDK
  `CreateVertexShader`/`CreatePixelShader`), translate ahead of time and ship every
  variant as DKSH: runtime UAM compiles take seconds each. Keep debug names stable, as
  the DKSH cache key hashes the whole SPIR-V.
- **Clears and resolves (Phase 5).** Handle D3D clears explicitly (which draws are
  clears, MSAA and stencil-reference cases); treat resolves as writes into guest
  memory, possibly several sizes per address.
- **Clocks (Phases 6-7).** Handheld GPU starts at 307.2 MHz; the official 460.8 MHz
  performance mode is not an overclock. `apmSetPerformanceConfiguration` returns
  before clocks change; don't guess configuration IDs. The guest clock should skip
  console sleep (DS2's audio crashed after waking).
- **Hooks reading guest memory** apply the same 0xE0000000 +0x1000 offset as the
  recompiled code.

## Phases and acceptance gates

### 0. Pin inputs and secure references

- Record this repo's commit, supported disc hashes, selected base-disc build,
  compiler/devkitA64/libnx/deko3d/UAM versions and all imported source revisions.
- Keep the inspection checkouts in `/home/falk/Projects/references/` at the pinned
  revisions below.
- License (decided 2026-10-30): the port stays MIT. Code may be copied from MIT and
  BSD sources (DAO Android fork, DAODroid, rexglue-sdk-nx including `RenderDk`, DS2's
  `sdk-patches/` and shader translator changes, Xenia) with their notices kept.
  GPL-3.0 code (`ds2-nx/deadspace2/src/`, all of `xbox360-nx`) is reading material
  only: never copied or closely paraphrased. The command-ring reader extends DAO's own
  `gpu/command_processor.cpp`, with Xenia's BSD packet handling as the reference.
- Keep the rest of the inventory incremental: list Win32 calls, x86 intrinsics,
  FFmpeg assembly and D3D12 references as the Switch target meets them.

**Gate:** pinned manifest, durable reference checkouts and a license decision. A missing
private game dump must not be mistaken for a code bug.

### 1. Diagnostic NRO and the runtime decision

- Build a small diagnostic NRO first: file log, runtime version, available memory,
  controller exit and clean shutdown. Run it under Ryubing, then on hardware, to
  validate the toolchain and both run paths.
- Spike A (time-boxed): compile `RenderDk` and its memory, shader and hook
  dependencies against a thin DAO adapter. Count the files and ReXGlue types pulled in
  and the DAO interfaces it needs around `gpu/xenia_host.cpp`,
  `gpu/command_processor.cpp`, `gpu/video.cpp`, `gpu/xenia_memory.cpp` and
  `DAORecompLib/mmio_hook.h`.
- Spike B (same time box): run ReXGlue codegen on the base-disc XEX. Compare function
  boundaries and jump tables with DAO's `config/DAO.toml` results, and list each DAO
  hook, patch and fix that would need porting to ReXGlue's ABI. Decide what the
  desktop build would use under B.
- Compare against the same criteria: code copied or rewritten, DAO behavior at risk,
  access to the port family's shared patches, license fit and desktop impact.
- Compare Android's `daodroid` changes against this checkout either way. Its headless
  frontend and portability fixes apply to A directly and inform B.

**Gate:** the diagnostic NRO runs on hardware and the runtime decision is recorded here
with its spike results.

### 2. Isolated Switch target and guest-code compile

- Add a Switch target selected before the desktop CMake path applies x86/MSVC flags
  or loads D3D12/SDL/Windows dependencies. Keep host tools separate from target builds.
- Compile generated PPC C++ with SIMDe/NEON support; retain `-fno-strict-aliasing`
  and `-ffp-contract=off`, without blanket fast-math. DS2 found both flags necessary.
- Check generated headers, context layout, indirect-call function slots, weak hook
  overrides (DS2 hit a GCC weak-alias issue in its function macro), atomics/reservations,
  endian helpers and MMIO interception on ARM64.
- Add reproducible scripts for dependencies, recompilation, build and SD staging.
  Cache keys must include flags, generated headers and dependency revisions.

**Gate:** generated base-disc code compiles and links with verified mappings/hooks. No
unresolved Win32/x86 dependencies in that target.

### 3. Guest memory and the Horizon runtime

Adapt rexglue-sdk-nx's Switch memory implementation to DAO's layout:

- DAO uses `base + guestAddress` directly and places function-pointer slots after the
  image; include those slots in the reservation and allocation analysis.
- Preserve the 512 MB physical bank's A/C/E aliases and the E view's 0x1000 offset.
  Reserve virtual space separately from physical backing; never allocate 4 GB of RAM.
  DS2 commits physical memory in 4 MB chunks and virtual in 64 KB.
- Validate loader address-space and mapping permissions on supported launch methods.
  Handle failure with an actionable log. Start with full-memory title takeover.
- Implement commit/decommit/recommit zeroing, alignment, protection bookkeeping,
  MMIO faults and any GPU write-watch behavior the renderer actually uses.
- Account for Horizon mapping limits, borrowed backing pointers and exception-handler
  restrictions. Use a safe deferred mechanism for operations forbidden in a fault handler.
- Adapt threads, priorities, TLS, synchronization, clocks, shutdown, host file I/O,
  hashing and paths. Use SD/file bounce buffers where Horizon services cannot access
  aliased guest RAM.

**Gate:** hardware checks prove alias coherence including the offset view, allocation
lifecycle, function dispatch, cross-thread synchronization and MMIO access. Repeated
start/exit does not leak mappings or hang. Log physical backing and mapping counts.

### 4. Headless boot and CPU budget

- Bring up the game with the command ring consumed but nothing drawn. Supply correct
  ring read-pointer progress, scratch-register writes, GPU memory events, interrupts
  and vblank behavior.
- Trace startup milestones and a bounded sample of missing imports/PM4 operations.
  Record thread waits and the last command when progress stops.
- Keep settings conservative: original 30 fps timing, no optional desktop effects.
- Measure guest CPU time per frame by thread at stock clocks: title/menu, and a
  gameplay scene if scripted input can reach one. This is the first CPU feasibility
  number; record it in `docs/switch-status.md`.

**Gate:** a sustained title/menu frame loop without deadlock; ring progress and
guest-visible GPU writes validated; a recorded CPU frame-time baseline. Headless
progress does not establish that rendering, audio or gameplay is correct.

### 5. deko3d renderer and first frames

- Before renderer work, take a desktop capture of a heavy DAO scene (draws per frame,
  render-target passes, resolves, texture formats) and compare it with DS2's measured
  draw counts and GPU times. Record the resulting GPU budget estimate.
- Inventory DAO's shader containers/microcode from game resources or a desktop dump.
  Check formats rather than assuming DS2's containers fit.
- Adapt the shader pipeline: microcode -> HLSL -> DXC SPIR-V -> SPIRV-Cross GLSL ->
  patched UAM DKSH. Pin tools and shared shader helper layouts.
- Build a versioned shader library keyed by original shader identity, specialization
  state and toolchain/layout version. Validate every collected variant; preserve
  compile errors and unknown shaders for diagnosis.
- Integrate deko3d device/queues, frame slots, targets, texture uploads, descriptors,
  vertex/index conversion, endian handling, resolves, clears and presentation. Carry
  over DS2's renderer patches where they apply (formats, resolve-size LRU, cropped and
  stacked depth resolves, partial submits).
- Remove donor-title assumptions deliberately, documenting every remaining approximation.
- Start with logos/title/menu. Compare captures with desktop output. Expand shader
  collection when new content reveals variants; a title-screen cache is not complete.
- Add a live debug menu for renderer switches early (as in the local Chaos Theory port)
  so A/B tests do not need a new NRO.

**Gate:** stable title/menu and first 3D scene, correct aspect ratio, no GPU faults,
repeatable shader cache loading and no unexplained skipped draws in the tested scenes.

### 6. Playable vertical slice

- Add libnx controller mapping, connection handling and rumble; use the system
  keyboard for character naming, integrated with XAM completion/input suppression.
- Port the XMA/FFmpeg decoder and audio scheduling; send mixed audio to libnx audio.
  Validate voices, music, effects, channel layout and long-running synchronization.
- Check DAO's use of depth/stencil, EDRAM overlap, queries, render-to-texture,
  post-processing, movies, portraits, UI blending and texture mip/format conversion.
- Complete new game, character creation, an opening sequence, dialogue, combat,
  area transition, save, clean exit, restart and load. Include several character
  origins as coverage expands; one route does not establish whole-game correctness.
- Preserve save-write failure behavior and backups; exercise missing/full/read-only
  storage cases with test fixtures rather than risking the user's existing saves.

**Gate:** repeatable playable route with working input/audio/save/load, captures
matching desktop behavior, and documented remaining graphics or compatibility issues.

### 7. Performance

- Measure CPU time by thread, GPU time by pass, draw count, uploads, shader stalls,
  decoder cost, memory peaks and streaming I/O. Separate cold-cache and warm-cache runs.
- Evaluate 540p/30 at stock handheld and docked clocks first. Record any elevated
  clock profile separately; results from other games do not predict DAO performance.
- Prioritize measured costs: render-state traffic, texture hashing/untiling,
  EDRAM copies, synchronization, redundant uploads, allocations and SD streaming.
- Replace hot game functions natively only with profile evidence, behind a verify
  mode that runs the original after each call and logs any difference (the local
  Chaos Theory port's `CT_VERIFY_HOT` pattern). Preserve floating-point ordering and
  guest memory effects.
- Test extended play, repeated area transitions and shader-cache growth before
  increasing resolution. Make optional shadow/post-processing reductions explicit settings.

**Gate:** documented frame-time distributions and memory headroom for representative
scenes; stable extended sessions at the selected profile, with regressions tracked.

### 8. Package, broaden coverage and add updated content

- Document host setup and exact SD layout, supported loader mode, controls,
  troubleshooting, config defaults and cache invalidation. Stage only required files.
- Keep game data, generated PPC code and derived shader artifacts out of git.
  Add ignores when introducing new output paths; don't rely on generic binary patterns.
- Run the desktop configure/build checks appropriate to shared-source changes and
  a clean Switch rebuild from pinned dependencies.
- Add TU6/TU7 and DLC after the base-game milestone. Validate separate generated
  mappings/hooks and shader coverage, then Awakening and DLC startup/save behavior.
- Extend the scene matrix, test mods independently and document unsupported desktop
  settings. Record a release's exact source/toolchain versions and known limitations.

**Gate:** reproducible user-owned-data build and a documented tested configuration;
claim broader compatibility only as the corresponding routes/content are exercised.

## Working efficiently

The port will be worked on by Claude Code and Codex sessions. Keep what each session
has to read small:

- `AGENTS.md` (read by Codex; `CLAUDE.md` imports it for Claude Code) holds the exact
  build, stage and run commands. Update it when a command changes.
- `docs/switch-status.md` opens with current phase, last result and open blockers in a
  few lines; history goes below that.
- Write one short note per donor in `docs/switch-donors/` (which files matter, what each
  patch does) so donor sources and `PORTING.md` files are not re-read every session.
- Switch outputs (build, shader library, DKSH cache, staged SD tree) go under
  `build-switch/`, which `.gitignore` already covers, so searches skip them.
- Scripts write full logs to files and print a summary: error count, first errors,
  output path. Build, shader-library and staging scripts follow this from the start.
- On-console logging defaults to counters every N frames plus bounded samples of
  unknown shaders and PM4 operations. Per-draw and per-import traces sit behind env
  vars, as in Chaos Theory's `CT_*` switches.
- Capture and performance comparisons report numbers (frame ms, draws, pixel-diff
  percentages); look at screenshots only when the numbers flag something.

## First implementation batch

1. Pin inputs, move the reference checkouts out of `/tmp`, decide the license.
2. Build and run the diagnostic NRO on hardware.
3. Run spikes A and B and record the runtime decision.
4. Add the Switch target and compile the generated code on the chosen runtime.

Record progress, commands, measurements and unresolved blockers in a companion
`docs/switch-status.md` when implementation begins. Do not advance a gate just
because an NRO links or an upstream README reports success.

## Reference ledger

All links below were collected during the investigation. Only the entries explicitly
marked inspected had source checked locally. Hardware results are donor-project
reports, not independently reproduced here. Unpinned links are discovery references
and must be pinned before adopting their code.

### Inspected source snapshots

| Repository | Inspected revision | Relevant paths |
| --- | --- | --- |
| [Android DAO fork, `daodroid`](https://github.com/udarmolota/Dragon-Age-Origins-Recomp-Android/tree/daodroid) | [02034e99a873d06d270c0cf424188c0da714aa6e](https://github.com/udarmolota/Dragon-Age-Origins-Recomp-Android/tree/02034e99a873d06d270c0cf424188c0da714aa6e) | `DAORecomp/platform.h`, `kernel/host_file.h`, `kernel/memory.cpp`, `kernel/thread.cpp`, `xenia/PATCHES.md`. Default `main` is not the Android integration branch. |
| [DAODroid](https://github.com/udarmolota/DAODroid) | [a57f6ff66747c51d118f0dc0ea168f32b797294c](https://github.com/udarmolota/DAODroid/tree/a57f6ff66747c51d118f0dc0ea168f32b797294c) | `android/runtime/CMakeLists.txt`, `main_headless.cpp`, `xenia_host_vulkan.cpp`, `android/ppc-probe/`, `xenia-vulkan/`, `docs/BUILDING.md`, `docs/status.md`, `.gitmodules`. `docs/status.md` reports the phone build GPU-bound (camp hall 21-55 fps, CPU ~23 %). |
| [rexglue-sdk-nx, `switch`](https://github.com/nx-mod/rexglue-sdk-nx/tree/switch) | [678f3ff20ef4229b2653410da7e8328973b2f081](https://github.com/nx-mod/rexglue-sdk-nx/tree/678f3ff20ef4229b2653410da7e8328973b2f081); renderer work pins [f961303fe3c6e3a90905b379ff4bf3de9a35a757](https://github.com/nx-mod/rexglue-sdk-nx/tree/f961303fe3c6e3a90905b379ff4bf3de9a35a757) (DS2's submodule) | `src/core/guest_memory_switch.{h,cpp}`, `memory_switch.cpp`, `mapped_memory_switch.cpp`, `include/rex/x360/deko/render.h`, `src/x360/deko/`, `src/ui/deko3d/`, `switch/README.md`. |
| [DS2 NX](https://github.com/VasilkovND/ds2-nx) | [61e819ec78cbab6e128457680b33f9460dc298a8](https://github.com/VasilkovND/ds2-nx/tree/61e819ec78cbab6e128457680b33f9460dc298a8) | `deadspace2/src/ds2_gpu.cpp`, `ds2_shader_dump.cpp`, `ds2_shaders.cpp`, `deadspace2/sdk-patches/`, `shaders/README.md`, `shaders/build_library.sh`, `shaders/dksh/`, `deadspace2/PORTING.md`. Inspect its pinned SDK plus patches, not just the SDK's latest branch. |
| [xbox360-nx](https://github.com/nx-mod/xbox360-nx) | [7c193006b1ccd3eded0d640ede336a3419402859](https://github.com/nx-mod/xbox360-nx/tree/7c193006b1ccd3eded0d640ede336a3419402859) | `halo3/`, `nfsmw_pal/`, `docs/porting-another-game.md`, `docs/platform-notes.md`, `docs/native-renderer.md`, `docs/deko3d-devlog.md`, `shaders/`. Former `nx-mod/halo3-nx` redirects here. Halo 3 is listed as not playable. |

### Other Xbox 360 Switch projects and technical references

- [StevensND/nfsmw-nx](https://github.com/StevensND/nfsmw-nx),
  [native-renderer explanation](https://github.com/StevensND/nfsmw-nx/blob/main/docs/native-renderer.md),
  [releases](https://github.com/StevensND/nfsmw-nx/releases),
  [installer sources](https://github.com/StevensND/nfsmw-nx-installer).
  Origin of the `rex::x360` deko3d renderer DS2 uses.
- [Gears of War 2 NX](https://github.com/VasilkovND/gears2-nx): shares SDK patches with DS2.
- [Mortal Kombat 9 NX](https://github.com/Thorhax/mk9-nx) and
  [The Simpsons Game NX](https://github.com/R-drg/the-simpsons-game-nx): check their
  renderer path before treating them as references.
- [Thorhax deko3d reference](https://github.com/Thorhax/Thorhax-deko3d-reference).
- [Daytona recomp NX](https://github.com/toniisound/daytona-recomp-nx): discovery
  reference only; investigate its source platform and architecture before treating
  it as an Xbox 360 runtime donor.
- [nx-mod/xenonrecomp-nx](https://github.com/nx-mod/xenonrecomp-nx): alternative
  AArch64/GCC code-generation work; compare with DAO's pinned generator before use.
- [ReXGlue upstream](https://github.com/rexglue/rexglue-sdk),
  [XenonRecomp upstream](https://github.com/hedge-dev/XenonRecomp),
  [XenosRecomp upstream](https://github.com/hedge-dev/XenosRecomp).
- [Dead Space 2 Recomp](https://github.com/bifftannen1/Dead-Space-2-Recomp),
  [NFSMW Recompiled](https://github.com/madelrandel-blip/NFSMW-Recompiled),
  [NFSMW Android](https://github.com/codepdbh/nfsmw-android).
- [SwitchWakerHD](https://github.com/centollOS/SwitchWakerHD): patched UAM provenance
  cited by donor projects; [libnx](https://github.com/switchbrew/libnx),
  [deko3d](https://github.com/devkitPro/deko3d), [UAM](https://github.com/devkitPro/uam),
  [devkitPro](https://devkitpro.org/),
  [DXC](https://github.com/microsoft/DirectXShaderCompiler),
  [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross).

### Local references

Paths are relative to this checkout unless absolute. Local donor projects are under
`/home/falk/Projects`; record their revisions before copying code.

- [Current build](../CMakeLists.txt), [guest-code build](../DAORecompLib/CMakeLists.txt),
  [memory ABI](../DAORecomp/kernel/memory.h),
  [memory implementation](../DAORecomp/kernel/memory.cpp),
  [GPU host integration](../DAORecomp/gpu/xenia_host.cpp),
  [command processor](../DAORecomp/gpu/command_processor.cpp),
  [Xenia build](../xenia/CMakeLists.txt), [base-disc configuration](../config/DAO.toml).
- [Existing porting playbook](porting-playbook.md) and
  [Xbox 360 recompilation notes](x360-recomp-notes.md).
- `/home/falk/Projects/BLACK-XBERecomp/docs/switch.md`, `switch/build.sh`,
  `switch/build-headless.sh`, `switch/build-uam.sh`, `switch/headless/`,
  `switch/deko3d/`: inspected Switch build, platform and shader-cache patterns.
- `/home/falk/Projects/burnout3-nx/switch/` and `/home/falk/Projects/chaostheory-nx/`:
  further local Switch/deko3d ports. Chaos Theory's verified hot-function rewrites
  (`src/game/hot_*.cpp`, `CT_VERIFY_HOT`) and live debug menu
  (`switch/deko3d/debug_menu.cpp`) are patterns for Phases 5 and 7. BLACK, Burnout 3
  and Chaos Theory target original Xbox NV2A; their renderers do not implement Xenos.
- `/home/falk/Projects/kisak-switch-v2/scripts/platform/switch/`: shared Ryubing
  runners (`run-ryubing-until.sh`, `build-and-run-sp-ryubing.sh`,
  `verify-docked-ryubing.sh`); `chaostheory-nx/switch/ryubing.sh` wraps them per game.
- `/home/falk/Projects/Dependencies/`: local dependency inventory, not an assumed
  pinned toolchain or source of a compatible Xbox 360 renderer.
- `/opt/devkitpro` exists locally; installed package versions and a working target
  build still need validation.

Inspection checkouts are in `/home/falk/Projects/references/` (`dao-android`,
`daodroid`, `rexglue-sdk-nx`, `ds2-nx`, `xbox360-nx`) at the revisions above; the
pinned links are the authoritative references.
