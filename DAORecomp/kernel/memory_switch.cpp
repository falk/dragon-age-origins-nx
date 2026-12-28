// Guest memory on Horizon. Only built for the Switch.
//
// Horizon charges every mapping against LimitableResource_Memory, so physical memory (three
// views of the same 512 MB) must not be mapped into all views up front: 472 MB of memory became
// 1782 MB of mappings in xbox360-nx. Physical memory is therefore backed in 4 MB chunks and a
// chunk is mapped into a view only when that view first touches it: the access faults and the
// handler (memory_switch_exc.cpp) calls FaultIn and retries. The virtual heaps have one view
// each, so their chunks are mapped when committed (mapped bytes == backing bytes).
//
// Horizon has no sparse memory (about 3.2 GB of RAM, a 4 GB window can't be committed) and
// won't change permissions on window mappings. So the window is reserved address space
// (virtmemAddReservation) and chunks are mapped into it as above. Chunks are never unmapped
// while running (decommit stays bookkeeping; PageHeap zeroes on recommit).
//
// The commit dance (the same sequence as rexglue-sdk-nx src/core/guest_memory_switch.cpp,
// BSD-3; see memory_switch_nx.h for the helper that holds the copied part):
//   memalign backing -> virtmemFindCodeMemory -> svcMapProcessCodeMemory -> RW permission ->
//   svcMapProcessMemory into each view. The heap pointer of the backing is unusable afterwards.
//
// Ryubing doesn't deliver data aborts to the process (it stops the emulator), so by default
// all three views of a physical chunk are mapped when the chunk is backed (eager). That costs
// page tables, not memory: on hardware the resource limit didn't move with 1.5 GB of views.
// SetLazyViews(true) restores the mapping-on-first-touch path above (passes on hardware).
//
// Chunks: 64 KB virtual, 4 MB physical. A run of absent virtual chunks in one request shares
// one backing and one mapping (fewer syscalls, same granularity). Each physical chunk has its
// own backing, mapped (per view, on first touch) at A+p, C+p and E+p-0x1000 (chunk 0's E
// mapping starts at offset 0x1000), so the three views are the same memory. Read-only
// protection requests stay read-write; PageHeap protection is bookkeeping only.
#ifdef __SWITCH__
#include "stdafx.h"
#include "memory.h"
#include "memory_switch.h"
#include "memory_switch_nx.h"

namespace dao::kernel::sw
{
    namespace
    {
        constexpr uint64_t kPhysicalViewBase = 0xA0000000ull;
        constexpr uint64_t kPhysicalSize = 0x20000000ull;
        constexpr size_t kVirtualChunks = kPhysicalViewBase / kVirtualChunk;
        constexpr size_t kPhysicalChunks = kPhysicalSize / kPhysicalChunk;

        struct Mapping
        {
            uint64_t guest;
            uint64_t offset;   // into the segment
            uint64_t length;
        };

        struct Segment
        {
            nx::CodeBacking backing;
            std::vector<Mapping> maps;
        };

        struct State
        {
            std::mutex mutex;
            uint8_t* base = nullptr;
            nx::Reservation reservation;
            std::vector<Segment> segments;
            std::unique_ptr<std::atomic<uint8_t>[]> present;   // virtual chunks then physical chunks
            std::unique_ptr<std::atomic<uint8_t>[]> viewMask;  // physical chunk -> views mapped (bit 0 A, 1 C, 2 E), kBacked
            size_t physSegment[kPhysicalChunks] = {};
            Stats stats{};
            bool lazyViews = false;
        };

        State s;

        std::atomic<uint8_t>& Present(size_t index) { return s.present[index]; }

        constexpr uint8_t kBacked = 1u << 3;  // viewMask: the physical chunk has its backing

        void UnmapSegment(Segment& seg)
        {
            for (const Mapping& m : seg.maps)
            {
                if (nx::UnmapView(s.base + m.guest, seg.backing.alias + m.offset, m.length))
                {
                    s.stats.mappings--;
                    s.stats.mappedBytes -= m.length;
                }
            }
            seg.maps.clear();
            s.stats.backingBytes -= seg.backing.length;
            nx::FreeBacking(seg.backing);
        }

