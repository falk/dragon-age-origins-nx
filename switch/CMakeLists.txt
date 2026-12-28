# Switch build of the recompiled game code (Phase 2 of docs/switch-port-plan.md).
# Separate project from the desktop CMakeLists.txt. Configure and build (see switch/README.md):
#   export DEVKITPRO=/opt/devkitpro
#   cmake -S switch -B build-switch/game -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake
#   cmake --build build-switch/game
cmake_minimum_required(VERSION 3.20)
project(DAOSwitch C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Switch build type" FORCE)
endif()
foreach(lang C CXX)
    if(NOT CMAKE_${lang}_FLAGS_PROFILE)
        set(CMAKE_${lang}_FLAGS_PROFILE "${CMAKE_${lang}_FLAGS_RELEASE} -g")
    endif()
endforeach()

get_filename_component(DAO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
option(DAO_SWITCH_TU6_ONLY "Build Switch executable for Title Update 6 (ppc_switch_tu6)" OFF)
set(DAO_PPC_DIR ${DAO_ROOT}/ppc_switch CACHE PATH "XenonRecomp output directory (switch/recomp-switch.sh)")
set(DAO_PPC_TU6_DIR ${DAO_ROOT}/ppc_switch_tu6 CACHE PATH "XenonRecomp Title Update 6 output directory")
if(DAO_SWITCH_TU6_ONLY)
    set(DAO_ACTIVE_PPC_DIR ${DAO_PPC_TU6_DIR})
    set(DAO_ACTIVE_BUILD_INFO DaoBuildTu6)
    set(DAO_ACTIVE_BUILD_MAPPINGS PPCFuncMappings_tu6)
else()
    set(DAO_ACTIVE_PPC_DIR ${DAO_PPC_DIR})
    set(DAO_ACTIVE_BUILD_INFO DaoBuildDisc)
    set(DAO_ACTIVE_BUILD_MAPPINGS PPCFuncMappings)
endif()
set(DAO_SIMDE_DIR ${DAO_ROOT}/tools/XenonRecomp/thirdparty/simde)
set(DAO_LIB_DIR ${DAO_ROOT}/DAORecompLib)

# --- Optimization, LTO, and PGO options ---
# DAO_GUEST_OPT: optimization level for recompiled game code (-O3 for peak Switch perf; -O2 fallback).
set(DAO_GUEST_OPT "-O3" CACHE STRING "Optimization flag for the recompiled game code")
set(DAO_GUEST_EXTRA_DEFS "" CACHE STRING "Semicolon-separated extra compile definitions for DAOGuest (e.g. DAO_DEAD_DEFS_OFF)")
# Omit x29 frame pointer in Release builds (kept in Debug/Profile so sampler.cpp stack chains work).
option(DAO_OMIT_FRAME_POINTER "Omit frame pointer in DAOGuest Release builds" ON)
option(DAO_NO_MATH_ERRNO "Compile with -fno-math-errno (inline fsqrt)" ON)
option(DAO_SWITCH_LTO "Build DAOGuest, DAORuntime, dao-renderdk, dao-boot with LTO" OFF)
set(DAO_SWITCH_LTO_JOBS "8" CACHE STRING "Parallel LTRANS jobs for LTO link")
set(DAO_PGO "OFF" CACHE STRING "PGO mode: OFF, generate, or use")
set(DAO_PGO_DIR "${CMAKE_BINARY_DIR}/pgo_data" CACHE PATH "Directory holding merged .gcda files for PGO")
set(DAO_SWITCH_INLINE_AUTO "64" CACHE STRING "GCC max-inline-insns-auto under LTO/PGO")
set(DAO_SWITCH_INLINE_UNIT_GROWTH "12" CACHE STRING "GCC inline-unit-growth under LTO/PGO")

if(DAO_SWITCH_LTO)
    find_program(DAO_GCC_AR aarch64-none-elf-gcc-ar HINTS /opt/devkitpro/devkitA64/bin)
    find_program(DAO_GCC_RANLIB aarch64-none-elf-gcc-ranlib HINTS /opt/devkitpro/devkitA64/bin)
    if(DAO_GCC_AR AND DAO_GCC_RANLIB)
        set(CMAKE_AR "${DAO_GCC_AR}" CACHE FILEPATH "Archiver" FORCE)
        set(CMAKE_RANLIB "${DAO_GCC_RANLIB}" CACHE FILEPATH "Ranlib" FORCE)
        set(CMAKE_C_ARCHIVE_CREATE "<CMAKE_AR> qc <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(CMAKE_CXX_ARCHIVE_CREATE "<CMAKE_AR> qc <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(CMAKE_C_ARCHIVE_FINISH "<CMAKE_RANLIB> <TARGET>")
        set(CMAKE_CXX_ARCHIVE_FINISH "<CMAKE_RANLIB> <TARGET>")
    else()
        message(FATAL_ERROR "DAO_SWITCH_LTO=ON requires aarch64-none-elf-gcc-ar and aarch64-none-elf-gcc-ranlib")
    endif()
endif()

# ccache: disable when PGO is active (ninja/ccache don't hash .gcda files, and don't pollute cache with instrumented objects).
option(DAO_CCACHE "Compile through ccache when found" ON)
find_program(DAO_CCACHE_PROGRAM ccache)
if(DAO_CCACHE AND DAO_CCACHE_PROGRAM AND DAO_PGO STREQUAL "OFF")
    set(DAO_CCACHE_LAUNCHER env CCACHE_BASEDIR=${DAO_ROOT} CCACHE_NOHASHDIR=1 CCACHE_MAXSIZE=25G
        CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime ${DAO_CCACHE_PROGRAM})
    set(CMAKE_C_COMPILER_LAUNCHER ${DAO_CCACHE_LAUNCHER})
    set(CMAKE_CXX_COMPILER_LAUNCHER ${DAO_CCACHE_LAUNCHER})
endif()

file(GLOB DAO_PPC_SOURCES CONFIGURE_DEPENDS
    ${DAO_ACTIVE_PPC_DIR}/ppc_recomp.*.cpp
    ${DAO_ACTIVE_PPC_DIR}/ppc_func_mapping.cpp)

# Plain guest loads with loop-head barriers (switch/loop_barriers.py must have run on ppc_switch); OFF = asm loads.
option(DAO_GUEST_PLAIN_LOADS "Plain guest loads with loop barriers" ON)
if(DAO_GUEST_PLAIN_LOADS)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${DAO_ACTIVE_PPC_DIR}/ppc_recomp_shared.h)
    file(STRINGS ${DAO_ACTIVE_PPC_DIR}/ppc_recomp_shared.h DAO_LOOP_BARRIERS REGEX "^// loop_barriers.py" LIMIT_COUNT 1)
    if(NOT DAO_LOOP_BARRIERS)
        message(FATAL_ERROR "${DAO_ACTIVE_PPC_DIR} has no loop barriers: run switch/loop_barriers.py on it, "
            "or configure with -DDAO_GUEST_PLAIN_LOADS=OFF")
    endif()
endif()
add_library(DAOGuest STATIC ${DAO_PPC_SOURCES} ${DAO_LIB_DIR}/build_info.cpp)
set_target_properties(DAOGuest PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)

target_include_directories(DAOGuest PUBLIC ${DAO_ACTIVE_PPC_DIR} ${DAO_SIMDE_DIR} ${DAO_LIB_DIR})
target_compile_definitions(DAOGuest PRIVATE
    DAO_BUILD_INFO=${DAO_ACTIVE_BUILD_INFO}
    DAO_BUILD_MAPPINGS=${DAO_ACTIVE_BUILD_MAPPINGS}
    $<IF:$<BOOL:${DAO_GUEST_PLAIN_LOADS}>,DAO_GUEST_PLAIN_LOADS,DAO_GUEST_ASM_LOADS>
    DAO_GUEST_ASM_STORES # gcc_compat.h: guest stores as asm (GCC keeps ctx in registers)
    ${DAO_GUEST_EXTRA_DEFS})
if(DAO_SWITCH_TU6_ONLY)
    target_compile_definitions(DAOGuest PUBLIC DAO_HAS_TU6=1 DAO_TU6_ONLY=1)
endif()

# Desktop semantics (DAORecompLib/CMakeLists.txt): no strict aliasing, strict FP (no
# contraction, no fast-math), mmio_hook.h forced into the generated code.
# Line tables only (addr2line still works; the profiler uses nm): overrides the toolchain's -g.
set(DAO_GUEST_DEBUG "-g1" CACHE STRING "Debug info flag for the recompiled game code")
target_compile_options(DAOGuest PRIVATE
    ${DAO_GUEST_OPT}
    ${DAO_GUEST_DEBUG}
    -fno-strict-aliasing
    -ffp-contract=off
    -fno-fast-math
    $<$<BOOL:${DAO_NO_MATH_ERRNO}>:-fno-math-errno>
    $<$<AND:$<BOOL:${DAO_OMIT_FRAME_POINTER}>,$<CONFIG:Release>>:-fomit-frame-pointer>
    -Wno-unused-label
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h"
    "SHELL:-include ${DAO_LIB_DIR}/mmio_hook.h")

target_precompile_headers(DAOGuest PRIVATE ${DAO_ACTIVE_PPC_DIR}/ppc_recomp_shared.h)

# PC address for nxlink stdio on hardware, overriding the netloader's: -DDAO_NXLINK_HOST=<PC-IP>
set(DAO_NXLINK_HOST "" CACHE STRING "PC IP for nxlink stdio")

# --- Probe & Memtest NROs (Disc 1 diagnostic targets) ----------------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NOT DAO_SWITCH_TU6_ONLY)
set(DAO_STUBS ${CMAKE_BINARY_DIR}/probe_stubs.cpp)
add_custom_command(
    OUTPUT ${DAO_STUBS}
    COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_stubs.py
            ${CMAKE_NM} $<TARGET_FILE:DAOGuest> ${DAO_STUBS}
    DEPENDS DAOGuest ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_stubs.py
    COMMENT "Generating stubs for unresolved runtime symbols")

add_executable(dao-probe probe/main.cpp ${DAO_STUBS})
target_link_libraries(dao-probe PRIVATE DAOGuest)
# The library has no cross-references to main; keep every object (the mapping table pulls
# them in anyway).
set_target_properties(dao-probe PROPERTIES CXX_STANDARD 20)
target_link_options(dao-probe PRIVATE -Wl,--gc-sections)
nx_create_nro(dao-probe NOICON)

# --- Guest memory test NRO (Phase 3a) ---------------------------------------------------------
# DAO's kernel/memory.cpp + the Horizon backend, with shim/ standing in for stdafx.h and the GPU
# write-watch. Links DAOGuest for the function table and one real generated function.
set(DAO_KERNEL_DIR ${DAO_ROOT}/DAORecomp/kernel)
add_executable(dao-memtest
    memtest/main.cpp
    ${DAO_KERNEL_DIR}/memory.cpp
    ${DAO_KERNEL_DIR}/memory_switch.cpp
    ${DAO_KERNEL_DIR}/memory_switch_nx.cpp
    ${DAO_KERNEL_DIR}/memory_switch_exc.cpp
    ${DAO_STUBS})
# shim/ first so its stdafx.h wins; DAORecomp for "gpu/xenia_host.h" (shimmed) and "kernel/...".
target_include_directories(dao-memtest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/memtest/shim
    ${DAO_ROOT}/DAORecomp
    ${DAO_ROOT}/tools/XenonRecomp/XenonUtils)
target_compile_options(dao-memtest PRIVATE -O2 -fno-strict-aliasing "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h")
target_link_libraries(dao-memtest PRIVATE DAOGuest)
if(DAO_NXLINK_HOST)
    target_compile_definitions(dao-memtest PRIVATE DAO_NXLINK_HOST="${DAO_NXLINK_HOST}")
endif()
set_target_properties(dao-memtest PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)
target_link_options(dao-memtest PRIVATE -Wl,--gc-sections)
nx_create_nro(dao-memtest NOICON)
endif()

# --- Headless boot NRO (Phase 3b/4) -------------------------------------------------------------
# DAO's runtime (kernel, VFS, loader) on its POSIX branches (ported from dao-android) plus
# Horizon pieces, no GPU or audio output. Unresolved runtime symbols get generated stubs.
set(DAO_RT_DIR ${DAO_ROOT}/DAORecomp)
set(DAO_TP ${DAO_ROOT}/tools/xenia-canary/third_party)

# Xenia's FFmpeg subset (libavcodec with the xmaframes decoder, which stock switch-ffmpeg
# lacks), as daodroid builds it for arm64, NEON files included (ffmpeg-xenia/config.h
# declares them external for aarch64). xenia-canary's third_party CMake defines the GAS
# helper; ffmpeg.cmake only calls it.
set(XE_TP ${DAO_TP})
set(XE_TARGET_X86_64 FALSE)
set(XE_TARGET_AARCH64 TRUE)
set(XE_HAS_GAS_ASM TRUE)
enable_language(ASM)
function(xe_add_gas_sources target)
    set_source_files_properties(${ARGN} PROPERTIES LANGUAGE ASM)
    target_sources(${target} PRIVATE ${ARGN})
endfunction()
include(${DAO_ROOT}/xenia/ffmpeg.cmake)
# compat/: headers newlib lacks (sys/mman.h).
set(DAO_COMPAT ${CMAKE_CURRENT_SOURCE_DIR}/compat)
foreach(t libavutil libavcodec)
    target_include_directories(${t} PRIVATE ${DAO_COMPAT})
    # GCC 14+ makes these errors; Xenia's codec lists use AVCodec* for FFCodec*.
    target_compile_options(${t} PRIVATE -Wno-error=incompatible-pointer-types -Wno-error=int-conversion
        -Wno-error=implicit-function-declaration)
endforeach()

# XenonUtils' xbox.h has be<> members in an anonymous struct, which GCC rejects; DAO doesn't
# use that struct (XXOVERLAPPED), so a copy with plain members goes first on the include path.
# Its sources include "xbox.h" by relative path, so the whole directory is copied.
file(GLOB DAO_XENON_UTILS ${DAO_ROOT}/tools/XenonRecomp/XenonUtils/*.h ${DAO_ROOT}/tools/XenonRecomp/XenonUtils/*.cpp)
foreach(f ${DAO_XENON_UTILS})
    get_filename_component(n ${f} NAME)
    configure_file(${f} ${CMAKE_BINARY_DIR}/xenon_gcc/${n} COPYONLY)
endforeach()
file(READ ${DAO_ROOT}/tools/XenonRecomp/XenonUtils/xbox.h DAO_XBOX_H)
string(REPLACE "be<uint32_t> Error;" "uint32_t Error;" DAO_XBOX_H "${DAO_XBOX_H}")
string(REPLACE "be<uint32_t> Length;" "uint32_t Length;" DAO_XBOX_H "${DAO_XBOX_H}")
file(WRITE ${CMAKE_BINARY_DIR}/xenon_gcc/xbox.h "${DAO_XBOX_H}")

add_library(dao-fmt STATIC ${DAO_TP}/fmt/src/format.cc)
target_include_directories(dao-fmt PUBLIC ${DAO_TP}/fmt/include)

# XenonUtils: the XEX loader (decryption, LZX decompression), as daodroid builds it.
set(DAO_XENON ${DAO_ROOT}/tools/XenonRecomp)
add_library(XenonUtils STATIC
    ${CMAKE_BINARY_DIR}/xenon_gcc/xex.cpp
    ${CMAKE_BINARY_DIR}/xenon_gcc/image.cpp
    ${CMAKE_BINARY_DIR}/xenon_gcc/xex_patcher.cpp
    ${DAO_XENON}/thirdparty/libmspack/libmspack/mspack/lzxd.c
    ${DAO_XENON}/thirdparty/tiny-AES-c/aes.c)
target_include_directories(XenonUtils
    PUBLIC ${CMAKE_BINARY_DIR}/xenon_gcc ${DAO_XENON}/thirdparty/simde
    PRIVATE ${DAO_COMPAT} ${DAO_XENON}/XenonUtils ${DAO_XENON}/thirdparty/libmspack/libmspack/mspack ${DAO_XENON}/thirdparty/tiny-AES-c
            ${DAO_XENON}/thirdparty/TinySHA1)
target_compile_options(XenonUtils PRIVATE -w
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h>")
set_target_properties(XenonUtils PROPERTIES CXX_STANDARD 20 CXX_EXTENSIONS ON)

# The runtime sources daodroid's headless build compiles (android/runtime/CMakeLists.txt),
# without its Vulkan xenia_host: boot/xenia_host_null.cpp stands in.
file(GLOB DAO_RT_KERNEL CONFIGURE_DEPENDS ${DAO_RT_DIR}/kernel/*.cpp)
add_library(DAORuntime STATIC
    ${DAO_RT_KERNEL}
    ${DAO_RT_DIR}/apu/audio.cpp
    ${DAO_RT_DIR}/apu/xma_decoder.cpp
    ${DAO_RT_DIR}/apu/xma_trace.cpp
    ${DAO_RT_DIR}/gpu/command_processor.cpp
    ${DAO_RT_DIR}/gpu/video.cpp
    ${DAO_RT_DIR}/cpu/hot_functions.cpp
    ${DAO_RT_DIR}/gpu/camera_fov.cpp
    ${DAO_RT_DIR}/gpu/d3d_queries.cpp
    ${DAO_RT_DIR}/gpu/effect_params.cpp
    ${DAO_RT_DIR}/gpu/held_shot.cpp
    ${DAO_RT_DIR}/gpu/xenia_memory.cpp
    ${DAO_ROOT}/xenia/src/xenia/base/mutex.cc
    ${DAO_RT_DIR}/content/installed.cpp
    ${DAO_RT_DIR}/content/save_backups.cpp
    ${DAO_RT_DIR}/ui/erf.cpp
    ${DAO_RT_DIR}/ui/menu_movies.cpp
    ${DAO_RT_DIR}/ui/graphics_menu.cpp
    ${DAO_RT_DIR}/ui/cheats.cpp
    ${DAO_RT_DIR}/settings.cpp
    ${DAO_RT_DIR}/log.cpp
    ${DAO_RT_DIR}/files.cpp
    ${DAO_RT_DIR}/hash.cpp
    ${DAO_RT_DIR}/program.cpp
    ${DAO_RT_DIR}/version.cpp
    ${DAO_RT_DIR}/patches/patches.cpp)
target_include_directories(DAORuntime PUBLIC
    ${DAO_COMPAT}
    ${CMAKE_BINARY_DIR}/xenon_gcc
    ${DAO_RT_DIR}
    ${DAO_ROOT}/tools/XenonRecomp/thirdparty/TinySHA1
    ${DAO_ROOT}/xenia/src
    ${DAO_ROOT}/tools/xenia-canary
    ${DAO_TP}/rapidjson/include
    ${DAO_TP}/tomlplusplus/include
    ${DAO_TP}/fmt/include
    ${DAO_TP}/ffmpeg-xenia
    ${DAO_TP}/FFmpeg)
target_compile_definitions(DAORuntime PUBLIC DAO_VERSION="switch-dev")
target_compile_options(DAORuntime PRIVATE -O3 -fno-strict-aliasing -ffp-contract=off -fno-fast-math
    $<$<BOOL:${DAO_NO_MATH_ERRNO}>:-fno-math-errno>
    -Wno-unused-parameter
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h")
target_link_libraries(DAORuntime PUBLIC DAOGuest XenonUtils libavcodec libavutil dao-fmt)
set_target_properties(DAORuntime PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)

# rexglue-sdk-nx's deko3d renderer (switch/renderdk, BSD-3-Clause) with DAO's glue
# (switch/renderdk/dao). It compiles GLSL on the console with devkitPro's uam, from a build
# with the in-memory DKSH output (DekoCompiler::OutputDkshToMemory); DAO_UAM_DIR is its
# checkout, with the aarch64 library in build-switch/.
set(DAO_UAM_DIR "${DAO_ROOT}/build-switch/deps/uam" CACHE PATH "uam checkout with build-switch/libuam.a (switch/uam/build-uam.sh)")
set(DAO_RDK ${CMAKE_CURRENT_SOURCE_DIR}/renderdk)
add_library(dao-renderdk STATIC
    ${DAO_RDK}/src/ui/deko3d/cache_dksh.cpp
    ${DAO_RDK}/src/ui/deko3d/compiler.cpp
    ${DAO_RDK}/src/ui/deko3d/glsl.cpp
    ${DAO_RDK}/src/ui/deko3d/core.cpp
    ${DAO_RDK}/src/x360/deko/targets.cpp
    ${DAO_RDK}/src/x360/deko/draws.cpp
    ${DAO_RDK}/src/x360/deko/geometry.cpp
    ${DAO_RDK}/src/x360/deko/textures.cpp
    ${DAO_RDK}/dao/glue.cpp
    ${DAO_RDK}/dao/uam_api.cpp)
target_include_directories(dao-renderdk PUBLIC ${DAO_RDK}/include ${DAO_RDK}/dao ${DAO_RDK}/shim ${DAO_TP}/xxhash)
target_include_directories(dao-renderdk PRIVATE ${DAO_RDK}/src ${DAO_UAM_DIR}/source)
target_compile_definitions(dao-renderdk PUBLIC REX_PLATFORM_SWITCH XXH_INLINE_ALL XXH_FORCE_MEMORY_ACCESS=0)
target_compile_options(dao-renderdk PRIVATE -O3 -Wno-attributes)
target_link_libraries(dao-renderdk PUBLIC dao-fmt ${DAO_UAM_DIR}/build-switch/libuam.a deko3d)
# uam's interface header pulls in its Mesa headers: the include paths and defines of its build.
set_source_files_properties(${DAO_RDK}/dao/uam_api.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${DAO_UAM_DIR}/mesa-imported;${DAO_UAM_DIR}/build-switch/mesa-imported;${DAO_UAM_DIR}/build-switch/mesa-imported/glsl;${DAO_UAM_DIR}/mesa-imported/glsl;${DAO_UAM_DIR}/mesa-imported/glsl/glcpp"
    COMPILE_DEFINITIONS "DESKTOP;_GNU_SOURCE")
set_target_properties(dao-renderdk PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)

add_executable(dao-boot
    boot/main.cpp
    boot/stubs.cpp
    boot/audio_output_switch.cpp
    boot/gpu_clock.cpp
    boot/sampler.cpp
    boot/pgo_switch.cpp
    boot/mode_hook.cpp
    boot/xenia_host_null.cpp
    boot/platform_switch.cpp
    boot/stb_impl.cpp
    boot/libc_supplement.c
    boot/sdl_pad_switch.cpp
    boot/deko_present.cpp
    boot/render_probe.cpp
    boot/render_deko.cpp
    ${DAO_RT_DIR}/input/input.cpp)
# boot/shim: SDL3's API without SDL, as daodroid's headless build; the gamepad over libnx.
target_include_directories(dao-boot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/boot/shim ${DAO_TP}/xxhash)
target_compile_definitions(dao-boot PRIVATE DAO_HEADLESS=1 XXH_FORCE_MEMORY_ACCESS=0)
target_compile_options(dao-boot PRIVATE -O3 -fno-strict-aliasing -ffp-contract=off -fno-fast-math
    $<$<BOOL:${DAO_NO_MATH_ERRNO}>:-fno-math-errno>
    -Wno-unused-parameter
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h>")
if(DAO_NXLINK_HOST)
    target_compile_definitions(dao-boot PRIVATE DAO_NXLINK_HOST="${DAO_NXLINK_HOST}")
endif()
# The guest code calls the runtime (imports, hooks) and the runtime calls the guest code. The
# runtime goes in whole (as daodroid links it): import_stubs.cpp's weak __imp__ stubs would
# otherwise satisfy the guest's references, and the members with the real imports never get
# pulled out of the archive. --gc-sections drops what is unused.
# CMake's Generic platform (devkitPro) doesn't define WHOLE_ARCHIVE; this is GNU ld's.
set(CMAKE_CXX_LINK_LIBRARY_USING_WHOLE_ARCHIVE
    "LINKER:--whole-archive" "<LINK_ITEM>" "LINKER:--no-whole-archive")
set(CMAKE_CXX_LINK_LIBRARY_USING_WHOLE_ARCHIVE_SUPPORTED TRUE)
target_link_libraries(dao-boot PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,DAORuntime>" dao-renderdk deko3d)
# RenderDk's headers need C++23 (std::byteswap); the rest of the boot code is C++20.
set_source_files_properties(boot/render_deko.cpp PROPERTIES COMPILE_OPTIONS "-std=gnu++23")
set_target_properties(dao-boot PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)
# The exception entry (kernel/memory_switch_exc.cpp) overrides a weak libnx symbol: nothing
# references it, so it is pulled out of the library by name.
target_link_options(dao-boot PRIVATE -Wl,--gc-sections -Wl,-u,__libnx_exception_entry -Wl,--wrap=__cxa_throw)

# --- LTO and PGO flags on DAOGuest, DAORuntime, dao-renderdk, dao-boot ---
set(DAO_OPT_TARGETS DAOGuest DAORuntime dao-renderdk dao-boot)
if(DAO_SWITCH_LTO)
    foreach(t ${DAO_OPT_TARGETS})
        target_compile_options(${t} PRIVATE -flto -fno-fat-lto-objects -fno-semantic-interposition)
    endforeach()
    # Keep pgo_switch.cpp and memory_switch_exc.cpp (top-level exception asm referencing C globals) out of LTO.
    set_source_files_properties(
        boot/pgo_switch.cpp
        ${DAO_RT_DIR}/kernel/memory_switch_exc.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-lto")
    target_compile_options(DAOGuest PRIVATE
        "SHELL:--param max-inline-insns-auto=${DAO_SWITCH_INLINE_AUTO}"
        "SHELL:--param inline-unit-growth=${DAO_SWITCH_INLINE_UNIT_GROWTH}")
    target_link_options(dao-boot PRIVATE
        ${DAO_GUEST_OPT}
        -flto=${DAO_SWITCH_LTO_JOBS}
        -flto-partition=balanced
        -fno-strict-aliasing
        -ffp-contract=off
        -fno-fast-math
        $<$<BOOL:${DAO_NO_MATH_ERRNO}>:-fno-math-errno>
        $<$<AND:$<BOOL:${DAO_OMIT_FRAME_POINTER}>,$<CONFIG:Release>>:-fomit-frame-pointer>
        "SHELL:--param max-inline-insns-auto=${DAO_SWITCH_INLINE_AUTO}"
        "SHELL:--param inline-unit-growth=${DAO_SWITCH_INLINE_UNIT_GROWTH}")
endif()

if(DAO_PGO STREQUAL "generate")
    set(DAO_PGO_GEN_FLAGS
        -fprofile-generate=${DAO_PGO_DIR}
        -fprofile-prefix-path=${CMAKE_BINARY_DIR}
        -fno-profile-values
        -fprofile-update=single
        -fprofile-info-section=gcov_info
        -fno-reorder-blocks-and-partition)
    foreach(t DAOGuest DAORuntime dao-renderdk)
        target_compile_options(${t} PRIVATE ${DAO_PGO_GEN_FLAGS})
    endforeach()
    # Instrument dao-boot sources EXCEPT boot/pgo_switch.cpp itself (APPEND preserves -std=gnu++23 on render_deko.cpp).
    get_target_property(DAO_BOOT_SRCS dao-boot SOURCES)
    foreach(src ${DAO_BOOT_SRCS})
        if(NOT src STREQUAL "boot/pgo_switch.cpp")
            set_property(SOURCE ${src} APPEND PROPERTY COMPILE_OPTIONS ${DAO_PGO_GEN_FLAGS})
        endif()
    endforeach()
    set_property(SOURCE boot/pgo_switch.cpp APPEND PROPERTY COMPILE_DEFINITIONS "DAO_PGO_GENERATE=1")
    target_link_libraries(dao-boot PRIVATE gcov)
elseif(DAO_PGO STREQUAL "use")
    set(DAO_PGO_USE_FLAGS
        -fprofile-use=${DAO_PGO_DIR}
        -fprofile-prefix-path=${CMAKE_BINARY_DIR}
        -fprofile-correction
        -fno-profile-values
        -fprofile-partial-training
        -fno-reorder-blocks-and-partition
        -Wno-missing-profile
        -Wno-coverage-mismatch)
    foreach(t ${DAO_OPT_TARGETS})
        target_compile_options(${t} PRIVATE ${DAO_PGO_USE_FLAGS})
    endforeach()
    target_compile_options(DAOGuest PRIVATE
        "SHELL:--param max-inline-insns-auto=${DAO_SWITCH_INLINE_AUTO}"
        "SHELL:--param inline-unit-growth=${DAO_SWITCH_INLINE_UNIT_GROWTH}")
    if(DAO_SWITCH_LTO)
        target_link_options(dao-boot PRIVATE ${DAO_PGO_USE_FLAGS})
    endif()
elseif(NOT DAO_PGO STREQUAL "OFF")
    message(FATAL_ERROR "DAO_PGO must be OFF, generate, or use (got '${DAO_PGO}')")
endif()

target_compile_definitions(dao-boot PRIVATE "DAO_SD_LOG_DEFAULT=$<CONFIG:Debug,Profile>")
if(TARGET dao-memtest)
    target_compile_definitions(dao-memtest PRIVATE "DAO_SD_LOG_DEFAULT=$<CONFIG:Debug,Profile>")
endif()
nx_create_nro(dao-boot NOICON)
