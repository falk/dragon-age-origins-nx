// Switch PGO profile stream writer (compiled only when DAO_PGO=generate, without -fprofile-generate).
//
// GCC's freestanding -fprofile-info-section=gcov_info registers every instrumented TU's gcov_info*
// between __start_gcov_info and __stop_gcov_info. We serialize them via libgcov's standard
// __gcov_info_to_gcda() and __gcov_filename_to_gcfn() into sdmc:/switch/dao/userdata/pgo/dao_pgo_<N>.stream
// periodically (default every 45 s, configurable with DAO_PGO_INTERVAL_S) and at process exit.
// Merge collected streams on the host PC with switch/pgo_merge.py.
#include "stdafx.h"

#ifdef DAO_PGO_GENERATE

#include <switch.h>

extern "C" {
#include <gcov.h>
}

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" const struct gcov_info* const __start_gcov_info[];
extern "C" const struct gcov_info* const __stop_gcov_info[];

namespace dao::boot
{
    namespace
    {
        std::filesystem::path g_pgoDir;
        std::mutex g_dumpMutex;
        std::atomic<uint32_t> g_dumpSeq{0};
        std::atomic<bool> g_stopThread{false};

        struct StreamWriter
        {
            FILE* file = nullptr;
            std::vector<uint8_t> buf;
            size_t totalBytes = 0;

            void Flush()
            {
                if (!buf.empty() && file)
                {
                    fwrite(buf.data(), 1, buf.size(), file);
                    totalBytes += buf.size();
                    buf.clear();
                }
            }

            void Write(const void* data, unsigned len)
            {
                if (!data || !len)
                    return;
                const auto* p = static_cast<const uint8_t*>(data);
                if (buf.size() + len > buf.capacity())
                {
                    Flush();
                    if (len > buf.capacity())
                    {
                        if (file)
                            fwrite(p, 1, len, file);
                        totalBytes += len;
                        return;
                    }
                }
                buf.insert(buf.end(), p, p + len);
            }
        };

        void DumpCb(const void* data, unsigned len, void* arg)
        {
            static_cast<StreamWriter*>(arg)->Write(data, len);
        }

        void FilenameCb(const char* filename, void* arg)
        {
            __gcov_filename_to_gcfn(filename, DumpCb, arg);
        }

        void* AllocCb(unsigned len, void*)
        {
            return std::malloc(len);
        }

        void DumpPgoStream(const char* reason)
        {
            std::lock_guard lock(g_dumpMutex);
            if (g_pgoDir.empty())
                return;
            const size_t count = size_t(__stop_gcov_info - __start_gcov_info);
            if (count == 0)
                return;

            std::error_code ec;
            std::filesystem::create_directories(g_pgoDir, ec);
            const uint32_t seq = ++g_dumpSeq;
            const auto tmpPath = g_pgoDir / fmt::format("dao_pgo_{:03}.tmp", seq);
            const auto outPath = g_pgoDir / fmt::format("dao_pgo_{:03}.stream", seq);

            StreamWriter writer;
            writer.buf.reserve(256 * 1024);
            writer.file = std::fopen(tmpPath.c_str(), "wb");
            if (!writer.file)
            {
                LOGW("PGO: failed to open {} for writing", tmpPath.string());
                return;
            }
            for (auto it = __start_gcov_info; it < __stop_gcov_info; ++it)
            {
                if (*it)
                    __gcov_info_to_gcda(*it, FilenameCb, DumpCb, AllocCb, &writer);
            }
            writer.Flush();
            std::fclose(writer.file);
            writer.file = nullptr;

            std::filesystem::remove(outPath, ec);
            std::filesystem::rename(tmpPath, outPath, ec);
            LOGI("PGO: dumped {} TUs ({:.2f} MB) to {} ({})",
                 count, double(writer.totalBytes) / (1024.0 * 1024.0), outPath.string(), reason);
        }

        void AtExitDump()
        {
            g_stopThread.store(true, std::memory_order_relaxed);
            DumpPgoStream("exit");
        }
    }

    void StartPgoDumper(const std::filesystem::path& userRoot)
    {
        g_pgoDir = userRoot / "pgo";
        const size_t count = size_t(__stop_gcov_info - __start_gcov_info);
        int intervalSec = 45;
        if (const char* env = getenv("DAO_PGO_INTERVAL_S"); env && atoi(env) > 0)
            intervalSec = atoi(env);
        LOGI("PGO: active ({} instrumented TUs, dumping every {} s to {})", count, intervalSec, g_pgoDir.string());
        std::atexit(AtExitDump);
        std::thread([intervalSec] {
            u64 coreMask = 0;
            if (R_SUCCEEDED(svcGetInfo(&coreMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (coreMask & 0x8ull))
                svcSetThreadCoreMask(CUR_THREAD_HANDLE, 3, 0x8);
            for (;;)
            {
                for (int i = 0; i < intervalSec; ++i)
                {
                    if (g_stopThread.load(std::memory_order_relaxed))
                        return;
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
                if (g_stopThread.load(std::memory_order_relaxed))
                    return;
                DumpPgoStream("periodic");
            }
        }).detach();
    }
}

#else

namespace dao::boot
{
    void StartPgoDumper(const std::filesystem::path&) {}
}

#endif