        bool MapInto(Segment& seg, uint64_t guest, uint64_t offset, uint64_t length)
        {
            if (!nx::MapView(s.base + guest, seg.backing.alias + offset, length, s.stats.lastResult))
                return false;
            seg.maps.push_back({ guest, offset, length });
            s.stats.mappings++;
            s.stats.mapCalls++;
            s.stats.mappedBytes += length;
            return true;
        }

        // A run of absent virtual chunks [first, first + count).
        bool CommitVirtualRun(size_t first, size_t count)
        {
            const uint64_t guest = uint64_t(first) * kVirtualChunk;
            const uint64_t length = uint64_t(count) * kVirtualChunk;
            s.segments.emplace_back();
            Segment& seg = s.segments.back();
            if (!nx::AllocBacking(seg.backing, length, (guest & 0x1FFFFF) == 0 && length >= 0x200000, s.stats.lastResult))
            {
                s.segments.pop_back();
                return false;
            }
            s.stats.backingBytes += length;
            if (!MapInto(seg, guest, 0, length))
            {
                UnmapSegment(seg);
                s.segments.pop_back();
                return false;
            }
            s.stats.segments++;
            for (size_t i = first; i < first + count; i++)
                Present(i).store(1, std::memory_order_release);
            s.stats.virtualChunks += uint32_t(count);
            return true;
        }

        // Backing only (CommitPhysical maps the views, or FaultIn on first touch when lazy).
        bool CommitPhysicalChunk(size_t chunk)
        {
            if (s.viewMask[chunk].load() & kBacked)
                return true;
            s.segments.emplace_back();
            Segment& seg = s.segments.back();
            if (!nx::AllocBacking(seg.backing, kPhysicalChunk, true, s.stats.lastResult))
            {
                s.segments.pop_back();
                return false;
            }
            s.physSegment[chunk] = s.segments.size() - 1;
            s.stats.backingBytes += kPhysicalChunk;
            s.stats.physicalBackingBytes += kPhysicalChunk;
            s.stats.segments++;
            s.viewMask[chunk].fetch_or(kBacked);
            s.stats.physicalChunks++;
            return true;
        }

        bool MapPhysicalView(size_t chunk, unsigned view);

        // Backing and, unless the views are lazy, all three views; present (the lock-free check) only then.
        bool CommitPhysical(size_t chunk)
        {
            if (!CommitPhysicalChunk(chunk))
                return false;
            if (!s.lazyViews)
                for (unsigned view = 0; view < 3; view++)
                    if (!(s.viewMask[chunk].load() & (1u << view)) && !MapPhysicalView(chunk, view))
                        return false;
            Present(kVirtualChunks + chunk).store(1, std::memory_order_release);
            return true;
        }

        bool MapPhysicalView(size_t chunk, unsigned view)
        {
            Segment& seg = s.segments[s.physSegment[chunk]];
            const uint64_t p = uint64_t(chunk) * kPhysicalChunk;
            bool ok;
            if (view != 2)
                ok = MapInto(seg, (view == 0 ? 0xA0000000ull : 0xC0000000ull) + p, 0, kPhysicalChunk);
            else if (chunk == 0)   // E+x is physical x+0x1000: chunk 0's view starts one page in
                ok = MapInto(seg, 0xE0000000ull, 0x1000, kPhysicalChunk - 0x1000);
            else
                ok = MapInto(seg, 0xE0000000ull + p - 0x1000, 0, kPhysicalChunk);
            if (ok)
                s.viewMask[chunk].fetch_or(uint8_t(1u << view));
            return ok;
        }
    }

    uint8_t* Init()
    {
        if (s.base)
            return s.base;
        s.stats = Stats{};
        if (!nx::ReserveWindow(s.reservation, PPC_MEMORY_SIZE))
        {
            LOGE("Failed to reserve the {:X}-byte guest window", uint64_t(PPC_MEMORY_SIZE));
            return nullptr;
        }
        s.present.reset(new std::atomic<uint8_t>[kVirtualChunks + kPhysicalChunks]());
        s.viewMask.reset(new std::atomic<uint8_t>[kPhysicalChunks]());
        s.base = s.reservation.base;
        return s.base;
    }

