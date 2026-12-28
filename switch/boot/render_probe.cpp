// The ring's draws before there is a renderer for them (phase 5): a RenderSink that counts the
// draws, events and shader loads of every frame, and looks every shader the game loads up in
// the offline library's index (<root>/shaders/index.txt from switch/shaders/dao_hlsl, keyed as
// in dao_microcode.h). Every 600 frames it logs what it saw; the first 32 shaders it can't find
// are written to <root>/userdata/unmatched/ (guest microcode) for the PC to look at, with where
// the same code is in the game's image if it is there (D3D's own shaders). Swaps still
// go to the deko3d presenter. DAO_RENDER=probe.
#include "stdafx.h"
#include "kernel/memory.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include "gpu/command_processor.h"
#include "../shaders/dao_microcode.h"

void DaoLog(const char* text);   // switch/boot/main.cpp
void DaoDekoPresent(uint64_t frame);   // switch/boot/deko_present.cpp

namespace
{
    namespace fs = std::filesystem;

    struct Counts
    {
        uint64_t draws = 0, drawsDma = 0, drawsImmediate = 0, drawsAuto = 0, indices = 0;
        uint64_t loads = 0, loadsImmediate = 0, events = 0, registerPackets = 0, drawsUnmatched = 0;
        std::array<uint64_t, 64> primitives{};
    };

    class RenderProbe final : public dao::gpu::RenderSink
    {
    public:
        explicit RenderProbe(fs::path root) : m_unmatchedDir(root / "userdata" / "unmatched")
        {
            std::ifstream index(root / "shaders" / "index.txt");
            std::string line;
            while (std::getline(index, line))
            {
                std::istringstream fields(line);
                std::string key, stage, name;
                if (fields >> key >> stage >> name)
                    m_library.emplace(std::stoull(key, nullptr, 16), stage + " " + name);
            }
            Log(fmt::format("render probe: {} shaders in the library index", m_library.size()));
        }

        void LoadShader(bool pixel, uint32_t address, const uint32_t* code, uint32_t dwords) override
        {
            m_counts.loads++;
            if (!address)
                m_counts.loadsImmediate++;
            std::vector<uint32_t> host(dwords);
            for (uint32_t i = 0; i < dwords; i++)
                host[i] = __builtin_bswap32(code[i]);
            const uint64_t key = dao::shaders::ShaderKey(host, pixel);
            const bool known = m_library.count(key) != 0;
            (pixel ? m_pixelKnown : m_vertexKnown) = known;
            if (!m_seen.insert(key).second)
                return;
            if (known)
            {
                m_matched++;
                return;
            }
            m_unmatched++;
            Log(fmt::format("render probe: {} shader {:016x} ({} dwords, {}{}) not in the library", pixel ? "pixel" : "vertex",
                key, dwords, address ? "IM_LOAD" : "IM_LOAD_IMMEDIATE", InImage(code, dwords)));
            if (m_unmatched <= 32)
            {
                std::error_code error;
                fs::create_directories(m_unmatchedDir, error);
                std::ofstream(m_unmatchedDir / fmt::format("{}_{:016x}.bin", pixel ? "ps" : "vs", key), std::ios::binary)
                    .write(reinterpret_cast<const char*>(code), std::streamsize(dwords) * 4);
            }
        }

        void Draw(const dao::gpu::DrawPacket& draw) override
        {
            m_counts.draws++;
            if (!m_vertexKnown || !m_pixelKnown)
                m_counts.drawsUnmatched++;
            m_counts.indices += draw.Count();
            m_counts.primitives[draw.Primitive()]++;
            switch (draw.Source())
            {
            case 0: m_counts.drawsDma++; break;
            case 1: m_counts.drawsImmediate++; break;
            default: m_counts.drawsAuto++; break;
            }
        }

        void Event(uint32_t) override { m_counts.events++; }

        void RegistersWritten(uint32_t, uint32_t) override { m_counts.registerPackets++; }

        void Swap(uint32_t, uint32_t width, uint32_t height, uint64_t frame) override
        {
            if (frame % 600 == 0 || frame == 60)
            {
                const uint64_t frames = frame - m_lastFrame;
                const Counts& c = m_counts;
                std::string primitives;
                for (uint32_t i = 0; i < c.primitives.size(); i++)
                {
                    if (c.primitives[i])
                        primitives += fmt::format(" {}:{}", i, c.primitives[i]);
                }
                Log(fmt::format("render probe: frame {} ({}x{}), per frame {:.1f} draws ({:.1f} with a shader not in the library; dma {} immediate {} auto {}, {:.0f} indices), "
                    "{:.1f} shader loads ({} immediate), {:.1f} events, {:.0f} register packets; primitives{}; shaders {} found, {} not",
                    frame, width, height, double(c.draws) / frames, double(c.drawsUnmatched) / frames, c.drawsDma, c.drawsImmediate, c.drawsAuto,
                    double(c.indices) / frames, double(c.loads) / frames, c.loadsImmediate, double(c.events) / frames,
                    double(c.registerPackets) / frames, primitives, m_matched, m_unmatched));
                m_counts = {};
                m_lastFrame = frame;
            }
            DaoDekoPresent(frame);
        }

    private:
        // Where the first instructions of `code` (up to 8 dwords) are in the game's image.
        static std::string InImage(const uint32_t* code, uint32_t dwords)
        {
            using dao::kernel::g_memory;
            using dao::kernel::g_build;
            const DaoBuildInfo& build = g_build.info;
            const uint8_t* image = g_memory.Translate<uint8_t>(build.imageBase);
            const size_t length = std::min(dwords, 8u) * 4;
            std::string places;
            const uint8_t* at = image;
            const uint8_t* end = image + build.imageSize;
            for (int found = 0; found < 4 && at < end;)
            {
                const void* hit = memmem(at, size_t(end - at), code, length);
                if (!hit)
                    break;
                places += fmt::format(" {:08X}", g_memory.ToGuest(hit));
                at = static_cast<const uint8_t*>(hit) + 4;
                found++;
            }
            return places.empty() ? ", not in the image" : ", in the image at" + places;
        }

        static void Log(const std::string& text) { DaoLog(text.c_str()); }

        fs::path m_unmatchedDir;
        std::unordered_map<uint64_t, std::string> m_library;
        std::unordered_set<uint64_t> m_seen;
        uint32_t m_matched = 0, m_unmatched = 0;
        bool m_vertexKnown = true, m_pixelKnown = true;   // the last loaded of each stage
        Counts m_counts;
        uint64_t m_lastFrame = 0;
    };
}

void DaoStartRenderProbe(const fs::path& root)
{
    static RenderProbe probe(root);
    dao::gpu::SetRenderSink(&probe);
}
