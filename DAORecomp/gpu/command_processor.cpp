#include "stdafx.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "gpu/command_processor.h"
#include "gpu/video.h"
#include "gpu/xenia_host.h"
#include "kernel/memory.h"
#include "kernel/thread.h"

using namespace dao::kernel;

namespace dao::gpu
{
    namespace
    {
        enum : uint32_t
        {
            PM4_ME_INIT = 0x48,
            PM4_NOP = 0x10,
            PM4_INDIRECT_BUFFER_PFP = 0x37,
            PM4_INDIRECT_BUFFER = 0x3F,
            PM4_WAIT_REG_MEM = 0x3C,
            PM4_REG_RMW = 0x21,
            PM4_COND_WRITE = 0x45,
            PM4_EVENT_WRITE = 0x46,
            PM4_EVENT_WRITE_SHD = 0x58,
            PM4_EVENT_WRITE_EXT = 0x5A, // 0x59 is EVENT_WRITE_CFL (xenos.h)
            PM4_EVENT_WRITE_ZPD = 0x5B,
            PM4_MEM_WRITE = 0x3D,
            PM4_INTERRUPT = 0x54,
            PM4_SET_CONSTANT = 0x2D,
            PM4_SET_CONSTANT2 = 0x55,
            PM4_LOAD_ALU_CONSTANT = 0x2F,
            PM4_SET_SHADER_CONSTANTS = 0x56,
            PM4_SET_BIN_MASK = 0x50,
            PM4_SET_BIN_SELECT = 0x51,
            PM4_SET_BIN_MASK_LO = 0x60,
            PM4_SET_BIN_MASK_HI = 0x61,
            PM4_SET_BIN_SELECT_LO = 0x62,
            PM4_SET_BIN_SELECT_HI = 0x63,
            PM4_DRAW_INDX = 0x22,
            PM4_DRAW_INDX_2 = 0x36,
            PM4_IM_LOAD = 0x27,
            PM4_IM_LOAD_IMMEDIATE = 0x2B,
            PM4_XE_SWAP = 0x64, // written by our VdSwap (same convention as Xenia)
        };

        // Predicated tiling: D3D submits a frame's commands once per tile, between
        // SET_BIN_SELECTs; packets with the predicate bit run only for the bins they're
        // for. Without this every tile repeated the frame's swap, and the swap count
        // D3D's fences read ran ahead of its own frame count (as in Xenia's
        // pm4_command_processor_implement.h, BSD-3-Clause, Copyright Ben Vanik and
        // the Xenia contributors).
        std::atomic<SwapHook> s_swapHook{ nullptr };
        RenderSink* s_sink = nullptr;
        std::thread::id s_ringThread;  // the command processor's thread

        uint64_t s_binMask = 0xFFFFFFFFull;
        uint64_t s_binSelect = 0xFFFFFFFFull;

