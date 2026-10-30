/*
 * Copyright (c) 2026, Tom Clay <tomc@tctechstuff.com>
 *
 * Portions of this software are derived from the Xenia project:
 * Copyright (c) 2022, Ben Vanik and Xenia project contributors
 * https://xenia.jp
 *
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Adapted from rexglue-sdk-nx: src/core/exception_handler_switch.cpp (the exception entry
 * with its pool of 8 stacks+dumps, claimed with ldaxr/stlxr and released on resume) and
 * src/core/resume_ctx.h (resuming through a trap and svcReturnFromException). The SDK's
 * handler chain (MMIO, write watch, SEH, access emulation) is replaced by one rule: a data
 * abort inside the guest window is passed to sw::FaultIn and the access is retried; anything
 * else is fatal.
 *
 * libnx has one exception stack and one dump for the process; two threads faulting at once
 * would share them. The entry below hands each faulting thread its own slot.
 *
 * __libnx_exception_entry is weak in libnx: this object must be linked into the executable
 * itself, or referenced (memtest and the runtime compile it directly).
 */
#ifdef __SWITCH__
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <switch.h>

#include "memory_switch.h"


/*
 * The exception slots: one stack and one dump per thread faulting at the same time. See the header.
 * The sizes are powers of two on purpose, so the assembly reaches slot N with a shift rather than a
 * multiplication.
 *
 * Eight is plenty: measurements never showed more than two threads inside the handler at once, and
 * they are 512 KB of .bss, which take no space in the NRO.
 */
#define REX_EXC_RANURAS 8
#define REX_EXC_PILA 0x10000   /* 64 KB per slot -> shift of 16 */
#define REX_EXC_VOLCADO 0x400  /* the dump takes 0x340 -> shift of 10 */

extern "C" {
alignas(16) uint8_t g_rex_exc_pilas[REX_EXC_RANURAS][REX_EXC_PILA];
alignas(16) uint8_t g_rex_exc_volcados[REX_EXC_RANURAS][REX_EXC_VOLCADO];
alignas(16) uint32_t g_rex_exc_ocupadas[REX_EXC_RANURAS];
}

static_assert(sizeof(ThreadExceptionDump) <= REX_EXC_VOLCADO,
              "el volcado ya no cabe en la ranura");
static_assert(REX_EXC_RANURAS == 8, "el ensamblador compara contra 8 a mano");


/*
 * The exception entry, replacing libnx's
 *
 * libnx defines __libnx_exception_entry as a weak symbol, and crt0 jumps to it with x0 = exception
 * type and x1 = kernel frame. This is libnx 4.12's one instruction by instruction (read from the
 * linked binary), with one extra branch at the start: if the frame's pc is RexResumeTrap, the
 * exception is the resume from resume_ctx.h, not a fault. Then x0-x8, lr, sp, pc and pstate are
 * copied into the frame from the dump x8 points to, and it returns with svcReturnFromException
 * without touching x9-x29 or NEON, which already hold their values.
 *
 * The rest is libnx's: bail out if a debugger is attached (unless __nx_exception_ignoredebug), copy
 * the frame and the live registers to __nx_exceptiondump, and return from the kernel to
 * RexExceptionReturnEntry on the exception stack with x0 pointing to the dump.
 */
