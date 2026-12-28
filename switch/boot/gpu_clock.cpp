// Handheld GPU clock: asks Horizon (apm) for the official 460.8 MHz handheld profile instead of the
// default 307.2 MHz. The game is GPU-bound on the console (~55 ms of GPU per frame at 307.2 MHz).
// This is not an overclock: it is the performance configuration commercial games request.
//
// Based on rexglue-sdk-nx's src/ui/switch_apm.cpp (BSD-3-Clause, Copyright the rexglue-sdk
// contributors), translated and reduced. Its findings:
//   - apm takes configuration IDs, not clocks. 0x92220008 is GPU 460.8 MHz with memory (EMC) at
//     1331.2 MHz; its sibling 0x92220007 also raises the memory to 1600 MHz, which costs battery
//     and heat for nothing (the fragment ALU saturates, not bandwidth).
//   - The clocks change 0.25-1 s after the request, so a single read right after it lies: the
//     clocks are polled for 1.5 s before the configuration is accepted.
//   - Docked (ApmPerformanceMode_Boost) nothing is requested: the GPU already runs at 768 MHz.
// DAO_GPU_BOOST=0 leaves the clocks alone.
#include "stdafx.h"

#include <switch.h>

#include <cstdlib>

namespace dao::boot
{
    namespace
    {
        constexpr uint32_t kHandheldGpu460Emc1600 = 0x92220007; // GPU 460.8 MHz, EMC 1600 MHz (stock Nintendo boost)
        constexpr uint32_t kHandheldGpu460 = 0x92220008;        // GPU 460.8 MHz, EMC 1331.2 MHz
        constexpr uint32_t kTargetGpuHz = 460800000;
        constexpr uint32_t kMarginHz = 20000000;
        constexpr uint64_t kPollStepNs = 150000000; // 10 x 150 ms = 1.5 s
        constexpr int kPollSteps = 10;

        bool ReadClocks(uint32_t& gpuHz, uint32_t& emcHz)
        {
            gpuHz = emcHz = 0;
            if (R_FAILED(clkrstInitialize()))
                return false;
            bool ok = true;
            for (auto [module, out] : { std::pair{ PcvModuleId_GPU, &gpuHz }, std::pair{ PcvModuleId_EMC, &emcHz } })
            {
                ClkrstSession session{};
                if (R_SUCCEEDED(clkrstOpenSession(&session, module, 3)))
                {
                    ok = R_SUCCEEDED(clkrstGetClockRate(&session, out)) && ok;
                    clkrstCloseSession(&session);
                }
                else
                {
                    ok = false;
                }
            }
            clkrstExit();
            return ok;
        }

        // Polls clocks for 1.5 s; when allowHigherEmc is false, verifies memory clock didn't drop/change.
        bool PollClocks(uint32_t emc0, bool allowHigherEmc, uint32_t& gpu, uint32_t& emc)
        {
            for (int i = 0; i < kPollSteps; ++i)
            {
                svcSleepThread(kPollStepNs);
                if (!ReadClocks(gpu, emc))
                    return false;
                if (allowHigherEmc)
                {
                    if (emc + kMarginHz < emc0)
                        return false;
                }
                else if ((emc > emc0 ? emc - emc0 : emc0 - emc) > kMarginHz)
                {
                    return false;
                }
            }
            return true;
        }
    }

    // Blocks for ~1.5 s while it checks: call it from a thread that can wait.
    // DAO_GPU_BOOST=0: leave untouched; =1: 460.8/1331 MHz (0x92220008); default (=2): 460.8/1600 MHz (0x92220007, fallback 0x92220008).
    void RaiseHandheldGpuClock()
    {
        const char* boostEnv = getenv("DAO_GPU_BOOST");
        if (boostEnv && boostEnv[0] == '0')
        {
            LOGI("GPU clock: left alone (DAO_GPU_BOOST=0)");
            return;
        }
        const bool wantEmc1600 = !boostEnv || boostEnv[0] != '1';
        if (R_FAILED(apmInitialize()))
        {
            LOGW("GPU clock: apm not available, left alone");
            return;
        }
        ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
        uint32_t original = 0;
        uint32_t gpu0 = 0, emc0 = 0;
        if (R_FAILED(apmGetPerformanceMode(&mode)) || mode != ApmPerformanceMode_Normal)
        {
            LOGI("GPU clock: docked or unknown mode ({}), left alone", int(mode));
        }
        else if (R_FAILED(apmGetPerformanceConfiguration(mode, &original)) || !ReadClocks(gpu0, emc0))
        {
            LOGW("GPU clock: can't read the configuration or the clocks, left alone");
        }
        else
        {
            const uint32_t candidates[2] = { wantEmc1600 ? kHandheldGpu460Emc1600 : kHandheldGpu460, kHandheldGpu460 };
            const int nCandidates = wantEmc1600 ? 2 : 1;
            bool applied = false;
            for (int c = 0; c < nCandidates && !applied; ++c)
            {
                const uint32_t cfg = candidates[c];
                const bool highEmc = (cfg == kHandheldGpu460Emc1600);
                if (R_FAILED(apmSetPerformanceConfiguration(mode, cfg)))
                {
                    LOGW("GPU clock: configuration {:08X} refused", cfg);
                    continue;
                }
                uint32_t gpu1 = 0, emc1 = 0;
                if (PollClocks(emc0, highEmc, gpu1, emc1) && gpu1 + kMarginHz >= kTargetGpuHz)
                {
                    LOGI("GPU clock: configuration {:08X}: GPU {:.1f} MHz (was {:.1f}), memory {:.1f} MHz (was {:.1f})",
                        cfg, gpu1 / 1e6, gpu0 / 1e6, emc1 / 1e6, emc0 / 1e6);
                    applied = true;
                }
                else
                {
                    apmSetPerformanceConfiguration(mode, original);
                    LOGW("GPU clock: {:08X} gave GPU {:.1f} MHz, memory {:.1f} MHz (was {:.1f}): back to {:08X}",
                        cfg, gpu1 / 1e6, emc1 / 1e6, emc0 / 1e6, original);
                }
            }
        }
        apmExit();
    }
}
