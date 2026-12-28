#pragma once
// Identifies a Xenos shader by its microcode, the same way on the PC (dao_hlsl, from the
// containers in shaders.erf) and on the console (from the IM_LOAD packets of the ring).
//
// D3D rewrites a vertex shader's fetch instructions for each vertex declaration and its
// strides (fetch constant, offset, stride, format), and replaces the exports of interpolators
// the pixel shader doesn't read with a no-op (C8000000 00000000 02000000; seen on the
// Scaleform shaders), so the microcode it loads differs from the container's. The key blanks
// every vertex fetch, every interpolator export and that no-op (3 dwords each). The
// layouts follow Xenia's src/xenia/gpu/ucode.h (BSD-3-Clause, Copyright Ben Vanik and the
// Xenia contributors): control flow in pairs packed into 3 dwords at the start, exec clauses
// with a 12-bit address and a 3-bit count of 3-dword instructions, and two `sequence` bits per
// instruction, the low one set for fetches; fetch opcode 0 is a vertex fetch.
#include <cstdint>
#include <span>
#include <vector>

#ifndef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#endif
#include <xxhash.h>

namespace dao::shaders
{
    // Host-order microcode -> the same with what D3D patches blanked. Microcode the control
    // flow can't be followed through comes back as it is.
    inline std::vector<uint32_t> MaskPatchedInstructions(std::span<const uint32_t> code)
    {
        std::vector<uint32_t> masked(code.begin(), code.end());
        const uint32_t slots = uint32_t(code.size() / 3);
        uint32_t controlFlowEnd = slots; // the first exec's address: instructions start there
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
                const bool exec = (opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14;
                if (!exec)
                    continue;
                const uint32_t address = uint32_t(cf) & 0xFFF;
                const uint32_t count = uint32_t(cf >> 12) & 0x7;
                const uint32_t sequence = uint32_t(cf >> 16) & 0xFFF;
                if (count && address < controlFlowEnd)
                    controlFlowEnd = address;
                for (uint32_t i = 0; i < count; i++)
                {
                    const uint32_t slot = address + i;
                    if (slot >= slots)
                        continue;
                    const uint32_t* instruction = code.data() + slot * 3;
                    const bool fetch = sequence & (1u << (i * 2));
                    // ALU: export_data is bit 15 of the first dword, the destination bits 0:5.
                    const bool interpolatorExport = !fetch && (instruction[0] & 0x8000) && (instruction[0] & 0x3F) < 16;
                    const bool nulledExport = !fetch && instruction[0] == 0xC8000000 && instruction[1] == 0 &&
                        instruction[2] == 0x02000000;
                    if ((fetch && (instruction[0] & 0x1F) == 0) || interpolatorExport || nulledExport)
                    {
                        masked[slot * 3] = 0;
                        masked[slot * 3 + 1] = 0;
                        masked[slot * 3 + 2] = 0;
                    }
                }
            }
        }
        return masked;
    }

    // The library key: XXH3 of the masked microcode, with the stage in the seed.
    inline uint64_t ShaderKey(std::span<const uint32_t> code, bool pixel)
    {
        const std::vector<uint32_t> masked = pixel ? std::vector<uint32_t>(code.begin(), code.end())
                                                   : MaskPatchedInstructions(code);
        return XXH3_64bits_withSeed(masked.data(), masked.size() * 4, pixel ? 1 : 0);
    }
}