__asm__(".text\n"
        ".balign 4\n"
        ".global __libnx_exception_entry\n"
        ".type __libnx_exception_entry, %function\n"
        "__libnx_exception_entry:\n"
        "    cbz  x1, .Lrex_exc_abort\n"
        "    ldr  x2, [x1, #88]\n"
        "    adrp x3, RexResumeTrap\n"
        "    add  x3, x3, :lo12:RexResumeTrap\n"
        "    cmp  x2, x3\n"
        "    b.eq .Lrex_exc_resume\n"
        /* debugger? svcGetInfo(InfoType_DebuggerAttached) preserving x9-x21 */
        "    stp  x9,  x10, [sp, #-16]!\n"
        "    stp  x11, x12, [sp, #-16]!\n"
        "    stp  x13, x14, [sp, #-16]!\n"
        "    stp  x15, x16, [sp, #-16]!\n"
        "    stp  x17, x18, [sp, #-16]!\n"
        "    stp  x19, x20, [sp, #-16]!\n"
        "    str  x21, [sp, #-16]!\n"
        "    stp  x0,  x1,  [sp, #-16]!\n"
        "    sub  sp, sp, #16\n"
        "    mov  x0, sp\n"
        "    mov  x1, #8\n"
        "    mov  w2, wzr\n"
        "    mov  x3, #0\n"
        "    bl   svcGetInfo\n"
        "    mov  w6, w0\n"
        "    ldr  x7, [sp], #16\n"
        "    ldp  x0,  x1,  [sp], #16\n"
        "    ldr  x21, [sp], #16\n"
        "    ldp  x19, x20, [sp], #16\n"
        "    ldp  x17, x18, [sp], #16\n"
        "    ldp  x15, x16, [sp], #16\n"
        "    ldp  x13, x14, [sp], #16\n"
        "    ldp  x11, x12, [sp], #16\n"
        "    ldp  x9,  x10, [sp], #16\n"
        "    cbnz w6, .Lrex_exc_abort\n"
        "    adrp x6, __nx_exception_ignoredebug\n"
        "    ldr  w5, [x6, :lo12:__nx_exception_ignoredebug]\n"
        "    cbnz w5, .Lrex_exc_dump\n"
        "    cbnz x7, .Lrex_exc_abort\n"
        /*
         * Take a free slot. Only x3-x7 are touched: x0 holds the exception type and x1
         * the kernel frame, and both are needed below.
         */
        ".Lrex_exc_dump:\n"
        "    adrp x6, g_rex_exc_ocupadas\n"
        "    add  x6, x6, :lo12:g_rex_exc_ocupadas\n"
        "    mov  w7, wzr\n"
        ".Lrex_exc_pide:\n"
        "    add  x5, x6, x7, lsl #2\n"
        "    ldaxr w4, [x5]\n"
        "    cbnz w4, .Lrex_exc_siguiente\n"
        "    mov  w3, #1\n"
        "    stlxr w4, w3, [x5]\n"
        "    cbz  w4, .Lrex_exc_cogida\n"
        "    b    .Lrex_exc_pide\n"
        ".Lrex_exc_siguiente:\n"
        "    clrex\n"
        "    add  w7, w7, #1\n"
        "    cmp  w7, #8\n"
        "    b.lo .Lrex_exc_pide\n"
        /*
         * All taken: go back to the first one and wait. A thread stalled here is far
         * less harmful than two writing to the same dump.
         */
        "    mov  w7, wzr\n"
        "    b    .Lrex_exc_pide\n"
        ".Lrex_exc_cogida:\n"
        /*
         * This slot's dump, with the slot number in pad[0], which the resume branch
         * reads from the copy to release it.
         */
        "    adrp x2, g_rex_exc_volcados\n"
        "    add  x2, x2, :lo12:g_rex_exc_volcados\n"
        "    add  x2, x2, x7, lsl #10\n"
        "    mov  x5, x2\n"
        "    str  w0,  [x2], #4\n"
        "    str  w7,  [x2], #4\n"
        "    str  wzr, [x2], #4\n"
        "    str  wzr, [x2], #4\n"
        "    ldp  x3, x4, [x1]\n"
        "    str  x5, [x1], #16\n"
        "    stp  x3, x4, [x2], #16\n"
        "    ldp  x3, x4, [x1], #16\n"
        "    stp  x3, x4, [x2], #16\n"
        "    ldp  x3, x4, [x1], #16\n"
        "    stp  x3, x4, [x2], #16\n"
        "    ldp  x3, x4, [x1], #16\n"
        "    stp  x3, x4, [x2], #16\n"
        "    ldr  x3, [x1], #8\n"
        "    str  x3, [x2], #8\n"
        "    str  x9, [x2], #8\n"
        "    stp  x10, x11, [x2], #16\n"
        "    stp  x12, x13, [x2], #16\n"
        "    stp  x14, x15, [x2], #16\n"
        "    stp  x16, x17, [x2], #16\n"
        "    stp  x18, x19, [x2], #16\n"
        "    stp  x20, x21, [x2], #16\n"
        "    stp  x22, x23, [x2], #16\n"
        "    stp  x24, x25, [x2], #16\n"
        "    stp  x26, x27, [x2], #16\n"
        "    str  x28, [x2], #8\n"
        "    str  x29, [x2], #8\n"
        "    ldr  x3, [x1], #8\n"
        "    str  x3, [x2], #8\n"
        /* Top of this slot's stack: base + (ranura + 1) * 64 KB. */
        "    adrp x4, g_rex_exc_pilas\n"
        "    add  x4, x4, :lo12:g_rex_exc_pilas\n"
        "    add  x7, x7, #1\n"
        "    add  x4, x4, x7, lsl #16\n"
        "    ldr  x3, [x1]\n"
        "    str  x4, [x1], #8\n"
        "    str  x3, [x2], #8\n"
        "    adrp x4, RexExceptionReturnEntry\n"
        "    add  x4, x4, :lo12:RexExceptionReturnEntry\n"
        "    ldr  x3, [x1]\n"
        "    str  x4, [x1], #8\n"
        "    str  x3, [x2], #8\n"
        "    str  xzr, [x2], #8\n"
        "    stp  q0,  q1,  [x2], #32\n"
        "    stp  q2,  q3,  [x2], #32\n"
        "    stp  q4,  q5,  [x2], #32\n"
        "    stp  q6,  q7,  [x2], #32\n"
        "    stp  q8,  q9,  [x2], #32\n"
        "    stp  q10, q11, [x2], #32\n"
        "    stp  q12, q13, [x2], #32\n"
        "    stp  q14, q15, [x2], #32\n"
        "    stp  q16, q17, [x2], #32\n"
        "    stp  q18, q19, [x2], #32\n"
        "    stp  q20, q21, [x2], #32\n"
        "    stp  q22, q23, [x2], #32\n"
        "    stp  q24, q25, [x2], #32\n"
        "    stp  q26, q27, [x2], #32\n"
        "    stp  q28, q29, [x2], #32\n"
        "    stp  q30, q31, [x2], #32\n"
        "    ldr  w3, [x1], #4\n"
        "    str  w3, [x2], #4\n"
        "    ldr  w3, [x1], #4\n"
        "    str  w3, [x2], #4\n"
        "    ldr  w3, [x1], #4\n"
        "    str  w3, [x2], #4\n"
        "    ldr  w3, [x1], #4\n"
        "    str  w3, [x2], #4\n"
        "    ldr  x3, [x1], #8\n"
        "    str  x3, [x2], #8\n"
        "    mov  w0, wzr\n"
        "    b    .Lrex_exc_end\n"
        /* resume: frame <- copied dump (x8 of the frame) */
        ".Lrex_exc_resume:\n"
        "    ldr  x2, [x1, #64]\n"
        /*
         * Release the slot. The thread no longer runs on the exception stack here
         * (it is inside the kernel, about to return to the faulting code), so another
         * thread can take it without overwriting anything. The mask is in case the
         * copied dump were damaged.
         */
        "    ldr  w3, [x2, #4]\n"
        "    and  w3, w3, #7\n"
        "    adrp x4, g_rex_exc_ocupadas\n"
        "    add  x4, x4, :lo12:g_rex_exc_ocupadas\n"
        "    add  x4, x4, x3, lsl #2\n"
        "    stlr wzr, [x4]\n"
        "    ldp  x3, x4, [x2, #16]\n"
        "    stp  x3, x4, [x1, #0]\n"
        "    ldp  x3, x4, [x2, #32]\n"
        "    stp  x3, x4, [x1, #16]\n"
        "    ldp  x3, x4, [x2, #48]\n"
        "    stp  x3, x4, [x1, #32]\n"
        "    ldp  x3, x4, [x2, #64]\n"
        "    stp  x3, x4, [x1, #48]\n"
        "    ldr  x3, [x2, #80]\n"
        "    str  x3, [x1, #64]\n"
        "    ldp  x3, x4, [x2, #256]\n"
        "    stp  x3, x4, [x1, #72]\n"
        "    ldr  x3, [x2, #272]\n"
        "    str  x3, [x1, #88]\n"
        "    ldr  w3, [x2, #800]\n"
        "    str  w3, [x1, #96]\n"
        "    mov  w0, wzr\n"
        "    b    .Lrex_exc_end\n"
        ".Lrex_exc_abort:\n"
        "    mov  w0, #0xf801\n"
        ".Lrex_exc_end:\n"
        "    bl   svcReturnFromException\n"
        "    b    .\n"
        ".size __libnx_exception_entry, .-__libnx_exception_entry\n"
        "\n"
        ".balign 4\n"
        ".type RexExceptionReturnEntry, %function\n"
        "RexExceptionReturnEntry:\n"
        "    bl   __libnx_exception_handler\n"
        "    mov  w0, wzr\n"
        "    mov  x1, #0\n"
        "    mov  x2, #0\n"
        "    bl   svcBreak\n"
        "    b    .\n"
        ".size RexExceptionReturnEntry, .-RexExceptionReturnEntry\n");

