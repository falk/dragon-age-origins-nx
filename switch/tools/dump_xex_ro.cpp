// Decrypts an Xbox 360 default.xex via XenonUtils and dumps the flat image bytes
// plus section/import metadata for switch/post_codegen.py (ro_constants pass).
//
// Usage: dump_xex_ro <default.xex> <out_image.bin> <out_image.json> [default.xexp]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "image.h"
#include "xex.h"
#include "xex_patcher.h"

namespace {

uint16_t ReadLe16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t ReadLe32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

const void* GetOptHeaderPtr(const uint8_t* module, uint32_t headerId) {
    const auto* header = reinterpret_cast<const Xex2Header*>(module);
    for (uint32_t i = 0; i < header->headerCount; ++i) {
        const auto& opt = reinterpret_cast<const Xex2OptHeader*>(header + 1)[i];
        if (opt.key == headerId) {
            if ((headerId & 0xFF) == 0) {
                return &opt.value;
            }
            return module + opt.offset;
        }
    }
    return nullptr;
}

std::string EscapeJson(const char* raw, size_t maxLen) {
    size_t len = 0;
    while (len < maxLen && raw[len] != '\0') {
        ++len;
    }
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        std::fprintf(stderr, "usage: %s <default.xex> <out_image.bin> <out_image.json> [default.xexp]\n", argv[0]);
        return 2;
    }

    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "dump_xex_ro: cannot open %s\n", argv[1]);
        return 1;
    }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.empty()) {
        std::fprintf(stderr, "dump_xex_ro: empty input %s\n", argv[1]);
        return 1;
    }

    if (argc == 5) {
        std::ifstream pin(argv[4], std::ios::binary);
        if (!pin) {
            std::fprintf(stderr, "dump_xex_ro: cannot open patch %s\n", argv[4]);
            return 1;
        }
        std::vector<uint8_t> patch((std::istreambuf_iterator<char>(pin)), std::istreambuf_iterator<char>());
        std::vector<uint8_t> patched;
        const auto res = XexPatcher::apply(raw.data(), raw.size(), patch.data(), patch.size(), patched, false);
        if (res != XexPatcher::Result::Success || patched.empty()) {
            std::fprintf(stderr, "dump_xex_ro: XexPatcher::apply failed (%d)\n", int(res));
            return 1;
        }
        raw = std::move(patched);
    }

    Image image = Xex2LoadImage(raw.data(), raw.size());
    if (!image.data || image.size == 0) {
        std::fprintf(stderr, "dump_xex_ro: Xex2LoadImage failed on %s\n", argv[1]);
        return 1;
    }

    {
        std::ofstream binOut(argv[2], std::ios::binary | std::ios::trunc);
        if (!binOut) {
            std::fprintf(stderr, "dump_xex_ro: cannot write %s\n", argv[2]);
            return 1;
        }
        binOut.write(reinterpret_cast<const char*>(image.data.get()), image.size);
        if (!binOut) {
            std::fprintf(stderr, "dump_xex_ro: failed writing %s\n", argv[2]);
            return 1;
        }
    }

    const uint8_t* basePtr = image.data.get();
    const uint32_t peOffset = ReadLe32(basePtr + 0x3C);
    const uint8_t* ntPtr = basePtr + peOffset;
    const uint16_t numSections = ReadLe16(ntPtr + 4 + 2);
    const uint16_t optHeaderSize = ReadLe16(ntPtr + 4 + 16);
    const uint8_t* secPtr = ntPtr + 4 + 20 + optHeaderSize;

    std::vector<uint32_t> importAddrs;
    const auto* imports =
        reinterpret_cast<const Xex2ImportHeader*>(GetOptHeaderPtr(raw.data(), XEX_HEADER_IMPORT_LIBRARIES));
    if (imports != nullptr) {
        std::vector<std::string_view> stringTable;
        const auto* pStrTable = reinterpret_cast<const char*>(imports + 1);
        size_t paddedOffset = 0;
        for (uint32_t i = 0; i < imports->numImports; ++i) {
            stringTable.emplace_back(pStrTable + paddedOffset);
            paddedOffset += ((stringTable.back().length() + 1) + 3) & ~size_t(3);
        }
        const auto* library = reinterpret_cast<const Xex2ImportLibrary*>(
            reinterpret_cast<const char*>(imports) + sizeof(Xex2ImportHeader) + imports->sizeOfStringTable);
        for (size_t i = 0; i < stringTable.size(); ++i) {
            const auto* descriptors = reinterpret_cast<const Xex2ImportDescriptor*>(library + 1);
            for (uint32_t im = 0; im < library->numberOfImports; ++im) {
                importAddrs.push_back(static_cast<uint32_t>(descriptors[im].firstThunk));
            }
            library = reinterpret_cast<const Xex2ImportLibrary*>(
                reinterpret_cast<const char*>(library + 1) +
                library->numberOfImports * sizeof(Xex2ImportDescriptor));
        }
    }

    std::ofstream jsonOut(argv[3], std::ios::trunc);
    if (!jsonOut) {
        std::fprintf(stderr, "dump_xex_ro: cannot write %s\n", argv[3]);
        return 1;
    }

    jsonOut << "{\n";
    jsonOut << "  \"base\": " << static_cast<uint64_t>(image.base) << ",\n";
    jsonOut << "  \"size\": " << image.size << ",\n";
    jsonOut << "  \"sections\": [\n";
    for (uint16_t i = 0; i < numSections; ++i) {
        const uint8_t* s = secPtr + static_cast<size_t>(i) * 40;
        const uint32_t virtSize = ReadLe32(s + 8);
        const uint32_t virtAddr = ReadLe32(s + 12);
        const uint32_t rawSize = ReadLe32(s + 16);
        const uint32_t chars = ReadLe32(s + 36);
        const bool isRo = (chars & 0x80000000u) == 0;  // !IMAGE_SCN_MEM_WRITE
        jsonOut << "    {"
                << "\"name\": \"" << EscapeJson(reinterpret_cast<const char*>(s), 8) << "\", "
                << "\"va\": " << (static_cast<uint64_t>(image.base) + static_cast<uint64_t>(virtAddr)) << ", "
                << "\"size\": " << virtSize << ", "
                << "\"raw_size\": " << rawSize << ", "
                << "\"chars\": " << chars << ", "
                << "\"ro\": " << (isRo ? "true" : "false")
                << "}" << (i + 1 < numSections ? "," : "") << "\n";
    }
    jsonOut << "  ],\n";
    jsonOut << "  \"import_addrs\": [";
    for (size_t i = 0; i < importAddrs.size(); ++i) {
        if (i) {
            jsonOut << ",";
        }
        jsonOut << importAddrs[i];
    }
    jsonOut << "]\n}\n";

    if (!jsonOut) {
        std::fprintf(stderr, "dump_xex_ro: failed writing %s\n", argv[3]);
        return 1;
    }
    return 0;
}
