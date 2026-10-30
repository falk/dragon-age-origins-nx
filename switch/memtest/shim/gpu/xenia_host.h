#pragma once
// memtest stand-in for DAORecomp/gpu/xenia_host.h (the GPU write-watch is out of scope).
#include <cstdint>
namespace dao::gpu
{
    inline void PrepareGuestWrite(uint32_t, uint32_t) {}
}
