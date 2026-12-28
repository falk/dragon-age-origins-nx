// Headless Switch build: gpu/xenia_host.cpp's interface with no graphics system behind it.
// XeniaActive() is false, so the runtime runs the null command processor (gpu/video.cpp,
// gpu/command_processor.cpp), as DAO_GPU=null does on the desktop. Phase 5 replaces this
// with the deko3d renderer.
#include "stdafx.h"
#include "gpu/xenia_host.h"
#include "kernel/memory.h"
#include "kernel/thread.h"
#include "kernel/types.h"
#include "xenia/base/cvar.h"

// No Xenia cvars registered (settings.cpp skips them when this is null); xenia/base/cvar.cc
// defines it on the desktop.
namespace cvar
{
    std::map<std::string, IConfigVar*>* ConfigVars = nullptr;
}

namespace dao::gpu
{
    XeniaWindow GetXeniaWindow() { return {}; }
    void LoadXeniaLiveSettings() {}
    bool InitializeXeniaGraphics(const std::filesystem::path&)
    {
        LOGI("GPU: none (headless Switch build), null command processor");
        return false;
    }
    bool XeniaActive() { return false; }
    void XeniaSetFullscreen(bool) {}
    bool XeniaFullscreen() { return true; }
    void XeniaSetOutputScaling(Upscaler, float) {}
    void XeniaLowLatencyFrameStart() {}
    void XeniaLowLatencyFrameSwapped() {}
    bool XeniaLowLatencyNeedsRestart() { return false; }
    void XeniaInitializeRingBuffer(uint32_t, uint32_t) {}
    void XeniaEnableReadPointerWriteBack(uint32_t, uint32_t) {}
    void XeniaSetInterruptCallback(uint32_t, uint32_t) {}
    void XeniaWriteRegister(uint32_t, uint32_t) {}
    // The scene drawn in one 1280x720 tile without MSAA (gpu/video.cpp's SceneTilesHook), as the
    // desktop does under its upscaler: 45% fewer draws than D3D's two predicated tiles, which
    // replay the scene each (RenderDk ignores MSAA, so the second tile was pure cost).
    // DAO_SCENE_TILES=0 keeps the two tiles. Its earlier missing or white character and dark
    // near floor were D3D's clears by draw on other pitches (RenderDk D3dClearOverlaps).
    bool XeniaWantsSingleSampleScene()
    {
        static const bool single = [] {
            const char* tiles = getenv("DAO_SCENE_TILES");
            return !(tiles && strcmp(tiles, "0") == 0);
        }();
        return single;
    }
    void XeniaWriteSwapPacket(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
    bool CaptureFrame(const std::filesystem::path&, double, bool) { return false; }
    std::pair<double, double> FrameSize(double width, double height, double) { return { width, height }; }
    uint64_t HashFrame() { return 0; }
    bool CaptureHalfRes(std::vector<uint8_t>&, uint32_t&, uint32_t&) { return false; }
    bool WritePng(const std::filesystem::path&, const uint8_t*, uint32_t, uint32_t) { return false; }
    // The null command processor's vblank and swap interrupts. Without them the render thread
    // waits forever (WAIT_REG_MEM) after the first frame. gpu/xenia_host.cpp's, unchanged: run
    // serialised, as a DPC on the target hardware thread's PCR.
    void CallInterruptCallback(uint32_t callback, uint32_t userData, uint32_t source, uint32_t cpu)
    {
        using namespace dao::kernel;
        static std::recursive_mutex interruptMutex;
        std::lock_guard lock(interruptMutex);
        GuestThread* thread = GuestThread::Current();
        if (!thread)
            thread = GuestThread::AttachHostThread("GPU interrupt");
        if (cpu > 5)
            cpu = 2;
        *g_memory.Translate<uint8_t>(thread->pcr + kPcrCurrentCpu) = uint8_t(cpu);
        uint8_t& irql = *g_memory.Translate<uint8_t>(thread->pcr + kPcrIrql);
        u32& dpcActive = *g_memory.Translate<u32>(thread->pcr + kPcrDpcActive);
        const uint8_t oldIrql = irql;
        irql = kDispatchLevel;
        dpcActive = 1;
        CallGuest(callback, { source, userData });
        dpcActive = 0;
        irql = oldIrql;
    }
    bool ReadBackGpuWrittenMemory(uint32_t, uint32_t, uint32_t) { return false; }
}
