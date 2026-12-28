# Agent notes

Shared by Codex (reads this file) and Claude Code (`CLAUDE.md` imports it). Keep it
short; details live in `README.md` ("Developing") and `docs/`.

## Layout

- `DAORecomp/`: runtime (kernel, GPU host, audio, input, UI, patches).
- `DAORecompLib/`: build of the recompiled game code.
- `xenia/`: vendored, patched Xenia sources (`xenia/third_party` is downloaded).
- `ppc/`, `ppc_tu6/`: generated C++ from XenonRecomp (`config/DAO.toml`); gitignored.
- `scripts/`: recompilation, analysis and test tools; `scripts/test/` for game tests.
- `docs/switch-port-plan.md`, `docs/switch-status.md`: the Switch port.

## Saving context

- Never read generated or downloaded trees whole: `ppc/`, `ppc_tu6/`, `analysis/`,
  `build/`, `build-*/`, `tools/`, `thirdparty/`, `xenia/third_party/`, game data.
  Look up a specific symbol instead.
- Search with ripgrep: `rg` for contents, `rg --files | rg <pattern>` for file names.
  It skips gitignored paths. Don't use `grep -r` or `find` over the checkout.
- Send build and run output to a log file and read the summary or errors, not the
  full log.
- Switch outputs go under `build-switch/`.

## Switch port

Start from the top of `docs/switch-status.md` (current phase, last result, blockers),
then the relevant phase in `docs/switch-port-plan.md`. Donor notes:
`docs/switch-donors/`. Update the status file at the end of a session.

License: this repo is MIT. Copy only from MIT/BSD sources and keep their notices.
Never copy or closely paraphrase GPL-3.0 code: `references/ds2-nx/deadspace2/src/`,
all of `references/xbox360-nx` and all of `references/sa2-nx` are reading material only.

Commands (fill in as they become real):

- Diagnostic NRO: `make -C switch/diag > build-switch/logs/diag-build.log 2>&1`
  (`DEVKITPRO=/opt/devkitpro`) -> `build-switch/diag/dao-diag.nro`
- Run under Ryubing: `switch/run-ryubing.sh <nro> <log> [marker] [seconds]`, then
  `rg` the log for the guest's `OutputDebugString` lines
- Game build (guest library + probe NRO, ~6-7 min cold, seconds from ccache): `export DEVKITPRO=/opt/devkitpro;
  cmake -S switch -B build-switch/game -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake;
  cmake --build build-switch/game > build-switch/logs/game-build.log 2>&1` ->
  `build-switch/game/dao-probe.nro` (see `switch/README.md`). A regenerated `ppc_switch`
  needs `switch/loop_barriers.py ppc_switch` (recomp-switch.sh runs it) or CMake stops.
- Headless boot NRO: `cmake --build build-switch/game --target dao-boot_nro` ->
  `build-switch/game/dao-boot.nro`; under Ryubing the SD is `~/.config/Ryujinx/sdcard`
  (`switch/dao/{game,userdata}`, `switch/dao/env.txt`), the guest log `userdata/dao.log`
- uam (the console's shader compiler) with our fixes: `switch/uam/build-uam.sh` ->
  `build-switch/deps/uam/build-switch/libuam.a` (needs mako+meson: a venv in `build-switch/venv-uam`)
- Stage to SD: TBD
- Run on hardware (Switch Lite 10.0.0.119, hbmenu netloader via Y; once per host
  `sudo switch/open-nxlink-port.sh`): `nxlink -a 10.0.0.119 -s <nro> > build-switch/logs/hw-<name>.log`.
  Build with `-DDAO_NXLINK_HOST=<PC IP>` so the NRO connects back.
