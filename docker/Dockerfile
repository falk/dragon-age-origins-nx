FROM devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      clang g++ cmake ninja-build git bison flex python3 python3-mako meson \
      pkg-config ca-certificates curl zlib1g-dev ccache \
      glslang-tools spirv-tools \
 && rm -rf /var/lib/apt/lists/*

RUN dkp-pacman -Syu --noconfirm --needed \
      deko3d switch-cmake \
 && dkp-pacman -Scc --noconfirm

# Pinned third-party dependencies used by the Switch build (mirrors installer/deps.py).
RUN mkdir -p /opt/dao-deps \
 && git clone --filter=blob:none --no-checkout https://github.com/xenia-canary/xenia-canary.git /opt/dao-deps/xenia-canary \
 && git -C /opt/dao-deps/xenia-canary sparse-checkout set --no-cone \
      LICENSE third_party/ffmpeg-xenia third_party/stb \
 && git -C /opt/dao-deps/xenia-canary checkout 1c81b867473806b2845a1946b2d185c9d888a319 \
 && rm -rf /opt/dao-deps/xenia-canary/.git

RUN set -eux; \
    clone_pin() { \
      dest="$1"; url="$2"; rev="$3"; shift 3; \
      mkdir -p "$dest"; \
      git init "$dest"; \
      git -C "$dest" remote add origin "$url"; \
      if [ "$#" -gt 0 ]; then \
        git -C "$dest" sparse-checkout set --no-cone "$@"; \
        git -C "$dest" fetch --depth 1 --filter=blob:none origin "$rev"; \
      else \
        git -C "$dest" fetch --depth 1 origin "$rev"; \
      fi; \
      git -C "$dest" checkout FETCH_HEAD; \
      rm -rf "$dest/.git"; \
    }; \
    TP=/opt/dao-deps/xenia-canary/third_party; \
    clone_pin "$TP/FFmpeg"       https://github.com/has207/FFmpeg.git        d980192e175e6ff95bcd287af77e16fcb6597974; \
    clone_pin "$TP/cxxopts"      https://github.com/jarro2783/cxxopts.git    f029892dab60526184ee42ae63a7f6d19a6b0e49; \
    clone_pin "$TP/fmt"          https://github.com/fmtlib/fmt.git           407c905e45ad75fc29bf0f9bb7c5c2fd3475976f; \
    clone_pin "$TP/rapidjson"    https://github.com/Tencent/rapidjson.git    7c73dd7de7c4f14379b781418c6e947ad464c818 license.txt include; \
    clone_pin "$TP/tomlplusplus" https://github.com/marzer/tomlplusplus.git  708fff700f36ab3c2ab107b984ec9f3b8be5f055; \
    clone_pin "$TP/xxhash"       https://github.com/Cyan4973/xxHash.git      e626a72bc2321cd320e953a0ccf1584cad60f363

# XenonRecomp (kept clean here; patched with scripts/patch_recompiler.py at build time).
RUN git clone https://github.com/hedge-dev/XenonRecomp.git /opt/dao-deps/XenonRecomp \
 && git -C /opt/dao-deps/XenonRecomp checkout ddd128bcca99fe8bfbb99bea583c972351fa6ace \
 && git -C /opt/dao-deps/XenonRecomp submodule update --init --recursive --depth 1 \
 && find /opt/dao-deps/XenonRecomp -name .git -exec rm -rf {} +

ARG JOBS=4
# SPIRV-Cross for offline dao_shaders.lib generation from shaders.erf.
RUN git clone --depth 1 https://github.com/KhronosGroup/SPIRV-Cross.git /tmp/spirv-cross \
 && cmake -S /tmp/spirv-cross -B /tmp/spirv-cross-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DSPIRV_CROSS_ENABLE_TESTS=OFF -DSPIRV_CROSS_SHARED=OFF -DSPIRV_CROSS_ENABLE_C_API=OFF \
 && ninja -C /tmp/spirv-cross-build -j "$JOBS" spirv-cross \
 && mkdir -p /opt/dao-deps/bin \
 && cp /tmp/spirv-cross-build/spirv-cross /opt/dao-deps/bin/spirv-cross \
 && rm -rf /tmp/spirv-cross /tmp/spirv-cross-build

# Patched devkitPro uam (in-memory DKSH output + Maxwell warp fixes) prebuilt for Switch.
COPY switch/uam /tmp/uam-cfg
RUN git clone https://github.com/devkitPro/uam.git /opt/dao-deps/uam \
 && git -C /opt/dao-deps/uam checkout 5a5afc2 \
 && git -C /opt/dao-deps/uam apply /tmp/uam-cfg/uam.patch \
 && meson setup /opt/dao-deps/uam/build-switch /opt/dao-deps/uam \
      --cross-file /tmp/uam-cfg/switch-cross.txt \
      --buildtype=release -Db_ndebug=true \
 && ninja -C /opt/dao-deps/uam/build-switch -j "$JOBS" libuam.a \
 && rm -rf /opt/dao-deps/uam/.git /tmp/uam-cfg

ENV HOME=/tmp
ENV DEVKITPRO=/opt/devkitpro
ENV PATH="/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:${PATH}"
WORKDIR /work
