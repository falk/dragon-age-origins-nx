// D3D's own shaders (blits, resolves, clears) for the deko3d renderer's library, on the PC.
//
// Besides the game's shaders (shaders.erf, dao_hlsl), the Xbox 360 D3D runtime loads a few of
// its own: the textured quad of a StretchRect, the resolve and clear helpers. They have no
// container, only microcode, so the console saves each one it can't find in the library as
// <dir>/{vs,ps}_<key>.bin (big-endian words, as IM_LOAD loads them). This wraps each in a
// container of the 2008 format, the kind XenosRecomp reads:
//   - a vertex element per vertex fetch, at its instruction: the first one POSITION0, the rest
//     TEXCOORD0.. (the renderer takes format, offset and stride from the patched fetch);
//   - 16 interpolators: export k of the vertex shader is TEXCOORDk, which the pixel shader
//     reads in register k (as D3D links them);
//   - a constant table with one float4 array "C" over every register and a Sampler2D "sN"
//     per texture fetch constant N.
// Then it translates each as dao_hlsl does (<out>/bin, <out>/hlsl) and appends to
// <out>/index.txt, so run it after dao_hlsl and before dao_spirv.sh.
//
//   dao_builtins <dir with the .bin> <out> <shader_common.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>

#include "shader_recompiler.h"
#include "dao_microcode.h"

namespace fs = std::filesystem;

namespace
{
    constexpr uint32_t kInterpolators = 16;

    struct Fetches
    {
        std::vector<uint32_t> vertex;  // instruction addresses of the vertex fetches
        std::set<uint32_t> textures;   // texture fetch constants
    };

