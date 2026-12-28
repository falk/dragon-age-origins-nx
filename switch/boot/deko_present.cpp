// deko3d bring-up (phase 5): a device, a swapchain on the default window and one present per
// game swap, from the null command processor's swap hook. Nothing renders the game's draws yet,
// so each frame is a clear whose colour cycles with the frame count: frames flowing to the
// screen at the game's rate, under Ryubing or on the console. RenderDk replaces the clear.
#include <cstdint>
#include <cmath>
#include <deko3d.h>
#include <switch.h>

#include "gpu/command_processor.h"

void DaoLog(const char* text);   // switch/boot/main.cpp

namespace
{
    constexpr uint32_t kWidth = 1280, kHeight = 720, kImages = 2;
    constexpr uint32_t kCommandMemory = 0x10000;

    DkDevice g_device;
    DkMemBlock g_imageMemory, g_commandMemory;
    DkImage g_images[kImages];
    DkSwapchain g_swapchain;
    DkQueue g_queue;
    DkCmdBuf g_commands;
    bool g_ready = false, g_failed = false;

    uint32_t AlignUp(uint32_t value, uint32_t alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    // On the first swap, on the command processor's thread (deko3d objects stay on it).
    bool Initialize()
    {
        DkDeviceMaker deviceMaker;
        dkDeviceMakerDefaults(&deviceMaker);
        g_device = dkDeviceCreate(&deviceMaker);
        if (!g_device)
            return false;

        DkImageLayoutMaker layoutMaker;
        dkImageLayoutMakerDefaults(&layoutMaker, g_device);
        layoutMaker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
        layoutMaker.format = DkImageFormat_RGBA8_Unorm;
        layoutMaker.dimensions[0] = kWidth;
        layoutMaker.dimensions[1] = kHeight;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &layoutMaker);
        const uint32_t imageSize = AlignUp(uint32_t(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));

        DkMemBlockMaker memoryMaker;
        dkMemBlockMakerDefaults(&memoryMaker, g_device, AlignUp(imageSize * kImages, DK_MEMBLOCK_ALIGNMENT));
        memoryMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_imageMemory = dkMemBlockCreate(&memoryMaker);
        if (!g_imageMemory)
            return false;
        const DkImage* images[kImages];
        for (uint32_t i = 0; i < kImages; i++)
        {
            dkImageInitialize(&g_images[i], &layout, g_imageMemory, i * imageSize);
            images[i] = &g_images[i];
        }

        DkSwapchainMaker swapchainMaker;
        dkSwapchainMakerDefaults(&swapchainMaker, g_device, nwindowGetDefault(), images, kImages);
        g_swapchain = dkSwapchainCreate(&swapchainMaker);

        DkQueueMaker queueMaker;
        dkQueueMakerDefaults(&queueMaker, g_device);
        queueMaker.flags = DkQueueFlags_Graphics;
        g_queue = dkQueueCreate(&queueMaker);

        dkMemBlockMakerDefaults(&memoryMaker, g_device, kCommandMemory);
        memoryMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g_commandMemory = dkMemBlockCreate(&memoryMaker);
        DkCmdBufMaker commandsMaker;
        dkCmdBufMakerDefaults(&commandsMaker, g_device);
        g_commands = dkCmdBufCreate(&commandsMaker);
        return g_swapchain && g_queue && g_commandMemory && g_commands;
    }

    void Present(uint32_t, uint32_t, uint32_t, uint64_t frame)
    {
        if (g_failed)
            return;
        if (!g_ready)
        {
            g_ready = Initialize();
            g_failed = !g_ready;
            DaoLog(g_ready ? "deko3d: device and swapchain up (1280x720, 2 images)" : "deko3d: initialization failed");
            if (!g_ready)
                return;
        }

        const int slot = dkQueueAcquireImage(g_queue, g_swapchain);
        // One frame in flight: the command memory is reused each frame.
        dkQueueWaitIdle(g_queue);
        dkCmdBufClear(g_commands);
        dkCmdBufAddMemory(g_commands, g_commandMemory, 0, kCommandMemory);

        DkImageView view;
        dkImageViewDefaults(&view, &g_images[slot]);
        dkCmdBufBindRenderTarget(g_commands, &view, nullptr);
        const DkScissor scissor = { 0, 0, kWidth, kHeight };
        dkCmdBufSetScissors(g_commands, 0, &scissor, 1);
        const float t = float(frame % 360) * (6.2831853f / 360.0f);
        dkCmdBufClearColorFloat(g_commands, 0, DkColorMask_RGBA, 0.5f + 0.4f * std::sin(t),
            0.5f + 0.4f * std::sin(t + 2.094f), 0.5f + 0.4f * std::sin(t + 4.189f), 1.0f);
        dkQueueSubmitCommands(g_queue, dkCmdBufFinishList(g_commands));
        dkQueuePresentImage(g_queue, g_swapchain, slot);
    }
}

void DaoStartDekoPresenter()
{
    dao::gpu::SetSwapHook(Present);
}

// For a render sink, which takes the swaps over (boot/render_probe.cpp).
void DaoDekoPresent(uint64_t frame)
{
    Present(0, 0, 0, frame);
}
