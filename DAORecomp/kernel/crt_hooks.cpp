// The game's C runtime memcpy and memset, run natively.
//
// Both are hand-scheduled PowerPC loops (byte, word and doubleword steps with
// dcbt hints) that the recompiler turns into one guest load and store per
// element, each through the byte-swapping memory macros. A profile of a
// Highever scene (switch/profile_report.py) had the memcpy at the top of the
// render and game threads (7-17% of their time) and the memset at 30% of an
// audio thread. Guest memory is one flat mapping and a copy or fill does not
// care about byte order, so the host's own routines do the same work.
//
// The TU6 addresses: the CRT moved as a block (+0xC9EE0, as restgprlr_14 and
// the memset's entry in config/DAO_tu6.toml show: 0x82A94630, size 0xA0 in
// both builds). The memcpy starts right after the memset in the disc's build
// (0x829CA750 + 0xA0), so in TU6's at 0x82A94630 + 0xA0. That last step is an
// inference: the switch tables show the shift changing again between the CRT and
// 0x829D7468 (+0xC9FA0 there). So each hook checks, once, that the guest code at
// its address starts with the disc routine's first instructions (the image sits
// whole in guest memory, kernel/module.cpp) and runs the recompiled one otherwise.
#include "stdafx.h"
#include "kernel/function.h"
#include "kernel/game_build.h"

#include <atomic>
#include <cstring>

namespace
{
    // The first instructions of each routine, as the disc build has them.
    constexpr uint32_t kMemcpyStart[] = {
        0xF861FFF8, // std r3,-8(r1)
        0x5466077E, // clrlwi r6,r3,29
        0x7C00222C, // dcbt r0,r4
        0x28060000, // cmplwi r6,0
    };
    constexpr uint32_t kMemsetStart[] = {
        0x38050001, // addi r0,r5,1
        0x7C0903A6, // mtctr r0
        0x60660000, // ori r6,r3,0
    };

    // Whether the code at the build's address is the routine (checked on the first call:
    // 0 unknown, 1 yes, 2 no).
    template <size_t N>
    bool IsRoutine(std::atomic<int>& state, const uint8_t* base, dao::kernel::GameAddress address, const uint32_t (&start)[N])
    {
        int known = state.load(std::memory_order_relaxed);
        if (known == 0)
        {
            const uint8_t* code = base + address.Get();
            bool same = true;
            for (size_t i = 0; i < N; ++i)
            {
                uint32_t word;
                std::memcpy(&word, code + i * 4, 4);
                same = same && ByteSwap(word) == start[i];
            }
            known = same ? 1 : 2;
            state.store(known, std::memory_order_relaxed);
            if (!same)
                LOGW("CRT hook: no routine at {:08X}, the recompiled code runs", address.Get());
        }
        return known == 1;
    }

    std::atomic<int> s_memcpyState{ 0 }, s_memsetState{ 0 };
    constexpr dao::kernel::GameAddress kMemcpy{ 0x829CA7F0, 0x82A946D0 };
    constexpr dao::kernel::GameAddress kMemset{ 0x829CA750, 0x82A94630 };

    // memcpy(r3 dest, r4 source, r5 bytes) -> r3. memmove, not memcpy: the
    // guest's copy runs forward word by word, and a caller that overlaps the
    // ranges should not get worse than that.
    void MemcpyHook(PPCContext& ctx, uint8_t* base, PPCFunc* original)
    {
        if (!IsRoutine(s_memcpyState, base, kMemcpy, kMemcpyStart))
            return original(ctx, base);
        const uint32_t bytes = ctx.r5.u32;
        if (bytes)
            std::memmove(base + ctx.r3.u32, base + ctx.r4.u32, bytes);
    }

    // memset(r3 dest, r4 byte, r5 bytes) -> r3.
    void MemsetHook(PPCContext& ctx, uint8_t* base, PPCFunc* original)
    {
        if (!IsRoutine(s_memsetState, base, kMemset, kMemsetStart))
            return original(ctx, base);
        const uint32_t bytes = ctx.r5.u32;
        if (bytes)
            std::memset(base + ctx.r3.u32, int(ctx.r4.u8), bytes);
    }
}

GAME_HOOK(sub_829CA7F0, tu6_sub_82A946D0, MemcpyHook)
GAME_HOOK(sub_829CA750, tu6_sub_82A94630, MemsetHook)
