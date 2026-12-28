// DAO's shader library for the console: one file with everything the renderer needs per shader,
// from dao_hlsl's containers (<out>/bin) and dao_spirv.sh's SPIR-V and GLSL (<out>/spv, glsl).
//
//   dao_pack <out>   ->   <out>/dao_shaders.lib
//
// Little-endian: "DAOSHLB1", u32 entry count; per entry
//   u64 key (dao_microcode.h), u64 XXH3 of the container, u8 pixel, u8 discards, u16 0,
//   u32 pixel outputs (PixelShaderOutputs), u32 vertex elements, then each as u16 fetch
//   instruction, u8 usage, u8 usage index; u32 samplers, then each as u16 register, u16
//   D3DXPARAMETER_TYPE; then four blocks, each a u32 size and its bytes: the microcode (host
//   order, as in the container), the SPIR-V, the GLSL, the container's name.
// Shaders the earlier steps couldn't translate are left out (and listed).
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "shader.h"
#include "dao_microcode.h"

namespace fs = std::filesystem;

namespace
{
    std::vector<uint8_t> ReadFile(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
    }

    struct Writer
    {
        std::vector<uint8_t> bytes;

        void Raw(const void* data, size_t size)
        {
            const auto* p = static_cast<const uint8_t*>(data);
            bytes.insert(bytes.end(), p, p + size);
        }
        template<typename T> void Put(T value) { Raw(&value, sizeof(value)); }
        void Block(const void* data, size_t size)
        {
            Put(uint32_t(size));
            Raw(data, size);
        }
    };
}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "usage: dao_pack <out>\n");
        return 1;
    }
    const fs::path out = argv[1];
    std::ifstream index(out / "index.txt");
    Writer writer;
    writer.Raw("DAOSHLB1", 8);
    writer.Put(uint32_t(0)); // the count, set at the end

    uint32_t packed = 0, missing = 0;
    std::map<uint64_t, std::string> glslByKey; // keys shared by containers whose GLSL differs
    std::string line;
    while (std::getline(index, line))
    {
        std::istringstream fields(line);
        std::string keyText, stage, name;
        if (!(fields >> keyText >> stage >> name))
            continue;
        const uint64_t key = std::stoull(keyText, nullptr, 16);
        const std::vector<uint8_t> container = ReadFile(out / "bin" / name);
        const std::vector<uint8_t> spirv = ReadFile(out / "spv" / (name + ".spv"));
        const std::vector<uint8_t> glslBytes = ReadFile(out / "glsl" / (name + ".glsl"));
        if (container.size() < sizeof(ShaderContainer) || spirv.empty() || glslBytes.empty())
        {
            printf("%s: no SPIR-V or GLSL, left out\n", name.c_str());
            missing++;
            continue;
        }
        const std::string glsl(glslBytes.begin(), glslBytes.end());
        if (auto [it, inserted] = glslByKey.emplace(key, glsl); !inserted)
        {
            if (it->second != glsl)
                printf("%s: key %016llx already packed with other GLSL; the first one is used\n", name.c_str(),
                    (unsigned long long)key);
            continue;
        }

        const auto* header = reinterpret_cast<const ShaderContainer*>(container.data());
        const auto* shader = reinterpret_cast<const Shader*>(container.data() + header->shaderOffset);
        const bool pixel = stage == "ps";
        const uint32_t codeOffset = header->virtualSize + shader->physicalOffset;
        std::vector<uint32_t> code(shader->size / 4);
        for (size_t i = 0; i < code.size(); i++)
            code[i] = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(container.data() + codeOffset + i * 4));

        writer.Put(key);
        writer.Put(uint64_t(XXH3_64bits(container.data(), container.size())));
        writer.Put(uint8_t(pixel));
        writer.Put(uint8_t(glsl.find("discard") != std::string::npos));
        writer.Put(uint16_t(0));
        writer.Put(uint32_t(pixel ? uint32_t(reinterpret_cast<const PixelShader*>(shader)->outputs) : 0));

        if (pixel)
            writer.Put(uint32_t(0));
        else
        {
            const auto* vertexShader = reinterpret_cast<const VertexShader*>(shader);
            writer.Put(uint32_t(vertexShader->vertexElementCount));
            for (uint32_t i = 0; i < vertexShader->vertexElementCount; i++)
            {
                union
                {
                    VertexElement element;
                    uint32_t value;
                };
                value = vertexShader->vertexElementsAndInterpolators[vertexShader->field18 + i];
                writer.Put(uint16_t(element.address));
                writer.Put(uint8_t(element.usage));
                writer.Put(uint8_t(element.usageIndex));
            }
        }

        // Samplers from the constant table: register and D3DXPARAMETER_TYPE.
        const auto* table = reinterpret_cast<const ConstantTableContainer*>(container.data() + header->constantTableOffset);
        const uint8_t* tableData = reinterpret_cast<const uint8_t*>(&table->constantTable);
        std::vector<std::pair<uint16_t, uint16_t>> samplers;
        for (uint32_t i = 0; i < table->constantTable.constants; i++)
        {
            const auto* info = reinterpret_cast<const ConstantInfo*>(tableData + table->constantTable.constantInfo + i * sizeof(ConstantInfo));
            if (info->registerSet != RegisterSet::Sampler)
                continue;
            const auto* type = reinterpret_cast<const TypeInfo*>(tableData + info->typeInfo);
            for (uint16_t r = 0; r < info->registerCount; r++)
                samplers.emplace_back(uint16_t(info->registerIndex + r), uint16_t(type->parameterType.get()));
        }
        writer.Put(uint32_t(samplers.size()));
        for (const auto& [reg, type] : samplers)
        {
            writer.Put(reg);
            writer.Put(type);
        }

        writer.Block(code.data(), code.size() * 4);
        writer.Block(spirv.data(), spirv.size());
        writer.Block(glsl.data(), glsl.size());
        writer.Block(name.data(), name.size());
        packed++;
    }

    std::memcpy(writer.bytes.data() + 8, &packed, 4);
    std::ofstream(out / "dao_shaders.lib", std::ios::binary)
        .write(reinterpret_cast<const char*>(writer.bytes.data()), std::streamsize(writer.bytes.size()));
    printf("%u shaders packed (%zu KB), %u left out\n", packed, writer.bytes.size() / 1024, missing);
    return 0;
}
