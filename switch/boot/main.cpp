// Headless Switch entry point (phases 3b-4): DAORecomp's main.cpp without the launcher, the
// game window, mods, the UI overlays and the Windows diagnostics. Brings the kernel up, loads
// default.xex and runs the guest's main thread with the null command processor and no audio
// output. Adapted from daodroid's android/runtime/main_headless.cpp (MIT, Copyright (c) 2026
// udarmolota) at a57f6ff: the signal handler is replaced by kernel/memory_switch_exc.cpp's
// exception handler, the settings that came from the environment are set here.
//
//   sdmc:/switch/dao/game/default.xex (+ the disc's files)   the game
//   sdmc:/switch/dao/userdata/dao.log                         automatic in Debug/Profile, DAO_SD_LOG overrides
#include "stdafx.h"

#include <switch.h>

#include "apu/audio_output.h"
#include "gpu/xenia_host.h"
#include "ui/graphics_menu.h"
#include "ui/menu_movies.h"
#include "input/input.h"
#include "kernel/function.h"
#include "kernel/game_build.h"
#include "kernel/game_exit.h"
#include "kernel/memory.h"
#include "kernel/module.h"
#include "kernel/thread.h"
#include "kernel/title_update.h"
#include "kernel/vfs.h"
#include "settings.h"
#include "text.h"

#include <exception>
#include <fstream>
#include <pthread.h>

#ifdef DAO_NXLINK_HOST
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

using namespace dao::kernel;
namespace fs = std::filesystem;

namespace dao
{
    void ReportStub(const char* name, PPCContext& ctx)
    {
        static std::mutex mutex;
        static std::unordered_map<std::string, uint32_t> counts;
        uint32_t count;
        {
            std::lock_guard lock(mutex);
            count = ++counts[name];
        }
        if (count <= 3 || log::TraceEnabled())
        {
            LOGW("Unimplemented import {} ({:08X}, {:08X}, {:08X}, {:08X}) lr {:08X}{}", name, ctx.r3.u32, ctx.r4.u32,
                ctx.r5.u32, ctx.r6.u32, uint32_t(ctx.lr), count == 3 ? " (further calls muted)" : "");
        }
    }
}

// Indirect calls to addresses without a recompiled function land here.
void SwitchMemoryUsage(uint64_t& used, uint64_t& total);
namespace dao::boot { void RaiseHandheldGpuClock(); }   // boot/gpu_clock.cpp
namespace dao::boot { void StartSampler(const std::filesystem::path& userRoot); }   // boot/sampler.cpp
namespace dao::boot { void StartPgoDumper(const std::filesystem::path& userRoot); } // boot/pgo_switch.cpp
void DaoStartDekoPresenter();   // boot/deko_present.cpp
void DaoStartRenderProbe(const std::filesystem::path& root);   // boot/render_probe.cpp
void DaoStartDekoRenderer(const std::filesystem::path& root);   // boot/render_deko.cpp

// For the files that keep libnx's headers away from the runtime's.
void DaoLog(const char* text)
{
    LOGI("{}", text);
}

static PPC_FUNC(UnknownIndirectCall)
{
#ifdef PPC_CONFIG_CTR_AS_LOCAL
    // The target is in the caller's local ctr; the return address tells the call site.
    LOGE("Indirect call to an unrecompiled address (lr {:08X})", uint32_t(ctx.lr));
#else
    LOGE("Indirect call to unrecompiled address {:08X} (lr {:08X})", ctx.ctr.u32, uint32_t(ctx.lr));
#endif
    _exit(2);
}