/*
 * The assembly offsets are derived and checked here, instead of being written by
 * hand and trusted. If libnx changes the structure, this breaks at compile time
 * instead of jumping to a made-up address.
 */
_Static_assert(offsetof(ThreadExceptionDump, cpu_gprs) == 16, "gprs movidos");
_Static_assert(sizeof(CpuRegister) == 8, "CpuRegister ya no son 8 bytes");
_Static_assert(offsetof(ThreadExceptionDump, fp) == 248, "fp movido");
_Static_assert(offsetof(ThreadExceptionDump, lr) == 256, "lr movido");
_Static_assert(offsetof(ThreadExceptionDump, sp) == 264, "sp movido");
_Static_assert(offsetof(ThreadExceptionDump, pc) == 272, "pc movido");
_Static_assert(offsetof(ThreadExceptionDump, fpu_gprs) == 288, "NEON movidos");
_Static_assert(sizeof(FpuRegister) == 16, "FpuRegister ya no son 16 bytes");
_Static_assert(offsetof(ThreadExceptionDump, pstate) == 800, "pstate movido");
_Static_assert(offsetof(ThreadExceptionDump, far) == 816, "far movido");
_Static_assert(sizeof(ThreadExceptionDump) <= 0x340, "el volcado ya no cabe en la copia");
/* The frame the kernel restores, the one the exception entry writes. */
_Static_assert(offsetof(ThreadExceptionFrameA64, lr) == 72, "lr del marco movido");
_Static_assert(offsetof(ThreadExceptionFrameA64, sp) == 80, "sp del marco movido");
_Static_assert(offsetof(ThreadExceptionFrameA64, elr_el1) == 88, "pc del marco movido");
_Static_assert(offsetof(ThreadExceptionFrameA64, pstate) == 96, "pstate del marco movido");