    // The exec clauses' instructions, as in dao_microcode.h (Xenia's ucode.h layouts).
    Fetches FindFetches(const std::vector<uint32_t>& code)
    {
        Fetches fetches;
        const uint32_t slots = uint32_t(code.size() / 3);
        uint32_t controlFlowEnd = slots;
        for (uint32_t pair = 0; pair < controlFlowEnd && pair < slots; pair++)
        {
            const uint32_t* d = code.data() + pair * 3;
            const uint64_t words[2] = {
                d[0] | uint64_t(d[1] & 0xFFFF) << 32,
                ((d[1] >> 16) | (d[2] << 16)) | uint64_t(d[2] >> 16) << 32,
            };
            for (const uint64_t cf : words)
            {
                const uint32_t opcode = uint32_t(cf >> 44) & 0xF;
                if (!((opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14))
                    continue;
                const uint32_t address = uint32_t(cf) & 0xFFF;
                const uint32_t count = uint32_t(cf >> 12) & 0x7;
                const uint32_t sequence = uint32_t(cf >> 16) & 0xFFF;
                if (count && address < controlFlowEnd)
                    controlFlowEnd = address;
                for (uint32_t i = 0; i < count && address + i < slots; i++)
                {
                    if (!(sequence & (1u << (i * 2))))
                        continue;
                    const uint32_t d0 = code[(address + i) * 3];
                    if ((d0 & 0x1F) == 0)
                        fetches.vertex.push_back(address + i);
                    else if ((d0 & 0x1F) == 1)
                        fetches.textures.insert((d0 >> 20) & 0x1F);
                }
            }
        }
        return fetches;
    }

    struct Writer
    {
        std::vector<uint8_t> bytes;

        uint32_t Size() const { return uint32_t(bytes.size()); }
        void Put32(uint32_t value)
        {
            for (int shift = 24; shift >= 0; shift -= 8)
                bytes.push_back(uint8_t(value >> shift));
        }
        void Put16(uint16_t value)
        {
            bytes.push_back(uint8_t(value >> 8));
            bytes.push_back(uint8_t(value));
        }
        void Set32(uint32_t at, uint32_t value)
        {
            for (int i = 0; i < 4; i++)
                bytes[at + i] = uint8_t(value >> (24 - i * 8));
        }
        void Align(uint32_t alignment)
        {
            while (bytes.size() % alignment)
                bytes.push_back(0);
        }
    };

    // code: big-endian bytes as loaded; words: the same in host order.
    std::vector<uint8_t> MakeContainer(const std::vector<uint8_t>& code, const std::vector<uint32_t>& words, bool pixel)
    {
        const Fetches fetches = FindFetches(words);
        Writer w;
        for (int i = 0; i < 9; i++)
            w.Put32(0);  // ShaderContainer, filled in at the end

        // Constant table: the container's size word, then D3DXSHADER_CONSTANTTABLE, whose offsets
        // count from its own start.
        const uint32_t tableOffset = w.Size();
        w.Put32(0);
        const uint32_t table = w.Size();
        const uint32_t constants = 1 + uint32_t(fetches.textures.size());
        w.Put32(28);  // size of the header
        w.Put32(0);   // creator
        w.Put32(pixel ? 0xFFFF0300 : 0xFFFE0300);
        w.Put32(constants);
        w.Put32(28);  // constant infos right after the header
        w.Put32(0);
        w.Put32(0);
        const uint32_t infos = w.Size();
        for (uint32_t i = 0; i < constants; i++)
            for (int j = 0; j < 5; j++)
                w.Put32(0);
        const uint32_t float4Type = w.Size() - table;
        w.Put16(uint16_t(ParameterClass::Vector));
        w.Put16(uint16_t(ParameterType::Float));
        w.Put16(1);
        w.Put16(4);
        w.Put16(256);
        w.Put16(0);
        w.Put32(0);
        const uint32_t samplerType = w.Size() - table;
        w.Put16(uint16_t(ParameterClass::Object));
        w.Put16(uint16_t(ParameterType::Sampler2D));
        w.Put16(1);
        w.Put16(1);
        w.Put16(1);
        w.Put16(0);
        w.Put32(0);

        auto putName = [&](const std::string& name) {
            const uint32_t at = w.Size() - table;
            w.bytes.insert(w.bytes.end(), name.begin(), name.end());
            w.bytes.push_back(0);
            return at;
        };
        auto setInfo = [&](uint32_t i, uint32_t name, RegisterSet set, uint16_t index, uint16_t count, uint32_t type) {
            const uint32_t at = infos + i * 20;
            w.Set32(at, name);
            w.Set32(at + 4, uint32_t(set) << 16 | index);
            w.Set32(at + 8, uint32_t(count) << 16);
            w.Set32(at + 12, type);
        };
        setInfo(0, putName("C"), RegisterSet::Float4, 0, 256, float4Type);
        uint32_t i = 1;
        for (const uint32_t slot : fetches.textures)
            setInfo(i++, putName("s" + std::to_string(slot)), RegisterSet::Sampler, uint16_t(slot), 1, samplerType);
        w.Align(4);
        w.Set32(tableOffset, w.Size() - table);

        // Shader: offset and size of the code, the position register of a pixel shader (none),
        // the interpolators; a vertex shader's elements first.
        const uint32_t shaderOffset = w.Size();
        w.Put32(0);                                  // physicalOffset
        w.Put32(uint32_t(code.size()));
        w.Put32(0);
        w.Put32(pixel ? 0xFF00 : 0);                 // no register gets the pixel position
        w.Put32(0);
        w.Put32(kInterpolators << 5);
        if (pixel)
        {
            w.Put32(0);
            w.Put32(PIXEL_SHADER_OUTPUT_COLOR0);
            for (uint32_t k = 0; k < kInterpolators; k++)
                w.Put32(k | uint32_t(DeclUsage::TexCoord) << 4 | k << 8);
        }
        else
        {
            w.Put32(0);
            w.Put32(uint32_t(fetches.vertex.size()));
            w.Put32(0);
            for (size_t e = 0; e < fetches.vertex.size(); e++)
            {
                const DeclUsage usage = e == 0 ? DeclUsage::Position : DeclUsage::TexCoord;
                const uint32_t usageIndex = e == 0 ? 0 : uint32_t(e - 1);
                w.Put32(fetches.vertex[e] | uint32_t(usage) << 12 | usageIndex << 16);
            }
            for (uint32_t k = 0; k < kInterpolators; k++)
                w.Put32(k | uint32_t(DeclUsage::TexCoord) << 4 | k << 8);
        }
        w.Align(16);

        const uint32_t virtualSize = w.Size();
        w.bytes.insert(w.bytes.end(), code.begin(), code.end());
        w.Set32(0, pixel ? 0x102A1100 : 0x102A1101);
        w.Set32(4, virtualSize);
        w.Set32(8, uint32_t(code.size()));
        w.Set32(16, tableOffset);
        w.Set32(20, 0);  // no definition table
        w.Set32(24, shaderOffset);
        return w.bytes;
    }

    // The Xenos links interpolators by register; the translated shaders link them by semantic, and a game pixel
    // shader may read register k as COLORk (screenspace.psh, which D3D's clear-by-draw pairs with its own vertex
    // shader: the distortion map came out black instead of the neutral clear color, and the distortion pass shifted
    // the scene). Export k is TEXCOORDk here, so it is copied to COLORk too, before each return of main.
    void AliasColors(std::string& hlsl)
    {
        std::string copies;
        for (int k = 0; k < 6; k++)
            copies += fmt::format("oColor{0} = oTexCoord{0}; ", k);
        size_t at = hlsl.find("void main(");
        while (at != std::string::npos && (at = hlsl.find("\treturn;", at)) != std::string::npos)
        {
            hlsl.insert(at + 1, copies);
            at += 1 + copies.size() + 7;
        }
    }

    std::string ReadText(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    }
}

int main(int argc, char** argv)
{
    if (argc != 4)
    {
        fprintf(stderr, "usage: dao_builtins <dir with the .bin> <out> <shader_common.h>\n");
        return 1;
    }
    const fs::path out = argv[2];
    fs::create_directories(out / "bin");
    fs::create_directories(out / "hlsl");
    const std::string include = ReadText(argv[3]);
    std::ofstream index(out / "index.txt", std::ios::app);

    std::vector<fs::path> dumps;
    for (const auto& file : fs::directory_iterator(argv[1]))
    {
        const std::string name = file.path().filename().string();
        if ((name.starts_with("vs_") || name.starts_with("ps_")) && name.ends_with(".bin"))
            dumps.push_back(file.path());
    }
    std::sort(dumps.begin(), dumps.end());

    int translated = 0, failed = 0;
    for (const fs::path& path : dumps)
    {
        const std::string text = ReadText(path);
        const std::vector<uint8_t> code(text.begin(), text.end());
        const bool pixel = path.filename().string().starts_with("ps_");
        if (code.empty() || code.size() % 12)
        {
            printf("%s: not whole instructions\n", path.filename().c_str());
            failed++;
            continue;
        }
        std::vector<uint32_t> words(code.size() / 4);
        for (size_t i = 0; i < words.size(); i++)
            words[i] = uint32_t(code[i * 4]) << 24 | code[i * 4 + 1] << 16 | code[i * 4 + 2] << 8 | code[i * 4 + 3];
        const uint64_t key = dao::shaders::ShaderKey(words, pixel);
        const std::string name = fmt::format("d3d_{:016x}.{}.fxo", key, pixel ? "psh" : "vsh");

        const std::vector<uint8_t> container = MakeContainer(code, words, pixel);
        std::ofstream(out / "bin" / name, std::ios::binary)
            .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
        try
        {
            ShaderRecompiler recompiler;
            recompiler.jumpsLinear = true;
            recompiler.recompile(container.data(), include);
            if (!pixel)
                AliasColors(recompiler.out);
            std::ofstream(out / "hlsl" / (name + ".hlsl")) << recompiler.out;
            index << fmt::format("{:016x} {} {}\n", key, pixel ? "ps" : "vs", name);
            translated++;
        }
        catch (const std::exception& e)
        {
            printf("%s: %s\n", name.c_str(), e.what());
            failed++;
        }
    }
    printf("%d translated, %d failed, of %zu\n", translated, failed, dumps.size());
    return failed ? 2 : 0;
}
