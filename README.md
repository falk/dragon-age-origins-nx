# Dragon Age: Origins — Nintendo Switch (dragon-age-origins-nx)

Nintendo Switch port of the static Xbox 360 recompilation of *Dragon Age: Origins*, forked from [96dot/Dragon-Age-Origins-Recomp](https://github.com/96dot/Dragon-Age-Origins-Recomp), using a native **deko3d** renderer (`RenderDk`) and `uam` on-console shader compilation. Targets **native 720p at ~60 fps** on stock handheld Switch clocks (460.8 MHz GPU / 1600 MHz memory, 3 CPU cores, no overclock required).

**This repository contains no game code or data.** You need your own copy of *Dragon Age: Origins* for Xbox 360.

## Requirements

- Git, Bash and [Docker](https://docs.docker.com/get-docker/) running Linux containers (x86-64 Linux, macOS, or Windows with WSL2 + Docker Desktop).
- Your own copy of *Dragon Age: Origins* for Xbox 360 (title ID `454108C0`, English/Italian/Spanish Disc 1, media ID `186A1115`, also Disc 1 of the *Ultimate Edition*):
  - Either the disc `.iso`, **or**
  - Extracted `default.xex` and `packages/core/data/shaders.erf`.
- Internet access and ~15 GB of free disk space for the first Docker image and build cache.

## Building with Docker

### Option A: Directly from your Xbox 360 `.iso`

```bash
git clone https://github.com/falk/dragon-age-origins-nx.git
cd dragon-age-origins-nx
bash docker/build.sh /path/to/DragonAgeOrigins.iso
```

### Option B: From extracted disc files

```bash
git clone https://github.com/falk/dragon-age-origins-nx.git
cd dragon-age-origins-nx
mkdir -p assets
cp /path/to/disc/default.xex assets/default.xex
cp /path/to/disc/packages/core/data/shaders.erf assets/shaders.erf
bash docker/build.sh
```

*(You can also pass `/path/to/disc/default.xex` directly — the script automatically picks up `packages/core/data/shaders.erf` next to it.)*

The script builds the Switch toolchain image, then runs the entire recompilation, shader translation and link inside an offline container (`--network none`). Your game files are mounted read-only and never enter the Docker image.

The finished Release build writes:
- **`out/dragon-age-origins-nx.nro`** — Switch executable (symbols in `out/dragon-age-origins-nx.elf`)
- **`out/shaders/dao_shaders.lib`** — compiled game shader library (the 5 D3D9 built-in shaders are embedded in the NRO)

Re-running `bash docker/build.sh` reuses Docker layers, cached generated C++ (`out/docker/work/`), `ccache`, and `dao_shaders.lib`.

## Installing on Switch

Copy the built files and your extracted Xbox 360 Disc 1 data onto your microSD card:

```text
sdmc:/switch/dao/
  dragon-age-origins-nx.nro
  shaders/
    dao_shaders.lib
  game/
    default.xex
    ... (all remaining files from Disc 1)
```

Launch **`dragon-age-origins-nx.nro`** through **hbmenu using title override** (hold **R** while launching any installed title so the app gets full RAM — applet mode does not have enough memory). No `env.txt` or sys-clk profile is required.

On the first run, `uam` compiles active shaders to `sdmc:/switch/dao/userdata/dao_dksh.bin` and reuses that cache on subsequent launches.

## Build options

The default build is **Release** (`-O3`, LTO on, SD logging off, no debugging or profiling enabled).

| Command | Effect |
|---|---|
| `bash docker/build.sh` | Release build (LTO on, SD logging off, 4 parallel jobs). |
| `JOBS=8 bash docker/build.sh` | Set parallel jobs (use `JOBS=2` on low-RAM setups). |
| `LTO=OFF bash docker/build.sh` | Faster Release build with lower peak link RAM (~58 fps vs ~60 fps). |
| `DEBUG=1 bash docker/build.sh` | Debug build (LTO off, frame pointers kept, SD logging on). |
| `PROFILE=1 bash docker/build.sh` | Profile build (Release + `-g`, frame pointers kept, SD logging on). |
| `PGO_DIR=/path/to/gcda bash docker/build.sh` | Release PGO + LTO build using merged `.gcda` profile data. |

## Developer notes

- Native devkitPro builds, diagnostic NROs and Ryubing testing: [switch/README.md](switch/README.md)
- Switch port architecture and hardware performance log: [docs/switch-status.md](docs/switch-status.md)
- Upstream desktop Windows/Linux project: [96dot/Dragon-Age-Origins-Recomp](https://github.com/96dot/Dragon-Age-Origins-Recomp)

## License

MIT (see `LICENSE`), with third-party components under their own permissive licenses:
- `xenia/` — Xenia project (BSD-3-Clause, see `xenia/LICENSE`).
- `switch/renderdk/` — RenderDk / rexglue-sdk-nx deko3d backend (BSD-3-Clause, see `switch/renderdk/LICENSE`).
- `switch/shaders/XenosRecomp/` — XenosRecomp shader translator (MIT, see `switch/shaders/XenosRecomp/LICENSE.md`).
- `devkitPro/uam` — downloaded and built inside Docker under its upstream license.

*Dragon Age* is a trademark of Electronic Arts; this project is not affiliated with EA, BioWare, Microsoft or Nintendo.
