#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
// Phase 3a memtest: DAO's guest memory (kernel/memory.cpp) on its Horizon backend
// (kernel/memory_switch.cpp), checked in one NRO. See switch/README.md.
#include "stdafx.h"
#include <switch.h>
#include <arm_neon.h>

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "kernel/memory.h"
#include "kernel/memory_switch.h"

using namespace dao::kernel;

namespace
{
    int g_pass, g_fail;
    bool g_lazy;   // physical views mapped on first touch (hardware only)
    FILE* g_log; // sdmc:/switch/dao-memtest.log, kept if the run crashes

    void Line(const char* format, ...)
    {
        char text[300];
        va_list args;
        va_start(args, format);
        vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        printf("%s\n", text);
        fflush(stdout);
        consoleUpdate(nullptr);
        svcOutputDebugString(text, strlen(text));
        if (g_log) { fprintf(g_log, "%s\n", text); fflush(g_log); }
    }

    void Check(const char* name, bool ok)
    {
        (ok ? g_pass : g_fail)++;
        Line("memtest: %s %s", ok ? "PASS" : "FAIL", name);
    }

    // LimitableResource_Memory: the process's current/limit as Horizon accounts mappings.
    struct Limit { uint64_t cur = 0, max = 0; };
    Limit ReadLimit()
    {
        Limit l;
        Handle h = INVALID_HANDLE;
        u64 raw = 0;
        if (R_SUCCEEDED(svcGetInfo(&raw, InfoType_ResourceLimit, INVALID_HANDLE, 0)))
        {
            h = Handle(raw);
            s64 cur = 0, max = 0;
            if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&cur, h, LimitableResource_Memory)))
                l.cur = uint64_t(cur);
            if (R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, h, LimitableResource_Memory)))
                l.max = uint64_t(max);
        }
        return l;
    }

    void Report(const char* phase)
    {
        const Limit l = ReadLimit();
        const sw::Stats st = sw::GetStats();
        Line("memtest: [%s] limit memory cur=%llu MB max=%llu MB | vchunks=%u pchunks=%u segs=%u maps=%u "
             "mapped=%llu KB backing=%llu KB phys-backing=%llu KB mapCalls=%llu faultMaps=%u commit=%.1f ms",
            phase, (unsigned long long)(l.cur >> 20), (unsigned long long)(l.max >> 20), st.virtualChunks,
            st.physicalChunks, st.segments, st.mappings, (unsigned long long)(st.mappedBytes >> 10),
            (unsigned long long)(st.backingBytes >> 10), (unsigned long long)(st.physicalBackingBytes >> 10),
            (unsigned long long)st.mapCalls, st.faultMaps, st.commitMilliseconds);
    }

    // Guest memory is big-endian but the tests only compare raw host words.
    uint64_t Rd(uint32_t guest) { return *reinterpret_cast<volatile uint64_t*>(g_memory.base + guest); }
    void Wr(uint32_t guest, uint64_t v) { *reinterpret_cast<volatile uint64_t*>(g_memory.base + guest) = v; }

    constexpr uint32_t RW = 0x04;   // X_PAGE_READWRITE
    uint32_t View(unsigned v, uint32_t phys)
    {
        return v == 0 ? 0xA0000000u + phys : v == 1 ? 0xC0000000u + phys : 0xE0000000u + phys - 0x1000;
    }

    bool Zero(uint32_t guest, uint32_t size)
    {
        for (uint32_t i = 0; i < size; i += 8)
            if (Rd(guest + i))
                return false;
        return true;
    }

    // ---------------------------------------------------------------- views
    void TestViews()
    {
        PageHeap& phys = PhysicalHeap();
        // Straddles the 4 MB boundary between physical chunks 0 and 1 (and the E view's
        // one-page offset at the start of chunk 0).
        const uint32_t p = 0x3FF000;
        bool ok = phys.AllocFixed(p, 0x2000, true, RW);
        Check("physical AllocFixed across the chunk 0/1 boundary", ok);
        bool all = true;
        for (unsigned w = 0; w < 3; w++)          // write via view w, read via the other two
            for (unsigned r = 0; r < 3; r++)
            {
                if (r == w)
                    continue;
                for (uint32_t off : { 0x0u, 0xFF8u, 0x1000u, 0x1FF8u })
                {
                    const uint64_t v = 0x1122334455667788ull * (w + 1) + off + r;
                    Wr(View(w, p + off), v);
                    all = all && Rd(View(r, p + off)) == v;
                }
            }
        Check("A/C/E view coherence across the chunk boundary (all 6 directions)", all);

        // Chunk 0 and the E offset: physical 0x1000 is E+0, so E+0 aliases A+0x1000.
        ok = phys.AllocFixed(0x1000, 0x2000, true, RW);
        Wr(0xA0000000u + 0x1000, 0xAAAA5555AAAA5555ull);
        Wr(0xA0000000u + 0x2FF8, 0x0123456789ABCDEFull);
        Check("E view offset in chunk 0 (E+0 is physical 0x1000)",
            ok && Rd(0xE0000000u) == 0xAAAA5555AAAA5555ull && Rd(0xE0000000u + 0x1FF8) == 0x0123456789ABCDEFull);

        // PhysicalAlloc through the existing API (64 KB pages -> A view address).
        const uint32_t a = PhysicalAlloc(0x500000, 0x10000, 0x10000, RW, 0, 0x1FFFFFFF);
        ok = a >= 0xA0000000u && a < 0xC0000000u;
        const uint32_t pp = PhysicalAddressOf(a);
        Wr(a + 0x4FFFF8, 0xDEADBEEFCAFEF00Dull);
        Check("PhysicalAlloc / write / read via C view",
            ok && Rd(0xC0000000u + pp + 0x4FFFF8) == 0xDEADBEEFCAFEF00Dull);
        Check("PhysicalFree", PhysicalFree(a));
        ok = phys.AllocFixed(pp, 0x500000, true, RW);
        Check("physical realloc of the same range reads zero", ok && Zero(a, 0x500000) && Zero(a + 0, 0x1000));
        PhysicalFree(a);
        phys.Release(p);
        phys.Release(0x1000);
    }

    // ---------------------------------------------------------------- heaps
    void TestHeap(PageHeap& heap, const char* name, uint32_t size, uint32_t align)
    {
        const uint32_t a = heap.Alloc(size, align, true, RW, false);
        char label[96];
        snprintf(label, sizeof(label), "%s alloc", name);
        Check(label, a != 0);
        if (!a)
            return;
        // Cross a 64 KB chunk boundary on purpose.
        const uint32_t boundary = (a + 0x10000) & ~0xFFFFu;
        Wr(boundary - 8, 0x1111222233334444ull);
        Wr(boundary, 0x5555666677778888ull);
        Wr(a + size - 8, 0x9999AAAABBBBCCCCull);
        bool ok = Rd(boundary - 8) == 0x1111222233334444ull && Rd(boundary) == 0x5555666677778888ull
            && Rd(a + size - 8) == 0x9999AAAABBBBCCCCull;
        snprintf(label, sizeof(label), "%s write/read across a 64 KB chunk boundary", name);
        Check(label, ok);
        for (uint32_t i = 0; i < size; i += 0x1000)
            Wr(a + i, ~0ull);
        ok = heap.Release(a);
        const bool again = heap.AllocFixed(a, size, true, RW);
        snprintf(label, sizeof(label), "%s release + realloc reads zero", name);
        Check(label, ok && again && Zero(a, size));
        heap.Release(a);
    }

    // ---------------------------------------------------------------- function table
    bool g_hostCalled;
    void HostFunc(PPCContext& ctx, uint8_t*)
    {
        g_hostCalled = true;
        ctx.r3.u64 = 0x1234;
    }

    void TestFunctionTable()
    {
        const uint32_t addr = g_build.info.codeBase + 0x1000;
        PPCFunc* before = g_memory.FindFunction(addr);
        g_memory.InsertFunction(addr, HostFunc);
        PPCContext ctx{};
        g_memory.Call(addr, ctx);
        Check("InsertFunction / FindFunction / Call a host function",
            g_memory.FindFunction(addr) == HostFunc && g_hostCalled && ctx.r3.u64 == 0x1234);
        g_memory.InsertFunction(addr, before);
        Check("FindFunction outside the code range is null", g_memory.FindFunction(0x1000) == nullptr);

        // A real generated function through the table. sub_829D4038 saves r28-r31, reads
        // [r12-60] and (nonzero) skips its call, then restores; no other function runs.
        PPCFunc* real = g_memory.FindFunction(0x829D4038);
        Check("table holds sub_829D4038 from the mappings", real != nullptr);
        if (!real)
            return;
        const uint32_t stack = VirtualHeap64K().Alloc(0x10000, 0x10000, true, RW, false);
        PPCContext c{};
        c.r1.u64 = stack + 0x8000;
        c.r12.u64 = stack + 0x9000;
        c.r28.u64 = 0x2800000028ull; c.r29.u64 = 0x2900000029ull;
        c.r30.u64 = 0x3000000030ull; c.r31.u64 = 0x3100000031ull;
        c.lr = 0x82000004;
        *reinterpret_cast<uint32_t*>(g_memory.base + stack + 0x9000 - 60) = __builtin_bswap32(1);
        g_memory.Call(0x829D4038, c);
        const bool saved = __builtin_bswap64(*reinterpret_cast<uint64_t*>(g_memory.base + stack + 0x8000 - 8))
            == 0x3100000031ull;
        Check("real sub_829D4038 via the table (regs restored, stack save visible in memory)",
            c.r1.u64 == stack + 0x8000 && c.r28.u64 == 0x2800000028ull && c.r29.u64 == 0x2900000029ull
            && c.r30.u64 == 0x3000000030ull && c.r31.u64 == 0x3100000031ull && c.lr == 0x82000004 && saved);
        VirtualHeap64K().Release(stack);
    }

    // ---------------------------------------------------------------- two threads
    void TestCrossThread()
    {
        const uint32_t p = 0x7FF000;   // chunk 1/2 boundary
        PhysicalHeap().AllocFixed(p, 0x2000, true, RW);
        std::mutex m;
        std::condition_variable cv;
        int turn = 0;   // 0: writer, 1: reader
        constexpr int kRounds = 2000;
        std::atomic<int> bad{0};
        std::thread writer([&] {
            for (int i = 0; i < kRounds; i++)
            {
                std::unique_lock lock(m);
                cv.wait(lock, [&] { return turn == 0; });
                Wr(View(0, p + 0xFF8), 0xC0DE000000000000ull + i);   // via A
                Wr(View(0, p + 0x1000), 0xD00D000000000000ull + i);
                turn = 1;
                cv.notify_all();
                cv.wait(lock, [&] { return turn == 0; });
                if (Rd(View(0, p + 0x800)) != 0xBEEF000000000000ull + i)   // reader wrote via E
                    bad++;
            }
        });
        std::thread reader([&] {
            for (int i = 0; i < kRounds; i++)
            {
                std::unique_lock lock(m);
                cv.wait(lock, [&] { return turn == 1; });
                if (Rd(View(2, p + 0xFF8)) != 0xC0DE000000000000ull + i      // via E
                    || Rd(View(1, p + 0x1000)) != 0xD00D000000000000ull + i) // via C
                    bad++;
                Wr(View(2, p + 0x800), 0xBEEF000000000000ull + i);
                turn = 0;
                cv.notify_all();
            }
        });
        writer.join();
        reader.join();
        Check("two threads, different views, mutex handshake (2000 rounds)", bad == 0);
        PhysicalHeap().Release(p);
    }

    // ---------------------------------------------------------------- fault storm
    // 8 threads first-touch different chunks through different views at once. Each keeps live
    // register/NEON state across every faulting access and checks it afterwards.
    void TestFaultStorm(bool quiet)
    {
        constexpr unsigned kThreads = 8, kChunks = 32;   // 128 MB physical, 3 views each: 384 MB
        const uint32_t a = PhysicalAlloc(kChunks * 0x400000, 0x400000, 0x10000, RW, 0, 0x1FFFFFFF);
        const uint32_t base = PhysicalAddressOf(a);
        std::atomic<unsigned> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> bad{0};
        std::vector<std::thread> threads;
        const sw::Stats before = sw::GetStats();
        for (unsigned t = 0; t < kThreads; t++)
            threads.emplace_back([&, t] {
                uint64_t x[6];
                for (unsigned i = 0; i < 6; i++)
                    x[i] = 0x9E3779B97F4A7C15ull * (t * 7 + i + 1);
                double d = 1.5 + t;
                float32x4_t v = vdupq_n_f32(float(t) + 0.25f);
                uint64_t e0[6]; double ed = d; float32x4_t ev = v;
                std::memcpy(e0, x, sizeof(x));
                ready++;
                while (!go.load())
                    std::this_thread::yield();   // Horizon doesn't preempt equal priorities
                for (unsigned k = 0; k < 3 * kChunks / kThreads; k++)
                {
                    // chunk c, view u: every (chunk, view) pair belongs to one thread
                    const unsigned n = k * kThreads + t;
                    const unsigned c = n % kChunks, u = (n / kChunks + t) % 3;
                    const uint32_t off = base + c * 0x400000 + (t * 3 + u + 1) * 0x1000;
                    const uint32_t g = View(u, off);
                    const uint64_t val = (uint64_t(c) << 32) | (u << 8) | t;
                    Wr(g, val);   // the fault
                    for (unsigned i = 0; i < 6; i++)
                    {
                        x[i] = x[i] * 6364136223846793005ull + val;
                        e0[i] = e0[i] * 6364136223846793005ull + val;
                    }
                    d = d * 1.0001 + 0.5; ed = ed * 1.0001 + 0.5;
                    v = vaddq_f32(vmulq_n_f32(v, 1.001f), vdupq_n_f32(0.125f));
                    ev = vaddq_f32(vmulq_n_f32(ev, 1.001f), vdupq_n_f32(0.125f));
                    if (Rd(g) != val)
                        bad++;
                }
                bool same = d == ed && std::memcmp(x, e0, sizeof(x)) == 0
                    && vminvq_u32(vceqq_f32(v, ev)) == 0xFFFFFFFFu;
                if (!same)
                    bad++;
            });
        while (ready.load() < kThreads)
            std::this_thread::yield();   // Horizon doesn't preempt equal priorities
        go = true;
        for (auto& th : threads)
            th.join();
        // Coherence: everything written through one view is visible through A.
        bool coherent = true;
        for (unsigned t = 0; t < kThreads; t++)
            for (unsigned k = 0; k < 3 * kChunks / kThreads; k++)
            {
                const unsigned n = k * kThreads + t;
                const unsigned c = n % kChunks, u = (n / kChunks + t) % 3;
                const uint64_t val = (uint64_t(c) << 32) | (u << 8) | t;
                coherent = coherent && Rd(View(0, base + c * 0x400000 + (t * 3 + u + 1) * 0x1000)) == val;
            }
        const sw::Stats after = sw::GetStats();
        if (!quiet)
            Line("memtest: storm: %u fault maps, %u mappings", after.faultMaps - before.faultMaps, after.mappings - before.mappings);
        Check("8-thread fault storm: own registers/NEON intact", bad == 0);
        Check("8-thread fault storm: data coherent through A", coherent);
        PhysicalFree(a);
    }

    // ---------------------------------------------------------------- 512 MB through one view
    void TestFullPhysical()
    {
        const Limit l0 = ReadLimit();
        const sw::Stats s0 = sw::GetStats();
        const bool ok = PhysicalHeap().AllocFixed(0, 0x1FFF0000, true, RW);   // all but the guard 64 KB
        Check("commit all physical memory (0x1FFF0000 bytes)", ok);
        Report("512MB committed, none touched");
        bool good = true;
        for (uint32_t p = 0; p < 0x1FFF0000; p += 0x10000)
            Wr(0xA0000000u + p, p ^ 0x5A5A5A5A5A5A5A5Aull);
        for (uint32_t p = 0; p < 0x1FFF0000; p += 0x10000)
            good = good && Rd(0xA0000000u + p) == (p ^ 0x5A5A5A5A5A5A5A5Aull);
        Check("touch all of it through the A view only", good);
        const Limit l1 = ReadLimit();
        const sw::Stats s1 = sw::GetStats();
        Report("512MB touched via A");
        const uint64_t mappedDelta = s1.mappedBytes - s0.mappedBytes;
        Line("memtest: full-physical: mapped delta %llu MB, backing delta %llu MB, resource-limit delta %lld MB",
            (unsigned long long)(mappedDelta >> 20), (unsigned long long)((s1.backingBytes - s0.backingBytes) >> 20),
            (long long)((int64_t(l1.cur) - int64_t(l0.cur)) >> 20));
        // Chunks backed earlier (the storm) stay backed, so the delta is below 512 MB. Lazy:
        // touching through A alone maps each new chunk once (mapped delta == backing delta).
        // Eager: three views per new chunk.
        const uint64_t backingDelta = s1.backingBytes - s0.backingBytes;
        Check(g_lazy ? "A-only touch maps one view per chunk, all 512 MB backed"
                     : "every new chunk mapped in all three views, all 512 MB backed",
            mappedDelta == (g_lazy ? backingDelta : backingDelta * 3) && s1.physicalBackingBytes == 0x20000000);
        // Now a second view over part of it: only that part is mapped again.
        for (uint32_t p = 0; p < 0x2000000; p += 0x10000)
            good = good && Rd(0xC0000000u + p) == (p ^ 0x5A5A5A5A5A5A5A5Aull);
        Check("C view of the first 32 MB reads the same data", good);
        Report("32 MB also touched via C");
    }

    bool RunOnce(int iteration, bool full)
    {
        Line("memtest: ==== iteration %d (%s views): Init ====", iteration, g_lazy ? "lazy" : "eager");
        sw::SetLazyViews(g_lazy);
        const Limit l0 = ReadLimit();
        const auto t0 = std::chrono::steady_clock::now();
        if (!g_memory.Init())
        {
            Check("GuestMemory::Init", false);
            return false;
        }
        const double initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        Line("memtest: Init took %.1f ms", initMs);
        Check("GuestMemory::Init", true);
        Report("after Init (image + function table)");
        TestViews();
        Report("views");
        TestHeap(VirtualHeap4K(), "4K heap", 0x30000, 0x1000);
        TestHeap(VirtualHeap64K(), "64K heap", 0x50000, 0x10000);
        Report("heaps");
        TestFunctionTable();
        TestCrossThread();
        Report("threads");
        TestFaultStorm(false);
        Report("storm");
        if (full)
            TestFullPhysical();
        const sw::Stats peak = sw::GetStats();
        const auto t1 = std::chrono::steady_clock::now();
        g_memory.Shutdown();
        const double shutMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
        const sw::Stats after = sw::GetStats();
        const Limit l1 = ReadLimit();
        Line("memtest: Shutdown took %.1f ms (peak mappings=%u mapped=%llu KB backing=%llu KB)", shutMs, peak.mappings,
            (unsigned long long)(peak.mappedBytes >> 10), (unsigned long long)(peak.backingBytes >> 10));
        Report("after Shutdown");
        Check("Shutdown: mapping count back to 0",
            after.mappings == 0 && after.mappedBytes == 0 && after.backingBytes == 0 && after.segments == 0);
        Check("Shutdown: resource-limit memory back to within 8 MB of the start",
            l1.cur <= l0.cur + (8u << 20));
        return true;
    }
}