        std::array<std::atomic<uint32_t>, kRegisterCount> s_registers{};
        static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t), "RegisterMirror reads the atomics as plain words");

        void NoteWritten(uint32_t first, uint32_t count)
        {
            if (s_sink)
                s_sink->RegistersWritten(first, count);
        }

        std::mutex s_wakeMutex;
        std::condition_variable s_wake;
        std::atomic<uint32_t> s_writePointer{ 0 };
        uint32_t s_readPointer = 0;
        uint32_t s_ringBase = 0;   // physical
        uint32_t s_ringDwords = 0;

        std::atomic<uint64_t> s_framesPresented{ 0 };
        std::atomic<bool> s_started{ false };

        bool s_traceOpcodes = false;
        int s_tracePackets = 0; // DAO_GPU_TRACE=2: log this many packets in full
        std::array<bool, 128> s_seenOpcodes{};

        u32* Physical(uint32_t address)
        {
            return g_memory.Translate<u32>(0xA0000000u | (address & 0x1FFFFFFCu));
        }

        // Applies the Xenos endian mode (low 2 bits of GPU addresses) to a value.
        uint32_t GpuSwap(uint32_t value, uint32_t endian)
        {
            switch (endian & 3)
            {
            case 1: return ((value & 0x00FF00FFu) << 8) | ((value >> 8) & 0x00FF00FFu);
            case 2: return _byteswap_ulong(value);
            case 3: return (value << 16) | (value >> 16);
            default: return value;
            }
        }

        // Stores a GPU-side value: raw (host-order) store of the endian-swapped value.
        void GpuStore(uint32_t address, uint32_t value)
        {
            *reinterpret_cast<uint32_t*>(Physical(address)) = GpuSwap(value, address & 3);
        }

        uint32_t GpuLoad(uint32_t address)
        {
            return GpuSwap(*reinterpret_cast<const uint32_t*>(Physical(address)), address & 3);
        }

        void WriteRegister(uint32_t index, uint32_t value)
        {
            index &= kRegisterCount - 1;
            if (index == reg::COHER_STATUS_HOST)
                value &= ~0x80000000u; // cache flushes complete instantly
            // A texture-cache invalidation after the CPU wrote guest memory (Scaleform's glyph cache, mid-frame):
            // the renderer fingerprints the textures there again. Only from the ring (the sink's thread).
            if (index == reg::COHER_STATUS_HOST && (value & 0x01000000u) && s_sink &&
                std::this_thread::get_id() == s_ringThread)
                if (const uint32_t size = s_registers[reg::COHER_STATUS_HOST - 2].load(std::memory_order_relaxed))
                    s_sink->InvalidateTextures(s_registers[reg::COHER_STATUS_HOST - 1].load(std::memory_order_relaxed), size);

            s_registers[index].store(value, std::memory_order_relaxed);
            *g_memory.Translate<u32>(kRegisterWindow + index * 4) = value;

            // Scratch registers are mirrored to memory when enabled in SCRATCH_UMSK.
            if (index >= reg::SCRATCH_REG0 && index < reg::SCRATCH_REG0 + 8)
            {
                const uint32_t n = index - reg::SCRATCH_REG0;
                if (s_registers[reg::SCRATCH_UMSK].load() & (1u << n))
                {
                    // Scratch writeback is always big-endian (like Xenia's store_and_swap).
                    const uint32_t address = s_registers[reg::SCRATCH_ADDR].load() + n * 4;
                    *Physical(address) = value;
                }
            }
        }

        // Writes registers first..first+count-1 from words as they are in guest memory (big-endian):
        // the packet data of a register or constant run, hundreds of registers per draw. One
        // byte-swapping pass into the registers and a plain copy into the register window, where
        // the words are big-endian too. Runs that touch a register with side effects go one by one.
        void WriteRegisterRun(uint32_t first, const uint32_t* bigEndian, uint32_t count)
        {
            first &= kRegisterCount - 1;
            const uint32_t end = first + count;
            const bool special = end > kRegisterCount ||
                (first <= reg::COHER_STATUS_HOST && reg::COHER_STATUS_HOST < end) ||
                (first < reg::SCRATCH_REG0 + 8 && reg::SCRATCH_REG0 < end);
            if (special)
            {
                for (uint32_t i = 0; i < count; i++)
                    WriteRegister(first + i, _byteswap_ulong(bigEndian[i]));
                return;
            }
            // RegisterMirror already reads the atomics as plain words (static_assert above).
            uint32_t* registers = reinterpret_cast<uint32_t*>(s_registers.data()) + first;
            uint32_t i = 0;
#if defined(__aarch64__)
            // Sixteen registers a step with NEON's byte reverse: the compiler leaves this loop scalar
            // (one rev per word; the two pointers may alias as far as it knows), and a constant run
            // is hundreds of words per draw.
            for (; i + 16 <= count; i += 16)
            {
                const uint8_t* in = reinterpret_cast<const uint8_t*>(bigEndian + i);
                uint8_t* out = reinterpret_cast<uint8_t*>(registers + i);
                const uint8x16x4_t v = vld1q_u8_x4(in);
                vst1q_u8_x4(out, { vrev32q_u8(v.val[0]), vrev32q_u8(v.val[1]), vrev32q_u8(v.val[2]),
                                     vrev32q_u8(v.val[3]) });
            }
            for (; i + 4 <= count; i += 4)
                vst1q_u8(reinterpret_cast<uint8_t*>(registers + i),
                    vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(bigEndian + i))));
