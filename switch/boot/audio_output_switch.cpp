// Switch audio output: the game's 5.1 frames (dao::apu::PopFrame) folded to stereo and played
// through libnx audout (48 kHz, 2 channels, 16-bit). Stands in for apu/audio_output.cpp (SDL3).
//
// The layout follows rexglue-sdk-nx's audio/switch/switch_audio_system.cpp (BSD-3-Clause,
// Copyright the rexglue-sdk contributors): 4 frames (1024 samples, 21.3 ms) per audout buffer,
// three buffers in flight, page-aligned sample memory, and an output thread above the guest
// threads' priority so the device never starves.
#include "stdafx.h"
#include "apu/audio.h"
#include "apu/audio_output.h"

#include <switch.h>

extern "C" int DaoSwitchServiceCore();

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dao::apu
{
    namespace
    {
        constexpr uint32_t kFramesPerBuffer = 4;
        constexpr uint32_t kBufferCount = 3;
        constexpr uint32_t kBufferSamples = kFramesPerBuffer * kFrameChannelSamples; // per channel
        constexpr uint32_t kBufferBytes = kBufferSamples * 2 * sizeof(int16_t);
        constexpr uint32_t kBufferAllocBytes = (kBufferBytes + 0xFFF) & ~0xFFFu;
        constexpr int kThreadPriority = 0x2B; // guest threads run at 0x3B
        constexpr size_t kThreadStack = 0x10000;

        Thread s_thread;
        AudioOutBuffer s_buffers[kBufferCount];
        int16_t* s_samples[kBufferCount];
        uint64_t s_underruns = 0;
        // For the periodic line (Report): underrun frames, frames played and the longest time
        // between two refills since the last one.
        uint64_t s_reportUnderruns = 0;
        uint64_t s_reportFrames = 0;
        uint64_t s_reportLongestNs = 0;
        uint64_t s_reportStart = 0;
        uint64_t s_lastRefill = 0;
        bool s_gameAudioStarted = false;
        FILE* s_dump = nullptr; // DAO_AUDIO_DUMP=<path.wav>: what's played, as 16-bit stereo WAV
        uint32_t s_dumpBytes = 0;

        void UpdateDumpHeader()
        {
            struct
            {
                char riff[4]; uint32_t riffSize; char wave[4];
                char fmt[4]; uint32_t fmtSize; uint16_t format, channels; uint32_t rate, byteRate;
                uint16_t blockAlign, bits;
                char data[4]; uint32_t dataSize;
            } header = { { 'R', 'I', 'F', 'F' }, 36 + s_dumpBytes, { 'W', 'A', 'V', 'E' }, { 'f', 'm', 't', ' ' }, 16,
                1, 2, 48000, 48000 * 4, 4, 16, { 'd', 'a', 't', 'a' }, s_dumpBytes };
            fseek(s_dump, 0, SEEK_SET);
            fwrite(&header, sizeof(header), 1, s_dump);
            fseek(s_dump, 0, SEEK_END);
        }

        void Dump(const int16_t* samples)
        {
            if (!s_dump)
                return;
            fwrite(samples, kBufferBytes, 1, s_dump);
            s_dumpBytes += kBufferBytes;
            if ((s_dumpBytes / kBufferBytes) % 47 == 0) // ~1 s
            {
                UpdateDumpHeader();
                fflush(s_dump);
            }
        }

        // XAudio2's 5.1 order: front left, front right, center, LFE, back left, back right. The
        // fold keeps the fronts at full level, center and backs at -3 dB, drops the LFE, and
        // scales so a full-scale front plus center and back on one side doesn't clip.
        constexpr float kSide = 0.70710678f;
        constexpr float kFoldScale = 1.0f / (1.0f + kSide + kSide);

        int16_t ToPcm(float v)
        {
            v = std::clamp(v * kFoldScale, -1.0f, 1.0f);
            return int16_t(v * 32767.0f);
        }

        void Fill(int16_t* out)
        {
            float frame[kFrameSampleCount];
            for (uint32_t f = 0; f < kFramesPerBuffer; ++f)
            {
                int16_t* stereo = out + f * kFrameChannelSamples * 2;
                ++s_reportFrames;
                if (!PopFrame(frame))
                {
                    std::memset(stereo, 0, kFrameChannelSamples * 2 * sizeof(int16_t));
                    if (s_gameAudioStarted)
                    {
                        ++s_reportUnderruns;
                        const uint64_t underruns = ++s_underruns;
                        if (underruns == 100 || underruns == 1000 || underruns % 10000 == 0)
                            LOGW("Audio output: game audio is not keeping up ({} underruns so far)", underruns);
                    }
                    continue;
                }
                s_gameAudioStarted = true;
                const float* fl = frame;
                const float* fr = frame + kFrameChannelSamples;
                const float* c = frame + 2 * kFrameChannelSamples;
                const float* bl = frame + 4 * kFrameChannelSamples;
                const float* br = frame + 5 * kFrameChannelSamples;
                for (uint32_t s = 0; s < kFrameChannelSamples; ++s)
                {
                    stereo[s * 2] = ToPcm(fl[s] + kSide * (c[s] + bl[s]));
                    stereo[s * 2 + 1] = ToPcm(fr[s] + kSide * (c[s] + br[s]));
                }
            }
        }

        // Every 10 s: underruns (the game is late) and the longest refill gap (this thread held up).
        void Report()
        {
            const uint64_t now = armTicksToNs(armGetSystemTick());
            if (s_lastRefill)
                s_reportLongestNs = std::max(s_reportLongestNs, now - s_lastRefill);
            s_lastRefill = now;
            if (!s_reportStart)
                s_reportStart = now;
            if (now - s_reportStart < 10'000'000'000ull)
                return;
            if (s_gameAudioStarted)
                LOGI("Audio output, last {:.0f} s: {} of {} frames were underruns, longest refill gap {:.1f} ms, {} "
                     "frames queued", (now - s_reportStart) / 1e9, s_reportUnderruns, s_reportFrames,
                    s_reportLongestNs / 1e6, QueuedFrames());
            s_reportStart = now;
            s_reportUnderruns = s_reportFrames = s_reportLongestNs = 0;
        }

        void OutputThread(void*)
        {
            for (uint32_t i = 0; i < kBufferCount; ++i)
            {
                Fill(s_samples[i]);
                Dump(s_samples[i]);
                armDCacheFlush(s_samples[i], kBufferAllocBytes);
                audoutAppendAudioOutBuffer(&s_buffers[i]);
            }
            for (;;)
            {
                AudioOutBuffer* released = nullptr;
                u32 count = 0;
                if (R_FAILED(audoutWaitPlayFinish(&released, &count, UINT64_MAX)) || !released)
                    continue;
                Report();
                // Each released buffer goes back with new samples.
                for (u32 n = 0; n < count && released; ++n)
                {
                    AudioOutBuffer* next = released->next;
                    released->next = nullptr;
                    Fill(static_cast<int16_t*>(released->buffer));
                    Dump(static_cast<const int16_t*>(released->buffer));
                    armDCacheFlush(released->buffer, kBufferAllocBytes);
                    audoutAppendAudioOutBuffer(released);
                    released = next;
                }
            }
        }
    }

    bool InitializeAudioOutput()
    {
        if (getenv("DAO_AUDIO_OFF"))
        {
            LOGI("Audio output: off (DAO_AUDIO_OFF)");
            return false;
        }
        Result rc = audoutInitialize();
        if (R_FAILED(rc))
        {
            LOGW("Audio output: audoutInitialize failed: {:08X}", rc);
            return false;
        }
        if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2 || audoutGetPcmFormat() != PcmFormat_Int16)
        {
            LOGW("Audio output: unexpected audout format ({} Hz, {} channels, PCM {})", audoutGetSampleRate(),
                audoutGetChannelCount(), int(audoutGetPcmFormat()));
            audoutExit();
            return false;
        }
        for (uint32_t i = 0; i < kBufferCount; ++i)
        {
            s_samples[i] = static_cast<int16_t*>(std::aligned_alloc(0x1000, kBufferAllocBytes));
            if (!s_samples[i])
            {
                LOGW("Audio output: out of memory for the buffers");
                audoutExit();
                return false;
            }
            std::memset(s_samples[i], 0, kBufferAllocBytes);
            s_buffers[i] = {};
            s_buffers[i].buffer = s_samples[i];
            s_buffers[i].buffer_size = kBufferAllocBytes;
            s_buffers[i].data_size = kBufferBytes;
        }
        if (const char* dump = getenv("DAO_AUDIO_DUMP"))
        {
            s_dump = fopen(dump, "wb");
            if (s_dump)
                UpdateDumpHeader();
        }
        rc = audoutStartAudioOut();
        if (R_FAILED(rc))
        {
            LOGW("Audio output: audoutStartAudioOut failed: {:08X}", rc);
            audoutExit();
            return false;
        }
        rc = threadCreate(&s_thread, OutputThread, nullptr, nullptr, kThreadStack, kThreadPriority, DaoSwitchServiceCore());
        if (R_FAILED(rc) || R_FAILED(threadStart(&s_thread)))
        {
            LOGW("Audio output: output thread not started: {:08X}", rc);
            audoutStopAudioOut();
            audoutExit();
            return false;
        }
        LOGI("Audio output: audout 48000 Hz stereo, {} buffers of {} samples", kBufferCount, kBufferSamples);
        return true;
    }
}