__asm__(
    ".text\n"
    ".balign 4\n"
    ".global RexResumeFromException\n"
    ".type RexResumeFromException, %function\n"
    "RexResumeFromException:\n"
    /*
     * 1. copy of the dump to the thread's stack: 0x340 bytes, 0x400 below its sp,
     *    16-byte aligned. It reads 8 bytes past the end of the dump, which is memory
     *    of the executable image and can be read.
     */
    "    ldr  x9,  [x0, #264]\n"
    "    sub  x9,  x9, #0x400\n"
    "    bic  x9,  x9, #0xf\n"
    "    mov  x10, x0\n"
    "    mov  x11, x9\n"
    "    add  x12, x9, #0x340\n"
    "1:  ldp  x13, x14, [x10], #16\n"
    "    stp  x13, x14, [x11], #16\n"
    "    cmp  x11, x12\n"
    "    b.lo 1b\n"
    "    mov  x8,  x9\n"
    /* 2. full NEON: the faulting access may have been floating point */
    "    add  x1,  x8, #288\n"
    "    ldp  q0,  q1,  [x1, #0]\n"
    "    ldp  q2,  q3,  [x1, #32]\n"
    "    ldp  q4,  q5,  [x1, #64]\n"
    "    ldp  q6,  q7,  [x1, #96]\n"
    "    ldp  q8,  q9,  [x1, #128]\n"
    "    ldp  q10, q11, [x1, #160]\n"
    "    ldp  q12, q13, [x1, #192]\n"
    "    ldp  q14, q15, [x1, #224]\n"
    "    ldp  q16, q17, [x1, #256]\n"
    "    ldp  q18, q19, [x1, #288]\n"
    "    ldp  q20, q21, [x1, #320]\n"
    "    ldp  q22, q23, [x1, #352]\n"
    "    ldp  q24, q25, [x1, #384]\n"
    "    ldp  q26, q27, [x1, #416]\n"
    "    ldp  q28, q29, [x1, #448]\n"
    "    ldp  q30, q31, [x1, #480]\n"
    /* x9-x28 and fp, including x16, x17 and x18 */
    "    ldp  x9,  x10, [x8, #88]\n"
    "    ldp  x11, x12, [x8, #104]\n"
    "    ldp  x13, x14, [x8, #120]\n"
    "    ldp  x15, x16, [x8, #136]\n"
    "    ldp  x17, x18, [x8, #152]\n"
    "    ldp  x19, x20, [x8, #168]\n"
    "    ldp  x21, x22, [x8, #184]\n"
    "    ldp  x23, x24, [x8, #200]\n"
    "    ldp  x25, x26, [x8, #216]\n"
    "    ldp  x27, x28, [x8, #232]\n"
    "    ldr  x29, [x8, #248]\n"
    /* 3. the trap. x0-x8, lr, sp and pc are set by the kernel. */
    ".global RexResumeTrap\n"
    "RexResumeTrap:\n"
    "    udf  #0x5245\n"
    ".size RexResumeFromException, .-RexResumeFromException\n");

