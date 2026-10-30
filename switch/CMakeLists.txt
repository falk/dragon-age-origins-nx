# Switch build of the recompiled game code (Phase 2 of docs/switch-port-plan.md).
# Separate project from the desktop CMakeLists.txt. Configure and build (see switch/README.md):
#   export DEVKITPRO=/opt/devkitpro
#   cmake -S switch -B build-switch/game -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake
#   cmake --build build-switch/game
cmake_minimum_required(VERSION 3.20)
project(DAOSwitch C CXX)

get_filename_component(DAO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(DAO_PPC_DIR ${DAO_ROOT}/ppc CACHE PATH "XenonRecomp output directory")
set(DAO_SIMDE_DIR ${DAO_ROOT}/tools/XenonRecomp/thirdparty/simde)
set(DAO_LIB_DIR ${DAO_ROOT}/DAORecompLib)

file(GLOB DAO_PPC_SOURCES CONFIGURE_DEPENDS
    ${DAO_PPC_DIR}/ppc_recomp.*.cpp
    ${DAO_PPC_DIR}/ppc_func_mapping.cpp)

add_library(DAOGuest STATIC ${DAO_PPC_SOURCES} ${DAO_LIB_DIR}/build_info.cpp)
set_target_properties(DAOGuest PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)

target_include_directories(DAOGuest PUBLIC ${DAO_PPC_DIR} ${DAO_SIMDE_DIR} ${DAO_LIB_DIR})
target_compile_definitions(DAOGuest PRIVATE
    DAO_BUILD_INFO=DaoBuildDisc
    DAO_BUILD_MAPPINGS=PPCFuncMappings)

# Desktop semantics (DAORecompLib/CMakeLists.txt): no strict aliasing, strict FP (no
# contraction, no fast-math), mmio_hook.h forced into the generated code.
target_compile_options(DAOGuest PRIVATE
    -O2
    -fno-strict-aliasing
    -ffp-contract=off
    -fno-fast-math
    -Wno-unused-label
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/gcc_compat.h"
    "SHELL:-include ${DAO_LIB_DIR}/mmio_hook.h")

target_precompile_headers(DAOGuest PRIVATE ${DAO_PPC_DIR}/ppc_recomp_shared.h)

# --- Probe NRO ---------------------------------------------------------------------------
# Links the guest library; every undefined runtime symbol (kernel imports, hooks) gets a
# generated stub that logs and aborts. The probe checks the mapping table and the weak hook
# mechanism, then exits.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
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
# PC address for nxlink stdio on hardware, overriding the netloader's: -DDAO_NXLINK_HOST=10.0.0.83
set(DAO_NXLINK_HOST "" CACHE STRING "PC IP for nxlink stdio")
if(DAO_NXLINK_HOST)
    target_compile_definitions(dao-memtest PRIVATE DAO_NXLINK_HOST="${DAO_NXLINK_HOST}")
endif()
set_target_properties(dao-memtest PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)
target_link_options(dao-memtest PRIVATE -Wl,--gc-sections)
nx_create_nro(dao-memtest NOICON)
