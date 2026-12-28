// Horizon pieces the runtime declares in its own headers (platform.h, log.cpp), kept here so
// libnx's headers (and their global u32) stay out of the runtime's translation units.
#include <cstddef>
#include <cstdint>
#include <switch.h>

uint32_t SwitchCurrentThreadId()
{
    u64 id = 0;
    svcGetThreadId(&id, threadGetCurHandle());
    return uint32_t(id);
}

void SwitchDebugOutput(const char* text, size_t length)
{
    svcOutputDebugString(text, length);
}

// mftb: the 360 timebase runs at 49.875 MHz; the system tick at 19.2 MHz.
uint64_t PPCQueryTimebase() noexcept
{
    const uint64_t tick = armGetSystemTick();
    constexpr uint64_t kTick = 19200000, kTimebase = 49875000;
    return (tick / kTick) * kTimebase + (tick % kTick) * kTimebase / kTick;
}

// pthread_detach: libnx implements newlib's thread_create/join hooks but not thread_detach, so
// pthread_detach returns ENOSYS and std::thread::detach() throws. A running thread can't free
// its own Thread, so detached threads go to a reaper that joins (and frees) each once its
// handle signals exit. libnx's struct __pthread_t starts with its Thread (see
// __syscall_thread_join, which hands the pointer to threadWaitForExit).
#include <cerrno>
#include <mutex>
#include <pthread.h>
#include <vector>

extern "C" void* __syscall_thread_join(struct __pthread_t* thread);

namespace
{
    std::mutex g_detachedMutex;
    std::vector<__pthread_t*> g_detached;

    void* ReapDetachedThreads(void*)
    {
        std::vector<__pthread_t*> exited;
        for (;;)
        {
            svcSleepThread(100'000'000);
            {
                std::lock_guard lock(g_detachedMutex);
                for (size_t i = 0; i < g_detached.size();)
                {
                    const Handle handle = reinterpret_cast<Thread*>(g_detached[i])->handle;
                    if (R_SUCCEEDED(svcWaitSynchronizationSingle(handle, 0)))
                    {
                        exited.push_back(g_detached[i]);
                        g_detached[i] = g_detached.back();
                        g_detached.pop_back();
                    }
                    else
                        i++;
                }
            }
            for (__pthread_t* thread : exited)
                __syscall_thread_join(thread);
            exited.clear();
        }
        return nullptr;
    }
}

extern "C" int __syscall_thread_detach(struct __pthread_t* thread)
{
    static const bool reaper = [] {
        pthread_t id;
        return pthread_create(&id, nullptr, ReapDetachedThreads, nullptr) == 0;
    }();
    if (!reaper)
        return ENOSYS;
    std::lock_guard lock(g_detachedMutex);
    g_detached.push_back(thread);
    return 0;
}

// Every C++ throw, logged before it unwinds (-Wl,--wrap=__cxa_throw): Ryubing can't run
// libgcc's unwinder (it reads GCSPR_EL0), so a throw there ends the process unexplained.
#include <cstdio>
#include <cstring>
#include <system_error>
#include <typeinfo>

extern "C" char __start__[];   // the NRO's load address (libnx crt0)
extern "C" [[noreturn]] void __real___cxa_throw(void*, std::type_info*, void (*)(void*));
extern "C" [[noreturn]] void __wrap___cxa_throw(void* object, std::type_info* type, void (*destructor)(void*))
{
    char text[300];
    int n = snprintf(text, sizeof(text), "C++ throw %s from", type ? type->name() : "?");
    // The frame-pointer chain (x29): a few return addresses, as offsets into the NRO.
    const uintptr_t* frame = static_cast<const uintptr_t*>(__builtin_frame_address(0));
    for (int i = 0; i < 8 && frame && n < int(sizeof(text)) - 20; i++)
    {
        n += snprintf(text + n, sizeof(text) - n, " +%lX", (unsigned long)(frame[1] - uintptr_t(__start__)));
        frame = reinterpret_cast<const uintptr_t*>(frame[0]);
    }
    if (std::strcmp(type->name(), "St12system_error") == 0)
        n += snprintf(text + n, sizeof(text) - n, " (%s)", static_cast<std::exception*>(object)->what());
    svcOutputDebugString(text, size_t(n));
    __real___cxa_throw(object, type, destructor);
}

// Guest threads on Horizon. Priorities other than 0x3B are cooperative: a thread runs until it
// blocks, and the recompiled code spin-waits (db16cyc compiles to nothing), so at libnx's default
// 0x2C a spinner starves the thread it waits for. And every pthread starts on the process's
// default core, so without a core mask all guest threads share one core. The scheme follows
// rexglue-sdk-nx (src/core/threading_switch.h, BSD-3-Clause, Copyright (c) 2026 Tom Clay):
// guest threads at 0x3B, host service threads stay above them at 0x2C. The guest's hardware
// thread (affinity bit 0-5, two per core) picks the preferred one of the three application
// cores; the mask allows all three so the kernel can still move a thread off a busy core.
void SwitchScheduleGuestThread(uint32_t affinity, uint32_t threadId)
{
    constexpr u32 kGuestPriority = 0x3B;
    constexpr u32 kApplicationCores = 0x7;
    const int hwThread = affinity ? __builtin_ctz(affinity) : int(threadId);
    const int core = (hwThread / 2) % 3;
    svcSetThreadPriority(CUR_THREAD_HANDLE, kGuestPriority);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, kApplicationCores);
}

// Preferred core for host service threads (audio output, background uam shader compiler, PGO dumper).
// On stock 3-core Switch (InfoType_CoreMask == 0x7), returns -2 (process default). When running under
// a 4-core-unlocked NSP/override (InfoType_CoreMask == 0xF), offloads service threads to core 3 so
// cores 0-2 stay dedicated to guest gameplay and RenderDk.
extern "C" int DaoSwitchServiceCore()
{
    static int s_core = [] {
        u64 mask = 0;
        if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (mask & 0x8ull))
            return 3;
        return -2;
    }();
    return s_core;
}

// Memory for the periodic dump (bytes): malloc's blocks in use and the heap libnx reserved at
// start (the whole process budget left after the code, so the process counter reads full).
#include <malloc.h>
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
void SwitchMemoryUsage(uint64_t& used, uint64_t& total)
{
    used = mallinfo().uordblks;
    total = uint64_t(fake_heap_end - fake_heap_start);
}