// An indirect call to an address outside the code (DAORecompLib/mmio_hook.h): the target,
// the call site and the registers a vtable or callback usually comes from.
[[noreturn]] void DaoBadIndirectCall(PPCContext& ctx, uint8_t* base, uint32_t target)
{
#ifdef PPC_CONFIG_NON_VOLATILE_AS_LOCAL
    // r11 and r28-r31 are the caller's locals in this build: only the argument registers are here.
    LOGE("Indirect call to {:08X} outside the code (lr {:08X}): r1 {:08X} r3 {:08X} r4 {:08X} r5 {:08X} r6 {:08X}",
        target, uint32_t(ctx.lr), ctx.r1.u32, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
    for (uint32_t reg : { ctx.r3.u32, ctx.r4.u32 })
#else
    LOGE("Indirect call to {:08X} outside the code (lr {:08X}): r1 {:08X} r3 {:08X} r4 {:08X} r5 {:08X} "
         "r6 {:08X} r11 {:08X} r28 {:08X} r29 {:08X} r30 {:08X} r31 {:08X}", target, uint32_t(ctx.lr), ctx.r1.u32,
        ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r11.u32, ctx.r28.u32, ctx.r29.u32, ctx.r30.u32,
        ctx.r31.u32);
    for (uint32_t reg : { ctx.r30.u32, ctx.r31.u32 })
#endif
    {
        if (reg < 0x1000)
            continue;
        std::string words;
        for (uint32_t i = 0; i < 32; i++)
            words += fmt::format(" {:08X}", ByteSwap(*reinterpret_cast<uint32_t*>(base + reg + i * 4)));
        LOGE("  {:08X}:{}", reg, words);
    }
    DumpThreads();
    _exit(3);
}

// An uncaught exception: what it was, then abort (which logs nothing on Horizon).
static void TerminateHandler()
{
    static std::atomic<bool> entered{false};
    if (!entered.exchange(true))
    {
        std::string what = "unknown exception";
        if (auto e = std::current_exception())
        {
            try { std::rethrow_exception(e); }
            catch (const std::exception& ex) { what = ex.what(); }
            catch (...) {}
        }
        LOGE("std::terminate called: {}", what);
    }
    abort();
}

struct GuestMainState
{
    std::atomic<bool> done{ false };
    uint32_t code = 1;
};

// The guest's main thread runs on a host thread with a stack as deep as the guest's
// (daodroid links its executable with a 16 MB main stack for the same reason).
static void* RunGuestMain(void* out)
{
    auto* state = static_cast<GuestMainState*>(out);
    ThreadParams params;
    params.stackSize = g_module.stackSize;
    params.startAddress = g_module.entryPoint;
    params.isMain = true;
    params.name = "Guest main";
    auto mainThread = GuestThread::Create(params);
    state->code = mainThread ? mainThread->RunOnCurrentHostThread() : 1;
    state->done.store(true, std::memory_order_release);
    return nullptr;
}

int main(int argc, char** argv)
{
#ifdef DAO_NXLINK_HOST
    // stdout to the PC running nxlink -s (hardware runs).
    if (socketInitialize(nullptr) == 0)
    {
        inet_pton(AF_INET, DAO_NXLINK_HOST, &__nxlink_host);
        nxlinkConnectToHost(true, false);   // nxlinkStdio()
    }
#endif
    std::set_terminate(TerminateHandler);
    const fs::path root = argc > 1 && strncmp(argv[1], "--", 2) != 0 && !strchr(argv[1], '=') ? fs::path(argv[1])
                                                                                              : fs::path("sdmc:/switch/dao");

    // <root>/env.txt: KEY=VALUE lines set as environment variables (DAO_INPUT_SCRIPT,
    // DAO_DUMP_AFTER, DAO_TRACE_AFTER...), since neither hbmenu nor Ryubing passes any.
    if (std::ifstream env(root / "env.txt"); env)
    {
        for (std::string line; std::getline(env, line);)
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const size_t eq = line.find('=');
            if (line.empty() || line[0] == '#' || eq == std::string::npos || eq == 0)
                continue;
            setenv(line.substr(0, eq).c_str(), line.substr(eq + 1).c_str(), 1);
        }
    }
    // DAO_*=VALUE and nfsmw_*=VALUE (renderer cvars) arguments (nxlink -s <nro> DAO_INPUT_SCRIPT=...)
    // win over env.txt.
    for (int i = 1; i < argc; i++)
    {
        const char* eq = strchr(argv[i], '=');
        if ((strncmp(argv[i], "DAO_", 4) == 0 || strncmp(argv[i], "nfsmw_", 6) == 0) && eq)
            setenv(std::string(argv[i], size_t(eq - argv[i])).c_str(), eq + 1, 1);
    }
    // No Xenia GPU (DAO_RENDER=deko draws instead). Sound plays through audout
    // (audio_output_switch.cpp); DAO_AUDIO=null leaves it out (XMA is still decoded).
    setenv("DAO_GPU", "null", 0);

    const fs::path gameRoot = root / "game";
    const fs::path userRoot = root / "userdata";
    std::error_code ec;
    fs::create_directories(userRoot, ec);
    const char* sdLog = getenv("DAO_SD_LOG");
    const bool logToSd = sdLog ? strcmp(sdLog, "1") == 0 : DAO_SD_LOG_DEFAULT;
    dao::log::Init(logToSd ? userRoot / "dao.log" : fs::path{});

    LOGI("Dragon Age: Origins recomp (headless Switch) - game {}, user data {}", dao::Utf8(gameRoot),
        dao::Utf8(userRoot));
    if (!fs::exists(gameRoot / "default.xex", ec))
    {
        LOGE("default.xex not found under {}", dao::Utf8(gameRoot));
        return 1;
    }

    SelectBuild(gameRoot);
    if (!g_memory.Init())
    {
        LOGE("Failed to set up the 4 GB guest address space");
        return 1;
    }

    // Every code address without a recompiled function gets a reporting trampoline.
    PPCFunc** const slots = g_memory.FunctionSlot(g_build.info.codeBase);
    for (uint32_t i = 0; i < g_build.info.codeSize / 4; i++)
    {
        if (!slots[i])
            slots[i] = UnknownIndirectCall;
    }

    g_processBlock = KernelAlloc(0x60);
    VfsInit(gameRoot, userRoot);
    if (IsTitleUpdate())
    {
        VfsMountDevice("\\Device\\Update", UpdateRoot(gameRoot));
        VfsCreateSymlink("update:", "\\Device\\Update");
    }

    if (!LoadXex(gameRoot / "default.xex", IsTitleUpdate() ? UpdateRoot(gameRoot) / "default.xexp" : fs::path()))
        return 1;
    StartTimeStampThread();

    dao::LoadSettings(userRoot);
    dao::gpu::LoadXeniaLiveSettings();
    dao::boot::StartSampler(userRoot);
    dao::boot::StartPgoDumper(userRoot);
    // Test runs have nobody at the controls: keep the console awake (DAO_STAY_AWAKE=1/0 overrides).
    {
        const char* awake = getenv("DAO_STAY_AWAKE");
        const bool test = getenv("DAO_PROFILE") || getenv("DAO_INPUT_SCRIPT");
        if (awake ? awake[0] == '1' : test)
        {
            if (R_SUCCEEDED(appletSetMediaPlaybackState(true)))
                LOGI("Auto-sleep: off for this run (a test run, or DAO_STAY_AWAKE=1)");
            else
                LOGW("Auto-sleep: could not turn it off");
        }
    }
    SetThreadDescription(GetCurrentThread(), "Main");
    // The handheld GPU profile (460.8 MHz); it checks the clocks for 1.5 s, so off the main thread.
    dao::kernel::StartHostThread(dao::boot::RaiseHandheldGpuClock);
    // The Options menu's Graphics tab is patched into the menu; makes userdata/generated.
    dao::ui::InitializeGraphicsMenu();
    // The face buttons' letters where the console has them.
    dao::ui::InstallSwitchButtonArt();
    if (const char* audio = getenv("DAO_AUDIO"); !audio || strcmp(audio, "null") != 0)
        dao::apu::InitializeAudioOutput();
    dao::input::Initialize();
    if (const char* gpuMode = getenv("DAO_GPU"); !gpuMode || strcmp(gpuMode, "null") != 0)
        dao::gpu::InitializeXeniaGraphics(userRoot);
    else
    {
        LOGI("DAO_GPU=null: null command processor");
        // Default to RenderDk (DAO_RENDER=deko); probe/present/none remain opt-in diagnostic modes.
        const char* render = getenv("DAO_RENDER");
        if (!render || render[0] == '\0' || strcmp(render, "deko") == 0)
            DaoStartDekoRenderer(root);
        else if (strcmp(render, "probe") == 0)
            DaoStartRenderProbe(root);
        else if (strcmp(render, "present") == 0)
            DaoStartDekoPresenter();
    }

    if (const char* dump = getenv("DAO_DUMP_AFTER"))
    {
        const int seconds = std::max(1, atoi(dump));
        std::thread([seconds] {
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(seconds));
                uint64_t used, total;
                SwitchMemoryUsage(used, total);
                LOGI("---- thread dump (malloc {} / heap {} MB) ----", used >> 20, total >> 20);
                DumpThreads();
            }
        }).detach();
    }

    GuestMainState guestState;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t thread;
    if (pthread_create(&thread, &attr, RunGuestMain, &guestState) == 0)
    {
        // Pump Horizon's applet loop on the main thread so HOME -> Close Software exits
        // cleanly (flushing any save in progress via ExitGame) instead of hanging.
        while (!guestState.done.load(std::memory_order_acquire))
        {
            if (!appletMainLoop())
            {
                LOGI("Horizon exit requested; shutting down cleanly");
                ExitGame(0);
            }
            svcSleepThread(50'000'000);
        }
        pthread_join(thread, nullptr);
    }
    LOGI("Main thread returned {:#x}", guestState.code);
    return int(guestState.code);
}
