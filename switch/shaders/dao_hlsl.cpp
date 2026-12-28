// DAO's shaders to HLSL for the deko3d renderer, on the PC.
//
// The game keeps every shader in packages/core/data/shaders.erf: an ERF V2.1 archive of
// zlib-compressed .fxo files, each a Xenos shader container of the 2008 format (0x102A1100
// pixel, 0x102A1101 vertex). This writes each container as it is (<out>/bin/<name>) and its
// HLSL from XenosRecomp's translator (<out>/hlsl/<name>.hlsl), and <out>/index.txt: one line
// per container, "<key> <ps|vs> <name>", the key the console computes from IM_LOAD
// (dao_microcode.h). dao_spirv.sh then compiles the HLSL.
//
//   dao_hlsl <shaders.erf> <out> <shader_common.h>
#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

#include "shader_recompiler.h"
#include "dao_microcode.h"

namespace fs = std::filesystem;

namespace
{
    struct Entry
    {
        std::string name;
        uint32_t offset, packedSize, size;
    };

    uint32_t Le32(const std::vector<uint8_t>& data, size_t at)
    {
        uint32_t value;
        memcpy(&value, data.data() + at, 4);
        return value;
    }

    // ERF V2.1: "ERF V2.1" in UTF-8, the entry count at 0x10, entries from 0x20 of 44 bytes
    // (a 32-byte name, then offset, packed size and unpacked size).
    std::vector<Entry> ReadErf(const std::vector<uint8_t>& data)
    {
        std::vector<Entry> entries;
        if (data.size() < 0x20 || memcmp(data.data(), "ERF V2.1", 8) != 0)
            return entries;
        const uint32_t count = Le32(data, 0x10);
        for (uint32_t i = 0; i < count && 0x20 + (i + 1) * 44 <= data.size(); i++)
        {
            const size_t at = 0x20 + i * 44;
            Entry entry;
            entry.name.assign(reinterpret_cast<const char*>(data.data() + at), strnlen(reinterpret_cast<const char*>(data.data() + at), 32));
            entry.offset = Le32(data, at + 32);
            entry.packedSize = Le32(data, at + 36);
            entry.size = Le32(data, at + 40);
            entries.push_back(entry);
        }
        return entries;
    }

    uint32_t Be32(const std::vector<uint8_t>& data, size_t at)
    {
        return uint32_t(data[at]) << 24 | data[at + 1] << 16 | data[at + 2] << 8 | data[at + 3];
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
        fprintf(stderr, "usage: dao_hlsl <shaders.erf> <out> <shader_common.h>\n");
        return 1;
    }
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<uint8_t> erf(std::istreambuf_iterator<char>(file), {});
    const std::vector<Entry> entries = ReadErf(erf);
    if (entries.empty())
    {
        fprintf(stderr, "%s: not an ERF V2.1 archive\n", argv[1]);
        return 1;
    }
    const fs::path out = argv[2];
    fs::create_directories(out / "bin");
    fs::create_directories(out / "hlsl");
    const std::string include = ReadText(argv[3]);
    std::ofstream index(out / "index.txt");

    int translated = 0, failed = 0;
    for (const Entry& entry : entries)
    {
        std::vector<uint8_t> container(entry.size);
        uLongf size = entry.size;
        if (uint64_t(entry.offset) + entry.packedSize > erf.size() ||
            uncompress(container.data(), &size, erf.data() + entry.offset, entry.packedSize) != Z_OK ||
            size != entry.size || size < 4)
        {
            printf("%s: bad entry\n", entry.name.c_str());
            failed++;
            continue;
        }
        std::ofstream(out / "bin" / entry.name, std::ios::binary)
            .write(reinterpret_cast<const char*>(container.data()), std::streamsize(size));

        const uint32_t magic = uint32_t(container[0]) << 24 | container[1] << 16 | container[2] << 8 | container[3];
        if ((magic & 0xFFFFFFFE) != 0x102A1100)
        {
            printf("%s: container %08X, not format 2008\n", entry.name.c_str(), magic);
            failed++;
            continue;
        }
        const auto* header = reinterpret_cast<const ShaderContainer*>(container.data());
        const auto* shader = reinterpret_cast<const Shader*>(container.data() + header->shaderOffset);
        const uint32_t codeOffset = header->virtualSize + shader->physicalOffset;
        if (uint64_t(codeOffset) + shader->size <= size)
        {
            std::vector<uint32_t> code(shader->size / 4);
            for (size_t i = 0; i < code.size(); i++)
                code[i] = Be32(container, codeOffset + i * 4);
            const bool pixel = (magic & 1) == 0;
            index << fmt::format("{:016x} {} {}\n", dao::shaders::ShaderKey(code, pixel), pixel ? "ps" : "vs", entry.name);
        }

        try
        {
            ShaderRecompiler recompiler;
            recompiler.jumpsLinear = true;   // forward jumps as if blocks (uam needs them)
            recompiler.recompile(container.data(), include);
            std::ofstream(out / "hlsl" / (entry.name + ".hlsl")) << recompiler.out;
            translated++;
        }
        catch (const std::exception& e)
        {
            printf("%s: %s\n", entry.name.c_str(), e.what());
            failed++;
        }
    }
    printf("%d translated, %d failed, of %zu\n", translated, failed, entries.size());
    return failed ? 2 : 0;
}