extern "C" __attribute__((noreturn)) void RexResumeFromException(ThreadExceptionDump* ctx);

namespace
{
    constexpr uint32_t kEcDataAbortLower = 0x24, kEcDataAbortSame = 0x25;

    void FatalLine(const char* what, uint64_t pc, uint64_t far)
    {
        // No stdio here: the faulting thread may hold its locks.
        char text[96];
        char* o = text;
        auto put = [&](const char* s) { while (*s) *o++ = *s++; };
        auto hex = [&](uint64_t v) { for (int i = 60; i >= 0; i -= 4) *o++ = "0123456789ABCDEF"[(v >> i) & 15]; };
        put(what); put(" pc="); hex(pc); put(" far="); hex(far);
        svcOutputDebugString(text, size_t(o - text));
    }
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx)
{
    const uint32_t ec = ctx->esr >> 26;
    const uint64_t far = ctx->far.x;
    if ((ec == kEcDataAbortLower || ec == kEcDataAbortSame) && dao::kernel::sw::InWindow(far)
        && dao::kernel::sw::FaultIn(far))
        RexResumeFromException(ctx);   // map is done, retry the same instruction
    FatalLine("dao-guest-memory: unhandled fault", ctx->pc.x, far);
    diagAbortWithResult(MAKERESULT(Module_Libnx, 102));
    __builtin_unreachable();
}
#endif
