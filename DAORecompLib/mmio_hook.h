#pragma once
// Force-included into the recompiled code (see CMakeLists.txt). XenonRecomp emits
// PPC_MM_STORE_U32 for stores preceded by eieio; the ones that hit the GPU register
// window (0x7FC80000) are forwarded to the runtime's fake command processor.
#include <cstdint>

void DaoGpuRegisterWrite(uint32_t address, uint32_t value);

#define PPC_MM_STORE_U32(x, y)                                    \
    do                                                            \
    {                                                             \
        const uint32_t daoMmAddress_ = (x);                       \
        const uint32_t daoMmValue_ = (y);                         \
        PPC_STORE_U32(daoMmAddress_, daoMmValue_);                \
        if ((daoMmAddress_ & 0xFFFF0000u) == 0x7FC80000u)         \
            DaoGpuRegisterWrite(daoMmAddress_, daoMmValue_);      \
    } while (0)

#ifdef __SWITCH__
// Switch: indirect calls are range-checked. A target outside the code (a null or stale
// function pointer) would read past the function table and fault; Ryubing can't deliver
// that fault to the runtime, so the call goes to a handler that logs it instead.
struct PPCContext;
[[noreturn]] void DaoBadIndirectCall(PPCContext& ctx, uint8_t* base, uint32_t target);

#define PPC_CALL_INDIRECT_FUNC(x)                                                  \
    do                                                                             \
    {                                                                              \
        const uint32_t daoTarget_ = (x);                                           \
        if (daoTarget_ - uint32_t(PPC_CODE_BASE) < uint32_t(PPC_CODE_SIZE))        \
            (PPC_LOOKUP_FUNC(base, daoTarget_))(ctx, base);                        \
        else                                                                       \
            DaoBadIndirectCall(ctx, base, daoTarget_);                             \
    } while (0)
#endif
