// CPU sampling profiler for the console and Ryubing (DAO_PROFILE=<seconds>[,<delay seconds>]).
//
// Horizon has no perf, so the process samples itself: a high-priority thread pauses one registered
// thread at a time (svcSetThreadActivity), reads its pc, lr and frame-pointer chain
// (svcGetThreadContext3), and lets it run again, about every millisecond, round-robin over the
// threads. Threads register when they name themselves (SetThreadDescription, platform.h).
// After <delay> seconds (default 60: past the loads) it samples for <seconds>, then writes
// userdata/profile.bin; switch/profile_report.py turns it into functions with the ELF's symbols.
//
// The approach follows rexglue-sdk-nx's src/ui/switch_perf.cpp (BSD-3-Clause, Copyright the
// rexglue-sdk contributors). As there: while a thread is paused, only system calls are made (no
// locks, no allocation, no stdio), since the paused thread might hold the lock; a thread that can't
// be paused is left alone.
//
// File: "DAOPROF1", u32 thread count, u32 sample count, then per thread a 32-byte name, then per
// sample: u8 thread, u8 in a system call, u16 0, u32 0, u64 pc, u64 lr, u64 frames[kFrames]
// (return addresses), all as offsets into the image (ELF addresses).
#include "stdafx.h"

#include <switch.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace
{
    constexpr size_t kMaxThreads = 48;
    constexpr size_t kFrames = 6;
    constexpr uint64_t kIntervalNs = 1'000'000;

    struct Sample
    {
        uint8_t thread;
        uint8_t inSvc;
        uint16_t pad0;
        uint32_t pad1;
        uint64_t pc;
        uint64_t lr;
        uint64_t frames[kFrames];
    };

    struct Slot
    {
        std::atomic<Handle> handle{ 0 };
        char name[32];
    };

    Slot s_slots[kMaxThreads];
    std::atomic<uint32_t> s_slotCount{ 0 };
    Sample* s_samples = nullptr;
    size_t s_capacity = 0;
    size_t s_count = 0;
    uint64_t s_delayS = 60;
    uint64_t s_durationS = 0;
    std::filesystem::path s_outPath;
    Thread s_thread;

    // The image's load address: the start of the code mapping that holds this function (an NRO's
    // text segment starts at the image base, which is ELF address 0).
    uint64_t TextBase()
    {
        MemoryInfo info{};
        uint32_t page = 0;
        svcQueryMemory(&info, &page, reinterpret_cast<uint64_t>(&TextBase));
        return info.addr;
    }

    // Whether the instruction before pc is an SVC: the thread is waiting in the kernel.
    bool AfterSvc(uint64_t pc, uint64_t textLo, uint64_t textHi)
    {
        if (pc < textLo + 4 || pc >= textHi)
            return false;
        const uint32_t insn = *reinterpret_cast<const uint32_t*>(pc - 4);
        return (insn & 0xFFE0001F) == 0xD4000001;
    }

    void WriteFile(uint32_t threads)
    {
        FILE* f = fopen(s_outPath.string().c_str(), "wb");
        if (!f)
        {
            LOGW("Profiler: can't write {}", s_outPath.string());
            return;
        }
        const uint32_t count = uint32_t(s_count);
        fwrite("DAOPROF1", 8, 1, f);
        fwrite(&threads, 4, 1, f);
        fwrite(&count, 4, 1, f);
        for (uint32_t i = 0; i < threads; ++i)
            fwrite(s_slots[i].name, 32, 1, f);
        fwrite(s_samples, sizeof(Sample), s_count, f);
        fclose(f);
        LOGI("Profiler: {} samples of {} threads written to {}", s_count, threads, s_outPath.string());
    }

    void SamplerMain(void*)
    {
        svcSleepThread(s_delayS * 1'000'000'000ull);
        LOGI("Profiler: sampling {} s", s_durationS);
        // The image's executable range, for the system-call test.
        MemoryInfo info{};
        uint32_t page = 0;
        svcQueryMemory(&info, &page, TextBase());
        const uint64_t textLo = info.addr, textHi = info.addr + info.size;
        const uint64_t base = TextBase();
        const uint64_t end = armGetSystemTick() + armNsToTicks(s_durationS * 1'000'000'000ull);
        size_t next = 0;
        while (armGetSystemTick() < end && s_count < s_capacity)
        {
            svcSleepThread(kIntervalNs);
            const uint32_t threads = s_slotCount.load();
            if (!threads)
                continue;
            const uint32_t index = uint32_t(next++ % threads);
            const Handle handle = s_slots[index].handle.load();
            if (!handle || R_FAILED(svcSetThreadActivity(handle, ThreadActivity_Paused)))
                continue;
            ThreadContext context;
            if (R_SUCCEEDED(svcGetThreadContext3(&context, handle)))
            {
                Sample& out = s_samples[s_count++];
                out = {};
                out.thread = uint8_t(index);
                out.pc = context.pc.x - base;
                out.lr = context.lr - base;
                out.inSvc = AfterSvc(context.pc.x, textLo, textHi);
                // The frame chain, inside the stack's own mapping (the thread is ours, and paused).
                MemoryInfo stack{};
                uint32_t stackPage = 0;
                if (R_SUCCEEDED(svcQueryMemory(&stack, &stackPage, context.sp)) && (stack.perm & Perm_R))
                {
                    const uint64_t lo = stack.addr, hi = stack.addr + stack.size;
                    uint64_t fp = context.fp;
                    for (size_t k = 0; k < kFrames && fp >= lo && fp + 16 <= hi && (fp & 7) == 0; ++k)
                    {
                        out.frames[k] = reinterpret_cast<const uint64_t*>(fp)[1] - base;
                        const uint64_t up = reinterpret_cast<const uint64_t*>(fp)[0];
                        if (up <= fp)
                            break;
                        fp = up;
                    }
                }
            }
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
        }
        WriteFile(s_slotCount.load());
    }
}

// Called by SetThreadDescription (platform.h) on the thread being named.
extern "C" void DaoSamplerRegisterCurrentThread(const char* name)
{
    // A thread named again (a guest thread that names itself after the runtime did) keeps its slot,
    // under the new name: two slots would sample it twice.
    static std::mutex s_registerMutex;  // two threads named at once would take the same slot
    std::lock_guard lock(s_registerMutex);
    const Handle self = threadGetCurHandle();
    const uint32_t count = s_slotCount.load();
    for (uint32_t i = 0; i < count; ++i)
    {
        if (s_slots[i].handle.load() == self)
        {
            std::strncpy(s_slots[i].name, name, sizeof(s_slots[i].name) - 1);
            return;
        }
    }
    const uint32_t index = count;
    if (index >= kMaxThreads)
        return;
    // Names first, then the handle, then the count: the sampler reads the count.
    Slot& slot = s_slots[index];
    std::strncpy(slot.name, name, sizeof(slot.name) - 1);
    slot.handle.store(self);
    s_slotCount.store(index + 1);
}

namespace dao::boot
{
    void StartSampler(const std::filesystem::path& userRoot)
    {
        const char* spec = getenv("DAO_PROFILE");
        if (!spec)
            return;
        char* rest = nullptr;
        s_durationS = strtoull(spec, &rest, 10);
        if (rest && *rest == ',')
            s_delayS = strtoull(rest + 1, nullptr, 10);
        if (!s_durationS)
            return;
        s_capacity = size_t(s_durationS) * 1000 + 1000;
        s_samples = static_cast<Sample*>(calloc(s_capacity, sizeof(Sample)));
        s_outPath = userRoot / "profile.bin";
        // Above every guest and host thread (0x2B is the audio output), on any core.
        if (!s_samples || R_FAILED(threadCreate(&s_thread, SamplerMain, nullptr, nullptr, 0x8000, 0x20, -2)) ||
            R_FAILED(threadStart(&s_thread)))
        {
            LOGW("Profiler: not started");
            return;
        }
        LOGI("Profiler: {} s of samples after {} s, image at {:X}", s_durationS, s_delayS, TextBase());
    }
}
