# Switch port status

**Phase:** 3a (guest memory) done on hardware; next 3b. **Last result:** memtest on the
Switch Lite: `SUMMARY pass=80 fail=0 ALL PASS` (log `build-switch/logs/hw-memtest.log`).
Ryubing can't run this path (no process handle for a bare NRO). Phase 1's console run of
`dao-diag.nro` is still pending.

**Resume here:**
1. Phase 3b (threads, sync, clocks, file I/O, the 253 stubs), then Phase 4.
2. Hardware runs: Switch in hbmenu netloader (Y), then `nxlink -a 10.0.0.119 -s <nro> >
   build-switch/logs/hw-<name>.log`. The netloader closes when the NRO exits; press Y again
   for each run. Nothing else may listen on TCP 28771 (a root `nc -lk 28771` once took the
   output). Build NROs with the `<name>_nro` target.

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
| UAM | 1.1.0 (stock; donors use a patched UAM, see SwitchWakerHD) |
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

### 2026-10-30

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