    void Shutdown()
    {
        std::lock_guard lock(s.mutex);
        if (!s.base)
            return;
        LOGI("Guest memory shutdown: {} segments, {} mappings, {} KB mapped", s.stats.segments, s.stats.mappings,
            s.stats.mappedBytes / 1024);
        for (Segment& seg : s.segments)
            UnmapSegment(seg);
        s.segments.clear();
        s.present.reset();
        s.viewMask.reset();
        nx::ReleaseWindow(s.reservation);
        s.base = nullptr;
        s.stats.segments = s.stats.virtualChunks = s.stats.physicalChunks = 0;
        s.stats.physicalBackingBytes = 0;
    }

    bool Commit(uint32_t guest, uint32_t size)
    {
        if (!size)
            return true;
        const uint64_t end = uint64_t(guest) + size;
        size_t first, last, offset;   // chunk indices, [first, last]
        bool physical = guest >= kPhysicalViewBase;
        if (physical)
        {
            // Any view: A and C are physical x, E is physical x + 0x1000.
            const uint64_t from = (guest >= 0xE0000000u ? guest - 0xE0000000ull + 0x1000 : guest & 0x1FFFFFFFull);
            const uint64_t to = from + size - 1;
            if (to >= kPhysicalSize || end > 0x100000000ull)
                return false;
            first = size_t(from / kPhysicalChunk);
            last = size_t(to / kPhysicalChunk);
            offset = kVirtualChunks;
        }
        else
        {
            if (end > kPhysicalViewBase)
                return false;
            first = guest / kVirtualChunk;
            last = size_t((end - 1) / kVirtualChunk);
            offset = 0;
        }

        // Fast path, no lock: everything already present.
        size_t i = first;
        while (i <= last && s.present && Present(offset + i).load(std::memory_order_acquire))
            i++;
        if (i > last)
            return true;

        std::lock_guard lock(s.mutex);
        if (!s.base)
            return false;
        const auto t0 = std::chrono::steady_clock::now();
        bool ok = true;
        for (i = first; ok && i <= last;)
        {
            if (Present(offset + i).load(std::memory_order_relaxed))
            {
                i++;
                continue;
            }
            if (physical)
            {
                ok = CommitPhysical(i);
                i++;
                continue;
            }
            size_t run = 1;
            while (i + run <= last && !Present(i + run).load(std::memory_order_relaxed))
                run++;
            ok = CommitVirtualRun(i, run);
            i += run;
        }
        s.stats.commitMilliseconds +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return ok;
    }

    uint8_t* Base() { return s.base; }

    void SetLazyViews(bool lazy)
    {
        std::lock_guard lock(s.mutex);
        s.lazyViews = lazy;
    }

    bool InWindow(uint64_t host)
    {
        const uint64_t b = reinterpret_cast<uint64_t>(s.base);
        return b && host >= b && host - b < PPC_MEMORY_SIZE;
    }

    bool FaultIn(uint64_t host)
    {
        std::lock_guard lock(s.mutex);
        if (!s.base || !InWindow(host))
            return false;
        const uint64_t guest = host - reinterpret_cast<uint64_t>(s.base);
        if (guest < kPhysicalViewBase)
            return false;   // virtual chunks are mapped when committed: a real fault
        const unsigned view = guest >= 0xE0000000ull ? 2 : guest >= 0xC0000000ull ? 1 : 0;
        const uint64_t p = view == 2 ? guest - 0xE0000000ull + 0x1000 : guest & 0x1FFFFFFFull;
        const size_t chunk = size_t(p / kPhysicalChunk);
        if (chunk >= kPhysicalChunks)
            return false;   // E view past the end of physical memory
        if (!CommitPhysicalChunk(chunk))
            return false;
        s.stats.faultMaps++;
        if (s.viewMask[chunk].load() & (1u << view))
            return true;   // another thread mapped it meanwhile
        return MapPhysicalView(chunk, view);
    }

    Stats GetStats()
    {
        std::lock_guard lock(s.mutex);
        return s.stats;
    }
}
#endif
