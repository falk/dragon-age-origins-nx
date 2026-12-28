#pragma once
// A minimal Xenos command processor, used only when the Xenia GPU isn't running. It
// consumes the PM4 ring buffer the game's D3D writes, executes the packets that have
// CPU-visible side effects (fences, memory writes, waits, interrupts, register
// writes) and publishes the read pointer, so the game's D3D layer sees a live GPU.
// Draw packets go to a RenderSink if one is set (the Switch's deko3d renderer); otherwise
// they're skipped (Xenia's D3D12 backend renders them on the desktop).

namespace dao::gpu
{
    // Xenos register indices (dword offsets into the 0x7FC80000 MMIO window).
    namespace reg
    {
        constexpr uint32_t CP_RB_RPTR = 0x01C4;
        constexpr uint32_t CP_RB_WPTR = 0x01C5;
        constexpr uint32_t SCRATCH_UMSK = 0x01DC;
        constexpr uint32_t SCRATCH_ADDR = 0x01DD;
        constexpr uint32_t SCRATCH_REG0 = 0x0578;
        constexpr uint32_t COHER_STATUS_HOST = 0x0A31;
        constexpr uint32_t D1MODE_VBLANK_STATUS = 0x1951;
    }

    constexpr uint32_t kRegisterWindow = 0x7FC80000;
    constexpr uint32_t kRegisterCount = 0x10000;

    // Starts the command processor and vblank threads (after VdInitializeRingBuffer).
    void StartCommandProcessor();

    // MMIO register write from guest code.
    void OnRegisterWrite(uint32_t index, uint32_t value);

    uint32_t ReadRegister(uint32_t index);

    // Runs the guest graphics interrupt callback (source 0 = vblank, 1 = command processor).
    void DispatchInterrupt(uint32_t source, uint32_t cpu);

    // Host-visible frame boundary (one per XE_SWAP packet the CP executes).
    uint64_t FramesPresented();

    // Called on the command processor's thread for each swap (the front buffer's physical
    // address and size from VdSwap): a host presenter without Xenia (the Switch's deko3d).
    using SwapHook = void (*)(uint32_t frontBuffer, uint32_t width, uint32_t height, uint64_t frame);
    void SetSwapHook(SwapHook hook);

    // A draw packet (DRAW_INDX, DRAW_INDX_2), decoded as in Xenia's
    // pm4_command_processor_implement.h (BSD-3-Clause, Copyright Ben Vanik and the Xenia
    // contributors). The draw's state is in the register mirror.
    struct DrawPacket
    {
        uint32_t initiator = 0;   // VGT_DRAW_INITIATOR: primitive 0:5, source 6:7, 32-bit index 11, count 16:31
        uint32_t vizQuery = 0;    // DRAW_INDX's visibility token (0 for DRAW_INDX_2)
        uint32_t indexBase = 0;   // DMA source: VGT_DMA_BASE (physical)
        uint32_t indexSize = 0;   // DMA source: VGT_DMA_SIZE (words 0:23, endian 30:31)
        const uint32_t* immediate = nullptr; // immediate source: the indices in the packet (guest order)
        uint32_t immediateDwords = 0;

        uint32_t Primitive() const { return initiator & 0x3F; }
        uint32_t Source() const { return (initiator >> 6) & 3; } // 0 DMA, 1 immediate, 2 auto
        uint32_t Count() const { return initiator >> 16; }
    };

    // What the ring hands a host renderer, on the command processor's thread. Fences,
    // memory writes and interrupts are still done by the command processor.
    class RenderSink
    {
    public:
        virtual ~RenderSink() = default;
        // IM_LOAD and IM_LOAD_IMMEDIATE: the microcode as the guest has it (big-endian),
        // `address` is its physical address (0 for code in the ring).
        virtual void LoadShader(bool pixel, uint32_t address, const uint32_t* code, uint32_t dwords) = 0;
        virtual void Draw(const DrawPacket& draw) = 0;
        // EVENT_WRITE with no address (resolve and cache events), by initiator.
        virtual void Event(uint32_t initiator) { (void)initiator; }
        // Registers [first, first + count) were written by a packet.
        virtual void RegistersWritten(uint32_t first, uint32_t count) { (void)first; (void)count; }
        // After a WAIT_REG_MEM: the guest may rewrite what it handed the GPU before it.
        virtual void Wait() {}
        virtual void Swap(uint32_t frontBuffer, uint32_t width, uint32_t height, uint64_t frame) = 0;
        // Occlusion queries, keyed by the guest's sample-count record. QueryEnd returns a ticket (0: not
        // counted); QueryResult gives its samples once the GPU has them; QueryFlush submits recorded work.
        virtual bool QueriesSupported() const { return false; }
        virtual void QueryBegin(uint32_t record) { (void)record; }
        virtual uint64_t QueryEnd(uint32_t record) { (void)record; return 0; }
        virtual bool QueryResult(uint64_t ticket, uint64_t& samples) { (void)ticket; (void)samples; return false; }
        virtual void QueryFlush() {}
        // COHER_STATUS_HOST with the texture-cache bit: physical [base, base + size) was written by the CPU.
        virtual void InvalidateTextures(uint32_t base, uint32_t size) { (void)base; (void)size; }
    };

    // Before StartCommandProcessor. Replaces the swap hook while set.
    void SetRenderSink(RenderSink* sink);

    // The register mirror (kRegisterCount registers), for a sink to read the draw state.
    const uint32_t* RegisterMirror();
}
