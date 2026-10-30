#pragma once
// Horizon backend of the guest address space (memory_switch.cpp). Nothing is mapped at
// first; memory is backed and mapped into the window when PageHeap commits it.
// Design: docs/switch-port-plan.md Phase 3, and the comment at the top of memory_switch.cpp.
#ifdef __SWITCH__
#include <cstddef>
#include <cstdint>

namespace dao::kernel::sw
{
    constexpr uint32_t kVirtualChunk = 0x10000;    // 64 KB: virtual heaps, kernel area, image
    constexpr uint32_t kPhysicalChunk = 0x400000;  // 4 MB: physical memory (three views)

    // Reserves the window (PPC_MEMORY_SIZE of address space, nothing mapped). Null on failure.
    uint8_t* Init();

    // Unmaps everything, frees every backing, removes the reservation. Init may be called again.
    void Shutdown();

    // Makes [guest, guest + size) readable and writable: every chunk covering it gets a zeroed
    // backing. Virtual chunks are mapped at once; physical chunks are mapped per view on first
    // touch. Chunks stay until Shutdown (decommit is bookkeeping). Addresses >= 0xA0000000 are
    // physical memory (any of the three views). False when out of memory.
    bool Commit(uint32_t guest, uint32_t size);

    // Physical views: false (default) maps A, C and E when a chunk is backed; true maps each
    // view on its first touch through the exception handler (hardware only: Ryubing doesn't
    // deliver data aborts). Set before Init's first physical commit.
    void SetLazyViews(bool lazy);

    // Exception handler side (memory_switch_exc.cpp): a data abort at a window address. Backs the
    // physical chunk if needed and maps it into the view that was touched. True = retry the access.
    bool InWindow(uint64_t host);
    bool FaultIn(uint64_t host);
    uint8_t* Base();

    struct Stats
    {
        uint32_t virtualChunks;      // 64 KB chunks present
        uint32_t physicalChunks;     // 4 MB chunks present
        uint32_t segments;           // backings (a run of absent virtual chunks shares one)
        uint32_t mappings;           // live svcMapProcessMemory mappings
        uint64_t mappedBytes;        // bytes mapped, counting each view
        uint64_t backingBytes;       // bytes of backing
        uint64_t physicalBackingBytes;
        uint64_t mapCalls;           // total svcMapProcessMemory calls since Init
        double commitMilliseconds;   // time inside slow-path Commit since Init
        uint32_t faultMaps;          // view mappings made by FaultIn (first touch of a view)
        uint32_t lastResult;
    };
    Stats GetStats();
}
#endif