#endif
            for (; i < count; i++)
                registers[i] = _byteswap_ulong(bigEndian[i]);
            // The guest's view of the registers (MMIO reads), except the ALU constants: they are most
            // of what is written (a set per draw) and nothing reads them back there. D3D keeps its own
            // shadow of them, and the game addresses the window only below register 0x2000 (status,
            // interrupts, the ring pointers).
            constexpr uint32_t kAluFirst = 0x4000, kAluEnd = 0x4800;
            const auto mirror = [&](uint32_t from, uint32_t to) {
                if (from < to)
                    std::memcpy(g_memory.Translate<uint8_t>(kRegisterWindow + from * 4), bigEndian + (from - first),
                        (to - from) * 4);
            };
            mirror(first, std::min(end, kAluFirst));
            mirror(std::max(first, kAluEnd), end);
        }

        bool Compare(uint32_t function, uint32_t value, uint32_t reference)
        {
            switch (function & 7)
            {
            case 0: return false;
            case 1: return value < reference;
            case 2: return value <= reference;
            case 3: return value == reference;
            case 4: return value != reference;
            case 5: return value >= reference;
            case 6: return value > reference;
            default: return true;
            }
        }

        // Reads dwords from either the ring (wrapping) or a linear indirect buffer.
        struct Reader
        {
            uint32_t base;     // physical
            uint32_t size;     // dwords (0 = linear)
            uint32_t position; // dwords

            uint32_t Read()
            {
                const uint32_t index = size ? position % size : position;
                position++;
                return *Physical(base + index * 4);
            }

            void Skip(uint32_t count) { position += count; }

            // The next count dwords as contiguous spans of guest memory (two where the ring wraps),
            // as raw big-endian words.
            template <typename F>
            void ReadSpans(uint32_t count, F&& f)
            {
                while (count)
                {
                    const uint32_t index = size ? position % size : position;
                    const uint32_t n = size ? std::min(count, size - index) : count;
                    f(reinterpret_cast<const uint32_t*>(Physical(base + index * 4)), n);
                    position += n;
                    count -= n;
                }
            }
        };

        // A register run straight from the packet: count registers from first on.
        void WriteRegistersFromPacket(Reader& reader, uint32_t first, uint32_t count)
        {
            reader.ReadSpans(count, [&](const uint32_t* words, uint32_t n) {
                WriteRegisterRun(first, words, n);
                first += n;
            });
        }

        // Occlusion queries (EVENT_WRITE_ZPD). D3D gives each query a 64-byte record per tile: the begin
        // snapshot is written at +32, the end at +0, whose ZPass words hold 0xFFFFFEED until the GPU writes
        // them. The game sums end - begin of ZPass_A + ZPass_B, read little-endian (sub_82CC6EE0).
        constexpr uint32_t kZpdPending = 0xEDFEFFFF;  // 0xFFFFFEED as the guest stores it, read raw
        constexpr uint32_t kZpdVisible = 1000;        // what the engine's own no-query path reports
        struct PendingQuery
        {
            uint64_t ticket;
            uint32_t record;
        };
        std::deque<PendingQuery> s_queries;

        void WriteZpass(uint32_t record, uint32_t samples)
        {
            auto* words = reinterpret_cast<uint32_t*>(Physical(record));
            std::fill(words, words + 8, 0u);
            words[0] = words[4] = samples;  // Total_A, ZPass_A
        }

        // Publishes the counts the GPU has finished; with `flush`, submits the work they wait on first.
        void PollQueries(bool flush)
        {
            if (s_queries.empty())
                return;
            if (flush)
                s_sink->QueryFlush();
            for (auto it = s_queries.begin(); it != s_queries.end();)
            {
                uint64_t samples = 0;
                // RenderDk forgets a ticket after 4096 newer ones: answered "visible" before that.
                const bool lost = s_queries.back().ticket - it->ticket >= 2048;
                if (s_sink->QueryResult(it->ticket, samples) || lost)
                {
                    WriteZpass(it->record, lost ? kZpdVisible : uint32_t(std::min<uint64_t>(samples, 0xFFFFFFFF)));
                    it = s_queries.erase(it);
                }
                else
                    ++it;
            }
        }

        void ZpassEvent()
        {
            if (!s_sink || !s_sink->QueriesSupported())
                return;  // left untouched: the game sees the query pending
            const uint32_t address = ReadRegister(0x2325) & 0x1FFFFFE0;  // RB_SAMPLE_COUNT_ADDR
            const auto* words = reinterpret_cast<const uint32_t*>(Physical(address));
            const bool end = words[4] == kZpdPending || words[5] == kZpdPending;
            if (!end)
            {
                WriteZpass(address, 0);
                s_sink->QueryBegin(address - 32);
                return;
            }
            PollQueries(false);
            if (const uint64_t ticket = s_sink->QueryEnd(address))
                s_queries.push_back({ ticket, address });
            else
                WriteZpass(address, kZpdVisible);
        }

        void ExecuteBuffer(Reader& reader, uint32_t end);

        void ExecuteType3(Reader& reader, uint32_t header)
        {
            const uint32_t opcode = (header >> 8) & 0x7F;
            const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
            const uint32_t dataStart = reader.position;

            if (s_tracePackets > 0)
            {
                s_tracePackets--;
                std::string words;
                Reader peek = reader;
                for (uint32_t i = 0; i < std::min(count, 8u); i++)
                    words += fmt::format(" {:08X}", peek.Read());
                LOGI("GPU: pm4 {:02X} n{}{}", opcode, count, words);
            }
            if (s_traceOpcodes && !s_seenOpcodes[opcode])
            {
                s_seenOpcodes[opcode] = true;
                LOGI("GPU: first PM4 opcode {:02X} (count {})", opcode, count);
            }

            if ((header & 1) && ((s_binSelect & s_binMask) == 0 || opcode == PM4_XE_SWAP))
            {
                reader.position = dataStart + count;
                return;
            }

            switch (opcode)
            {
            case PM4_SET_BIN_MASK_LO:
                s_binMask = (s_binMask & 0xFFFFFFFF00000000ull) | reader.Read();
                break;
            case PM4_SET_BIN_MASK_HI:
                s_binMask = (s_binMask & 0xFFFFFFFFull) | (uint64_t(reader.Read()) << 32);
                break;
            case PM4_SET_BIN_SELECT_LO:
                s_binSelect = (s_binSelect & 0xFFFFFFFF00000000ull) | reader.Read();
                break;
            case PM4_SET_BIN_SELECT_HI:
                s_binSelect = (s_binSelect & 0xFFFFFFFFull) | (uint64_t(reader.Read()) << 32);
                break;
            case PM4_SET_BIN_MASK:
            {
                const uint64_t high = reader.Read();
                s_binMask = (high << 32) | reader.Read();
                break;
            }
            case PM4_SET_BIN_SELECT:
            {
                const uint64_t high = reader.Read();
                s_binSelect = (high << 32) | reader.Read();
                break;
            }

            case PM4_INDIRECT_BUFFER:
            case PM4_INDIRECT_BUFFER_PFP:
            {
                const uint32_t address = reader.Read();
                const uint32_t length = reader.Read() & 0xFFFFF;
                Reader sub{ address & ~3u, 0, 0 };
                ExecuteBuffer(sub, length);
                break;
            }

            case PM4_WAIT_REG_MEM:
            {
                const uint32_t waitInfo = reader.Read();
                const uint32_t pollAddress = reader.Read();
                const uint32_t reference = reader.Read();
                const uint32_t mask = reader.Read();
                const uint32_t wait = reader.Read();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                for (uint32_t polls = 0;; polls++)
                {
                    const uint32_t value = (waitInfo & 0x10) ? GpuLoad(pollAddress) : ReadRegister(pollAddress);
                    if (Compare(waitInfo, value & mask, reference))
                        break;
                    if (std::chrono::steady_clock::now() > deadline)
                    {
                        LOGW("GPU: WAIT_REG_MEM timed out ({} {:08X} & {:08X} = {:08X} vs {:08X}, fn {})",
                            (waitInfo & 0x10) ? "mem" : "reg", pollAddress, mask, value, reference, waitInfo & 7);
                        break;
                    }
                    // Horizon's yield only gives way to a thread of the same priority: then sleep, so the writer runs.
                    if (wait >= 0x100)
                        std::this_thread::sleep_for(std::chrono::microseconds(100));
                    else if (polls >= 64)
                        std::this_thread::sleep_for(std::chrono::microseconds(20));
                    else
                        std::this_thread::yield();
                }
                if (s_sink)
                    s_sink->Wait();
                break;
            }

            case PM4_REG_RMW:
            {
                const uint32_t info = reader.Read();
                const uint32_t andMask = reader.Read();
                const uint32_t orMask = reader.Read();
                const uint32_t index = info & 0x1FFF;
                uint32_t value = ReadRegister(index);
                value &= (info & 0x80000000u) ? ReadRegister(andMask & 0x1FFF) : andMask;
                value |= (info & 0x40000000u) ? ReadRegister(orMask & 0x1FFF) : orMask;
                WriteRegister(index, value);
                NoteWritten(index, 1);
                break;
            }

            case PM4_COND_WRITE:
            {
                const uint32_t waitInfo = reader.Read();
                const uint32_t pollAddress = reader.Read();
                const uint32_t reference = reader.Read();
                const uint32_t mask = reader.Read();
                const uint32_t writeAddress = reader.Read();
                const uint32_t writeData = reader.Read();
                const uint32_t value = (waitInfo & 0x10) ? GpuLoad(pollAddress) : ReadRegister(pollAddress);
                if (Compare(waitInfo, value & mask, reference))
                {
                    if (waitInfo & 0x100)
                        GpuStore(writeAddress, writeData);
                    else
                    {
                        WriteRegister(writeAddress, writeData);
                        NoteWritten(writeAddress & (kRegisterCount - 1), 1);
                    }
                }
                break;
            }

            case PM4_EVENT_WRITE:
            {
                const uint32_t initiator = reader.Read();
                if (s_sink && count == 1)
                    s_sink->Event(initiator & 0x3F);
                break;
            }

            case PM4_DRAW_INDX:
            case PM4_DRAW_INDX_2:
            {
                if (!s_sink)
                    break;
                DrawPacket draw;
                uint32_t remaining = count;
                if (opcode == PM4_DRAW_INDX && remaining)
                {
                    draw.vizQuery = reader.Read();
                    remaining--;
                }
                if (!remaining)
                    break;
                draw.initiator = reader.Read();
                remaining--;
                // In the mirror too, as Xenia does: a renderer reads the draw from the registers.
                WriteRegister(0x21FC, draw.initiator); // VGT_DRAW_INITIATOR
                if (draw.Source() == 0 && remaining >= 2)
                {
                    draw.indexBase = reader.Read();
                    draw.indexSize = reader.Read();
                    remaining -= 2;
                    WriteRegister(0x21FA, draw.indexBase); // VGT_DMA_BASE
                    WriteRegister(0x21FB, draw.indexSize); // VGT_DMA_SIZE
                }
                else if (draw.Source() == 1 && remaining && reader.size == 0)
                {
                    draw.immediate = reinterpret_cast<const uint32_t*>(Physical(reader.base + reader.position * 4));
                    draw.immediateDwords = remaining;
                }
                s_sink->Draw(draw);
                break;
            }

            case PM4_IM_LOAD:
            {
                const uint32_t addressType = reader.Read();
                const uint32_t startSize = reader.Read();
                if (s_sink && (addressType & 3) <= 1)
                    s_sink->LoadShader((addressType & 3) == 1, addressType & ~3u,
                        reinterpret_cast<const uint32_t*>(Physical(addressType & ~3u)), startSize & 0xFFFF);
                break;
            }

            case PM4_IM_LOAD_IMMEDIATE:
            {
                const uint32_t type = reader.Read();
                const uint32_t dwords = reader.Read() & 0xFFFF;
                // The code follows in the packet; D3D builds these in indirect buffers, never across
                // the ring's wrap.
                if (s_sink && (type & 3) <= 1 && dwords <= count - 2 && reader.size == 0)
                    s_sink->LoadShader((type & 3) == 1, 0, reinterpret_cast<const uint32_t*>(Physical(reader.base + reader.position * 4)), dwords);
                else if (s_sink && dwords)
                    LOGW("GPU: IM_LOAD_IMMEDIATE in the ring itself ({} dwords) not handed over", dwords);
                break;
            }

            case PM4_EVENT_WRITE_SHD:
            {
                const uint32_t initiator = reader.Read();
                const uint32_t address = reader.Read();
                const uint32_t value = reader.Read();
                const uint32_t data = (initiator & 0x80000000u) ? uint32_t(s_framesPresented.load()) : value;
                GpuStore(address, data);
                break;
            }

            case PM4_EVENT_WRITE_EXT:
            {
                // Screen extents of the previous draw: report "everything" (6 x u16: x, y in units of 8
                // pixels, then z), big-endian (8in16), as Xenia does. D3D's predicated tiling turns them into
                // the draw's bin mask for the next tiles: unreadable extents left DAO's scene draws to the
                // first tile only (the bottom 208 rows of the 3D view were never drawn).
                reader.Read();
                const uint32_t address = reader.Read();
                const uint16_t extents[6] = { 0, 8192 >> 3, 0, 8192 >> 3, 0, 1 };
                auto* out = reinterpret_cast<uint16_t*>(Physical(address));
                for (int i = 0; i < 6; i++)
                    out[i] = _byteswap_ushort(extents[i]);
                break;
            }

            case PM4_EVENT_WRITE_ZPD:
                ZpassEvent();
                break;

            case PM4_MEM_WRITE:
            {
                const uint32_t address = reader.Read();
                for (uint32_t i = 1; i < count; i++)
                    GpuStore((address & ~3u) + (i - 1) * 4 | (address & 3), reader.Read());
                break;
            }

            case PM4_INTERRUPT:
            {
                const uint32_t cpuMask = reader.Read();
                for (uint32_t cpu = 0; cpu < 6; cpu++)
                {
                    if (cpuMask & (1u << cpu))
                        DispatchInterrupt(1, cpu);
                }
                break;
            }

            case PM4_SET_CONSTANT:
            {
                const uint32_t offsetType = reader.Read();
                const uint32_t index = offsetType & 0x7FF;
                static constexpr uint32_t kBases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
                const uint32_t type = (offsetType >> 16) & 0xFF;
                const uint32_t base = type < 5 ? kBases[type] : 0x2000;
                WriteRegistersFromPacket(reader, base + index, count - 1);
                NoteWritten(base + index, count - 1);
                break;
            }

            case PM4_SET_CONSTANT2:
            case PM4_SET_SHADER_CONSTANTS:
            {
                const uint32_t index = reader.Read() & 0xFFFF;
                WriteRegistersFromPacket(reader, index, count - 1);
                NoteWritten(index, count - 1);
                break;
            }

            case PM4_LOAD_ALU_CONSTANT:
            {
                const uint32_t address = reader.Read() & 0x3FFFFFFF;
                const uint32_t offsetType = reader.Read();
                const uint32_t size = reader.Read() & 0xFFF;
                static constexpr uint32_t kBases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
                const uint32_t type = (offsetType >> 16) & 0xFF;
                const uint32_t base = (type < 5 ? kBases[type] : 0x2000) + (offsetType & 0x7FF);
                WriteRegisterRun(base, reinterpret_cast<const uint32_t*>(Physical(address)), size);
                NoteWritten(base, size);
                break;
            }

            case PM4_XE_SWAP:
            {
                reader.Read(); // 'SWAP'
                const uint32_t frontBuffer = reader.Read();
                const uint32_t width = reader.Read();
                const uint32_t height = reader.Read();
                const uint64_t frame = ++s_framesPresented;
                if (frame == 1 || frame % 600 == 0)
                    LOGI("GPU: frame {} presented", frame);
                if (s_sink)
                    s_sink->Swap(frontBuffer, width, height, frame);
                else if (auto* hook = s_swapHook.load(std::memory_order_acquire))
                    hook(frontBuffer, width, height, frame);
                break;
            }

            default:
                break;
            }

            reader.position = dataStart + count;
        }

        void ExecuteBuffer(Reader& reader, uint32_t end)
        {
            while (reader.position != end)
            {
                const uint32_t header = reader.Read();
                switch (header >> 30)
                {
                case 0:
                {
                    const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
                    const uint32_t index = header & 0x7FFF;
                    const bool oneRegister = (header >> 15) & 1;
                    if (oneRegister)
                    {
                        for (uint32_t i = 0; i < count; i++)
                            WriteRegister(index, reader.Read());
                    }
                    else
                    {
                        WriteRegistersFromPacket(reader, index, count);
                    }
                    NoteWritten(index, oneRegister ? 1 : count);
                    break;
                }
                case 1:
                {
                    const uint32_t r0 = reader.Read();
                    const uint32_t r1 = reader.Read();
                    WriteRegister(header & 0x7FF, r0);
                    WriteRegister((header >> 11) & 0x7FF, r1);
                    NoteWritten(header & 0x7FF, 1);
                    NoteWritten((header >> 11) & 0x7FF, 1);
                    break;
                }
                case 2:
                    break; // nop
                case 3:
                    if (header == 0xFFFFFFFF || header == 0) // stray filler
                        break;
                    ExecuteType3(reader, header);
                    break;
                }

                // A linear buffer can't overrun; for the ring, `end` is reached exactly
                // unless a packet straddles it (which D3D never emits).
                if (reader.size == 0 && reader.position > end)
                    break;
            }
        }

        void CommandProcessorThread()
        {
            GuestThread::AttachHostThread("GPU command processor");
            s_ringThread = std::this_thread::get_id();
            SetThreadDescription(GetCurrentThread(), L"GPU command processor");

            for (;;)
            {
                uint32_t writePointer;
                {
                    std::unique_lock lock(s_wakeMutex);
                    // Queries still pending: the game may be spinning on one, so their work is sent and polled.
                    s_wake.wait_for(lock, std::chrono::milliseconds(s_queries.empty() ? 5 : 1),
                        [] { return s_writePointer.load() != s_readPointer; });
                    writePointer = s_writePointer.load();
                }
                if (writePointer == s_readPointer)
                {
                    PollQueries(true);
                    continue;
                }

                Reader reader{ s_ringBase, s_ringDwords, s_readPointer };
                const uint32_t end = writePointer >= s_readPointer ? writePointer : writePointer + s_ringDwords;
                ExecuteBuffer(reader, end);
                s_readPointer = writePointer % s_ringDwords;

                WriteRegister(reg::CP_RB_RPTR, s_readPointer);
                if (g_video.readPointerWriteBack)
                    *Physical(g_video.readPointerWriteBack) = s_readPointer;
            }
        }

        void VblankThread()
        {
            GuestThread::AttachHostThread("GPU vblank");
            SetThreadDescription(GetCurrentThread(), L"GPU vblank");

            using clock = std::chrono::steady_clock;
            const auto period = std::chrono::nanoseconds(1'000'000'000 / 60);
            auto next = clock::now() + period;
            for (;;)
            {
                std::this_thread::sleep_until(next);
                next += period;
                WriteRegister(reg::D1MODE_VBLANK_STATUS, ReadRegister(reg::D1MODE_VBLANK_STATUS) | 1);
                DispatchInterrupt(0, 2);
            }
        }
    }

    void StartCommandProcessor()
    {
        if (s_started.exchange(true))
            return;
        if (const char* trace = getenv("DAO_GPU_TRACE"))
        {
            s_traceOpcodes = true;
            s_tracePackets = atoi(trace) >= 2 ? 400 : 0;
        }
        s_ringBase = g_video.ringBufferBase;
        s_ringDwords = (1u << (g_video.ringBufferSizeLog2 + 3)) / 4;
        LOGI("GPU: command processor on ring {:08X} ({} dwords)", s_ringBase, s_ringDwords);
        dao::kernel::StartHostThread(CommandProcessorThread);
        dao::kernel::StartHostThread(VblankThread);
    }

    void OnRegisterWrite(uint32_t index, uint32_t value)
    {
        index &= kRegisterCount - 1;
        if (index == reg::CP_RB_WPTR)
        {
            {
                std::lock_guard lock(s_wakeMutex);
                s_writePointer.store(value % std::max(s_ringDwords, 1u));
            }
            s_wake.notify_one();
            return;
        }
        WriteRegister(index, value);
    }

    uint32_t ReadRegister(uint32_t index)
    {
        return s_registers[index & (kRegisterCount - 1)].load(std::memory_order_relaxed);
    }

    void DispatchInterrupt(uint32_t source, uint32_t cpu)
    {
        if (g_video.interruptCallback)
            CallInterruptCallback(g_video.interruptCallback, g_video.interruptUserData, source, cpu);
    }

    void SetSwapHook(SwapHook hook)
    {
        s_swapHook.store(hook, std::memory_order_release);
    }

    void SetRenderSink(RenderSink* sink)
    {
        s_sink = sink;
    }

    const uint32_t* RegisterMirror()
    {
        return reinterpret_cast<const uint32_t*>(s_registers.data());
    }

    uint64_t FramesPresented()
    {
        return s_framesPresented.load();
    }
}

void DaoGpuRegisterWrite(uint32_t address, uint32_t value)
{
    if (dao::gpu::XeniaActive())
        dao::gpu::XeniaWriteRegister(address, value);
    else
        dao::gpu::OnRegisterWrite((address & 0xFFFF) / 4, value);
    if ((address & 0xFFFF) / 4 == dao::gpu::reg::CP_RB_WPTR)
        dao::gpu::FrameKicked();
}