int main(int argc, char** argv)
{
    consoleInit(nullptr);
    // On screen before the network: nxlinkStdio blocks until the PC answers or the connect
    // times out (a firewall dropping TCP 28771 looks like a hang).
    printf("memtest: connecting to nxlink host...\n");
    consoleUpdate(nullptr);
    // stdout to the PC when started with nxlink -s (nxlink passes its host address).
    const bool net = R_SUCCEEDED(socketInitializeDefault());
#ifdef DAO_NXLINK_HOST
    // The PC's IP from the build wins over the netloader's (as kisak-switch-v2 does).
    if (net)
        inet_pton(AF_INET, DAO_NXLINK_HOST, &__nxlink_host);
#endif
    const int nxlink = net ? nxlinkStdio() : -1;
    const bool sdLog = argc > 1 && strncmp(argv[1], "DAO_SD_LOG=", 11) == 0
        ? strcmp(argv[1], "DAO_SD_LOG=1") == 0 : DAO_SD_LOG_DEFAULT;
    if (sdLog)
        g_log = fopen("sdmc:/switch/dao-memtest.log", "w");
    Line("memtest: start; env process handle=%08X", (unsigned)envGetOwnProcessHandle());
    {
        void* heap = aligned_alloc(0x1000, 0x1000);
        virtmemLock();
        void* alias = virtmemFindCodeMemory(0x1000, 0x1000);
        virtmemUnlock();
        for (Handle h : { Handle(0x8000), Handle(CUR_PROCESS_HANDLE), Handle(envGetOwnProcessHandle()) })
        {
            const Result rc = svcMapProcessCodeMemory(h, (u64)alias, (u64)heap, 0x1000);
            Line("memtest: probe MapProcessCodeMemory(handle %X) = %08X", (unsigned)h, (unsigned)rc);
            if (R_SUCCEEDED(rc)) { svcUnmapProcessCodeMemory(h, (u64)alias, (u64)heap, 0x1000); break; }
        }
    }
    Report("start");
    // Eager views everywhere; lazy ones also under hbloader (hardware: Ryubing has no
    // process handle in the environment and doesn't deliver data aborts).
    for (const bool lazy : { false, true })
    {
        if (lazy && envGetOwnProcessHandle() == INVALID_HANDLE)
            break;
        g_lazy = lazy;
        for (int i = 0; i < 3; i++)
            if (!RunOnce(i, i == 0))
                break;
        for (int i = 0; i < 5; i++)
        {
            // Extra cycles of the storm alone: new Init each time, so lazy first touches fault again.
            sw::SetLazyViews(lazy);
            g_memory.Init();
            TestFaultStorm(true);
            g_memory.Shutdown();
        }
    }
    Line("memtest: SUMMARY pass=%d fail=%d %s", g_pass, g_fail, g_fail == 0 ? "ALL PASS" : "FAILED");
    Line("Clean exit");
    if (nxlink < 0)
    {
        // On the console only: keep the result on screen until + is pressed.
        Line("Press + to exit");
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        PadState pad;
        padInitializeDefault(&pad);
        while (appletMainLoop())
        {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
                break;
            svcSleepThread(16'000'000);
        }
    }
    if (g_log) fclose(g_log);
    if (nxlink >= 0) close(nxlink);
    if (net) socketExit();
    consoleExit(nullptr);
    return g_fail == 0 ? 0 : 1;
}
