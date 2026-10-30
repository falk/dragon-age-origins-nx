# Switch build

Separate from the desktop CMake project. Outputs go under `build-switch/`.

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
