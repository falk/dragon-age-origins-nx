# Switch build

Normal Switch builds send diagnostics to stdout and the debugger. Debug and
Profile builds also write SD logs automatically. Select either with
`-DCMAKE_BUILD_TYPE=Debug` or `-DCMAKE_BUILD_TYPE=Profile`. For the standalone
diag Makefile use `make BUILD_TYPE=Debug` or `make BUILD_TYPE=Profile`.
Override the game’s `userdata/dao.log` with `DAO_SD_LOG=1` or `DAO_SD_LOG=0`
in `env.txt` or via nxlink. The diag and memtest tools accept the same
override as their first launch argument.

Separate from the desktop CMake project. Outputs go under `build-switch/` (native) or `out/` (Docker).

## Building with Docker (recommended)

Requires an x86-64 Linux shell (or WSL2) with Docker running Linux containers, internet access for the first image build, and your own Xbox 360 copy of *Dragon Age: Origins* (EN/IT/ES Disc 1, media ID `186A1115`).

```bash
mkdir -p assets
cp /path/to/disc/default.xex assets/default.xex
cp /path/to/disc/packages/core/data/shaders.erf assets/shaders.erf
bash docker/build.sh
```

You can also point directly to an extracted disc's `default.xex` (it automatically picks up `packages/core/data/shaders.erf` beside it) or directly to the Xbox 360 `.iso` (plus optional Ultimate Edition Disc 2 `.iso` / STFS folder / `default.xexp` for Title Update 6 & DLC):

```bash
bash docker/build.sh /path/to/DragonAgeOrigins_Disc1.iso
bash docker/build.sh /path/to/DragonAgeOrigins_Disc1.iso /path/to/DragonAgeOrigins_Disc2.iso
```

The Release build writes:
- **`out/dragon-age-origins-nx.nro`** (Switch executable, symbols in `out/dragon-age-origins-nx.elf`; built for TU6 when Disc 2 / `default.xexp` is given)
- **`out/shaders/dao_shaders.lib`** (compiled shader library from `shaders.erf`; the 5 D3D9 built-in shaders are embedded in the NRO)
- **`out/title_update/default.xexp`** and **`out/userdata/content/454108C0/00000002/`** (when Disc 2 is given)

Game files are mounted read-only inside an offline container (`--network none`) and never enter the Docker image.

### Switch SD card layout

```text
sdmc:/switch/dao/
  dragon-age-origins-nx.nro
  shaders/dao_shaders.lib
  game/
    default.xex
    ... (extracted Disc 1 files)
```

Launch `dragon-age-origins-nx.nro` via hbmenu (title override for full RAM). No `env.txt` is required.

### Build options

| Command | Effect |
|---|---|
| `bash docker/build.sh` | Release build (LTO on, SD logging off, default 4 jobs). |
| `JOBS=8 bash docker/build.sh` | Change parallel job count (use `JOBS=2` on low-RAM setups). |
| `DEBUG=1 bash docker/build.sh` | Debug build (LTO off, frame pointers kept, SD logging on). |
| `PROFILE=1 bash docker/build.sh` | Profile build (Release + `-g`, frame pointers kept, SD logging on). |
| `PGO_DIR=/path/to/gcda bash docker/build.sh` | Release PGO + LTO build using merged `.gcda` profile data. |

## Native build

- `diag/`: libnx diagnostic NRO (Makefile).
- `CMakeLists.txt`: the recompiled game code (`../ppc`) as a static library `DAOGuest`
  for aarch64 with devkitA64 GCC, plus the probe NRO.
- `gcc_compat.h`: force-included clang-builtin shims (`__builtin_assume`,
  `__builtin_rotateleft32/64`, `__builtin_debugtrap`) for GCC.
- `probe/main.cpp`: checks the `PPCFuncMappings` table and the weak-hook mechanism.
- `tools/gen_stubs.py`: stubs (log + abort) for every symbol the library needs from the
  runtime (kernel imports, `DaoGpuRegisterWrite`, `PPCQueryTimebase`).
- `run-ryubing.sh`: run an NRO under Ryubing until a marker appears in its log.

```
export DEVKITPRO=/opt/devkitpro
cmake -S switch -B build-switch/game -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake
cmake --build build-switch/game > build-switch/logs/game-build.log 2>&1   # ~5.5 min on 16 cores
rg -m 20 'error' build-switch/logs/game-build.log
switch/run-ryubing.sh build-switch/game/dao-probe.nro build-switch/logs/ryubing-probe.log 'Clean exit' 60
rg 'dao-probe' build-switch/logs/ryubing-probe.log      # expect "dao-probe: PASS"
```

Changing `gcc_compat.h`, `mmio_hook.h` or the generated headers rebuilds everything.

## Guest memory test (Phase 3a)

`memtest/main.cpp` builds into `dao-memtest.nro` (same CMake project, `cmake --build build-switch/game`; for just this one use the target
`dao-memtest_nro`: `dao-memtest` only links the ELF and leaves an old `.nro` in place).
It compiles DAO's `DAORecomp/kernel/memory.cpp` with the Horizon backend (`memory_switch.cpp`,
`memory_switch_nx.cpp`, `memory_switch_exc.cpp`) against `memtest/shim/` (stand-ins for `stdafx.h`, the
GPU write-watch header and `be<>`), and links `DAOGuest` for the function table and one real function.
Checks: A/C/E view coherence across a chunk boundary and the E+0x1000 offset, 4K/64K heaps and physical
alloc/free/realloc (zero on recommit), function table with a host function and `sub_829D4038`, two threads
through different views, an 8-thread fault storm (register/NEON state kept across first-touch faults), the
whole 512 MB of physical memory touched through the A view only (mapped bytes must stay ~512 MB), and
Init -> tests -> Shutdown three times (mapping counts back to 0). It logs the process's
`LimitableResource_Memory` current/limit after each phase.

```
switch/run-ryubing.sh build-switch/game/dao-memtest.nro build-switch/logs/ryubing-memtest.log 'memtest: SUMMARY' 150
rg 'memtest: (FAIL|SUMMARY)' build-switch/logs/ryubing-memtest.log      # expect "ALL PASS"
```

`run-ryubing.sh` takes the shared emulator lock; an orphaned `Xvfb` from an aborted run keeps it held.
