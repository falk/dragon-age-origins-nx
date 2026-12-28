"""Adds the PPC/VMX128 instructions DAO needs to XenonRecomp's recompiler.cpp, and context functions
(see below) for non_volatile_as_local.

Idempotent: run against a pristine recompiler.cpp (keeps a .orig backup).
usage: patch_recompiler.py <path to XenonRecomp/XenonRecomp/recompiler.cpp>
"""
import os
import shutil
import sys

NEW_CASES = r'''
    // ---- DAO additions: instructions XenonRecomp lacked ----

    // D-form loads/stores with update: operands { rT, D, rA }
    case PPC_INST_LHZU:
    case PPC_INST_LHAU:
    case PPC_INST_STHU:
    case PPC_INST_LFSU:
    case PPC_INST_LFDU:
    case PPC_INST_STFSU:
    case PPC_INST_STFDU:
        println("\t{} = {} + {}.u32;", ea(), int32_t(insn.operands[1]), r(insn.operands[2]));
        switch (insn.opcode->id)
        {
        case PPC_INST_LHZU: println("\t{}.u64 = PPC_LOAD_U16({});", r(insn.operands[0]), ea()); break;
        case PPC_INST_LHAU: println("\t{}.s64 = int16_t(PPC_LOAD_U16({}));", r(insn.operands[0]), ea()); break;
        case PPC_INST_STHU: println("\tPPC_STORE_U16({}, {}.u16);", ea(), r(insn.operands[0])); break;
        case PPC_INST_LFSU:
            printSetFlushMode(false);
            println("\t{}.u32 = PPC_LOAD_U32({});", temp(), ea());
            println("\t{}.f64 = double({}.f32);", f(insn.operands[0]), temp());
            break;
        case PPC_INST_LFDU:
            println("\t{}.u64 = PPC_LOAD_U64({});", f(insn.operands[0]), ea());
            break;
        case PPC_INST_STFSU:
            printSetFlushMode(false);
            println("\t{}.f32 = float({}.f64);", temp(), f(insn.operands[0]));
            println("\tPPC_STORE_U32({}, {}.u32);", ea(), temp());
            break;
        case PPC_INST_STFDU:
            println("\tPPC_STORE_U64({}, {}.u64);", ea(), f(insn.operands[0]));
            break;
        }
        println("\t{}.u32 = {};", r(insn.operands[2]), ea());
        break;

    // X-form loads/stores with update: operands { rT, rA, rB }
    case PPC_INST_LBZUX:
    case PPC_INST_LHZUX:
    case PPC_INST_LWZUX:
    case PPC_INST_LWAUX:
    case PPC_INST_LFSUX:
    case PPC_INST_LFDUX:
    case PPC_INST_STBUX:
    case PPC_INST_STHUX:
    case PPC_INST_STDUX:
    case PPC_INST_STFSUX:
        println("\t{} = {}.u32 + {}.u32;", ea(), r(insn.operands[1]), r(insn.operands[2]));
        switch (insn.opcode->id)
        {
        case PPC_INST_LBZUX: println("\t{}.u64 = PPC_LOAD_U8({});", r(insn.operands[0]), ea()); break;
        case PPC_INST_LHZUX: println("\t{}.u64 = PPC_LOAD_U16({});", r(insn.operands[0]), ea()); break;
        case PPC_INST_LWZUX: println("\t{}.u64 = PPC_LOAD_U32({});", r(insn.operands[0]), ea()); break;
        case PPC_INST_LWAUX: println("\t{}.s64 = int32_t(PPC_LOAD_U32({}));", r(insn.operands[0]), ea()); break;
        case PPC_INST_LFSUX:
            printSetFlushMode(false);
            println("\t{}.u32 = PPC_LOAD_U32({});", temp(), ea());
            println("\t{}.f64 = double({}.f32);", f(insn.operands[0]), temp());
            break;
        case PPC_INST_LFDUX:
            println("\t{}.u64 = PPC_LOAD_U64({});", f(insn.operands[0]), ea());
            break;
        case PPC_INST_STBUX: println("\tPPC_STORE_U8({}, {}.u8);", ea(), r(insn.operands[0])); break;
        case PPC_INST_STHUX: println("\tPPC_STORE_U16({}, {}.u16);", ea(), r(insn.operands[0])); break;
        case PPC_INST_STDUX: println("\tPPC_STORE_U64({}, {}.u64);", ea(), r(insn.operands[0])); break;
        case PPC_INST_STFSUX:
            printSetFlushMode(false);
            println("\t{}.f32 = float({}.f64);", temp(), f(insn.operands[0]));
            println("\tPPC_STORE_U32({}, {}.u32);", ea(), temp());
            break;
        }
        println("\t{}.u32 = {};", r(insn.operands[1]), ea());
        break;

    case PPC_INST_EQV:
        println("\t{}.u64 = ~({}.u64 ^ {}.u64);", r(insn.operands[0]), r(insn.operands[1]), r(insn.operands[2]));
        if (strchr(insn.opcode->name, '.'))
            println("\t{}.compare<int32_t>({}.s32, 0, {});", cr(0), r(insn.operands[0]), xer());
        break;

    case PPC_INST_ADDC:
        println("\t{}.ca = {}.u32 + {}.u32 < {}.u32;", xer(), r(insn.operands[1]), r(insn.operands[2]), r(insn.operands[1]));
        println("\t{}.u64 = {}.u64 + {}.u64;", r(insn.operands[0]), r(insn.operands[1]), r(insn.operands[2]));
        if (strchr(insn.opcode->name, '.'))
            println("\t{}.compare<int32_t>({}.s32, 0, {});", cr(0), r(insn.operands[0]), xer());
        break;

    case PPC_INST_ADDME:
        // rD = rA + CA - 1; carry out unless rA == 0 && CA == 0
        println("\t{}.u8 = ({}.u32 != 0) | {}.ca;", temp(), r(insn.operands[1]), xer());
        println("\t{}.u64 = {}.u64 + {}.ca - 1;", r(insn.operands[0]), r(insn.operands[1]), xer());
        println("\t{}.ca = {}.u8;", xer(), temp());
        if (strchr(insn.opcode->name, '.'))
            println("\t{}.compare<int32_t>({}.s32, 0, {});", cr(0), r(insn.operands[0]), xer());
        break;

    case PPC_INST_SUBFZE:
        // rD = ~rA + CA; carry out only when ~rA == 0xFFFFFFFF and CA == 1
        println("\t{}.u8 = ({}.u32 == 0) & {}.ca;", temp(), r(insn.operands[1]), xer());
        println("\t{}.u64 = ~{}.u64 + {}.ca;", r(insn.operands[0]), r(insn.operands[1]), xer());
        println("\t{}.ca = {}.u8;", xer(), temp());
        if (strchr(insn.opcode->name, '.'))
            println("\t{}.compare<int32_t>({}.s32, 0, {});", cr(0), r(insn.operands[0]), xer());
        break;

    case PPC_INST_BDZF:
    case PPC_INST_BDNZT:
    {
        // operands { BI, target }; BI selects lt/gt/eq/so of cr[BI / 4]
        static constexpr const char* bits[] = { "lt", "gt", "eq", "so" };
        const bool zero = insn.opcode->id == PPC_INST_BDZF;
        const bool want = insn.opcode->id == PPC_INST_BDNZT;
        println("\t--{}.u64;", ctr());
        const auto cond = fmt::format("{}.u32 {} 0 && {}{}.{}", ctr(), zero ? "==" : "!=", want ? "" : "!", cr(insn.operands[0] / 4), bits[insn.operands[0] % 4]);
        if (insn.operands[1] < fn.base || insn.operands[1] >= fn.base + fn.size)
        {
            println("\tif ({}) {{", cond);
            print("\t");
            printFunctionCall(insn.operands[1]);
            println("\t\treturn;");
            println("\t}}");
        }
        else
        {
            println("\tif ({}) goto loc_{:X};", cond, insn.operands[1]);
        }
        break;
    }

    case PPC_INST_BSO:
        printConditionalBranch(false, "so");
        break;

    case PPC_INST_BNS:
        printConditionalBranch(true, "so");
        break;

    case PPC_INST_BSOLR:
        println("\tif ({}.so) return;", cr(insn.operands[0]));
        break;

    case PPC_INST_FRSQRTE:
        // DAO: double precision, no flush mode (DOUBLE_MODELESS)
        println("\t{}.f64 = 1.0 / sqrt({}.f64);", f(insn.operands[0]), f(insn.operands[1]));
        break;

    case PPC_INST_DCBST:
        // no op
        break;

    case PPC_INST_LVEHX:
        // like lvewx: load the containing aligned vector (element position is preserved)
        print("\tsimde_mm_store_si128((simde__m128i*){}.u8, simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)(base + ((", v(insn.operands[0]));
        if (insn.operands[1] != 0)
            print("{}.u32 + ", r(insn.operands[1]));
        println("{}.u32) & ~0xF))), simde_mm_load_si128((simde__m128i*)VectorMaskL)));", r(insn.operands[2]));
        break;

    case PPC_INST_VNOR128:
        println("\tsimde_mm_store_si128((simde__m128i*){}.u8, simde_mm_xor_si128(simde_mm_or_si128(simde_mm_load_si128((simde__m128i*){}.u8), simde_mm_load_si128((simde__m128i*){}.u8)), simde_mm_set1_epi32(-1)));", v(insn.operands[0]), v(insn.operands[1]), v(insn.operands[2]));
        break;

    case PPC_INST_VSEL128:
        // operands { vD, vA, vB, vD }: vD = (vA & ~vD) | (vB & vD)
        println("\tsimde_mm_store_si128((simde__m128i*){}.u8, simde_mm_or_si128(simde_mm_andnot_si128(simde_mm_load_si128((simde__m128i*){}.u8), simde_mm_load_si128((simde__m128i*){}.u8)), simde_mm_and_si128(simde_mm_load_si128((simde__m128i*){}.u8), simde_mm_load_si128((simde__m128i*){}.u8))));", v(insn.operands[0]), v(insn.operands[3]), v(insn.operands[1]), v(insn.operands[3]), v(insn.operands[2]));
        break;

    case PPC_INST_VPKSWSS:
    case PPC_INST_VPKSWSS128:
        // vectors are stored reversed, so the high (vA) half goes second
        println("\tsimde_mm_store_si128((simde__m128i*){}.s16, simde_mm_packs_epi32(simde_mm_load_si128((simde__m128i*){}.s32), simde_mm_load_si128((simde__m128i*){}.s32)));", v(insn.operands[0]), v(insn.operands[2]), v(insn.operands[1]));
        break;

    case PPC_INST_VSUBSHS:
        println("\tsimde_mm_store_si128((simde__m128i*){}.s16, simde_mm_subs_epi16(simde_mm_load_si128((simde__m128i*){}.s16), simde_mm_load_si128((simde__m128i*){}.s16)));", v(insn.operands[0]), v(insn.operands[1]), v(insn.operands[2]));
        break;

    case PPC_INST_VADDSWS:
        for (size_t i = 0; i < 4; i++)
            println("\t{{ int64_t s = int64_t({}.s32[{}]) + {}.s32[{}]; {}.s32[{}] = int32_t(s > 0x7FFFFFFFll ? 0x7FFFFFFFll : (s < -0x80000000ll ? -0x80000000ll : s)); }}", v(insn.operands[1]), i, v(insn.operands[2]), i, vTemp(), i);
        println("\t{} = {};", v(insn.operands[0]), vTemp());
        break;

    case PPC_INST_VCFPUXWS128:
    {
        // float -> u32 with saturation, scaled by 2^uimm; NaN and negatives become 0
        // DAO: a denormal gives 0 in either flush mode (DOUBLE_MODELESS)
        const float scale = ldexp(1.0f, int32_t(insn.operands[2]));
        for (size_t i = 0; i < 4; i++)
        {
            println("\t{{ float x = {}.f32[{}] * float({});{}.u32[{}] = !(x > 0.0f) ? 0u : (x >= 4294967296.0f ? 0xFFFFFFFFu : uint32_t(x)); }}",
                v(insn.operands[1]), i, scale, vTemp(), i);
        }
        println("\t{} = {};", v(insn.operands[0]), vTemp());
        break;
    }

    case PPC_INST_VCMPBFP:
    case PPC_INST_VCMPBFP128:
        // bounds compare: bit31 = !(a <= b), bit30 = !(a >= -b); NaN sets both
        printSetFlushMode(true);
        println("\tsimde_mm_store_si128((simde__m128i*){}.u8, simde_mm_or_si128("
            "simde_mm_andnot_si128(simde_mm_castps_si128(simde_mm_cmple_ps(simde_mm_load_ps({}.f32), simde_mm_load_ps({}.f32))), simde_mm_set1_epi32(int(0x80000000))), "
            "simde_mm_andnot_si128(simde_mm_castps_si128(simde_mm_cmpge_ps(simde_mm_load_ps({}.f32), simde_mm_xor_ps(simde_mm_load_ps({}.f32), simde_mm_castsi128_ps(simde_mm_set1_epi32(int(0x80000000)))))), simde_mm_set1_epi32(0x40000000))));",
            vTemp(), v(insn.operands[1]), v(insn.operands[2]), v(insn.operands[1]), v(insn.operands[2]));
        println("\t{} = {};", v(insn.operands[0]), vTemp());
        if (strchr(insn.opcode->name, '.'))
        {
            println("\t{}.lt = 0; {}.gt = 0; {}.so = 0;", cr(6), cr(6), cr(6));
            println("\t{}.eq = simde_mm_movemask_epi8(simde_mm_cmpeq_epi32(simde_mm_load_si128((simde__m128i*){}.u8), simde_mm_setzero_si128())) == 0xFFFF;", cr(6), vTemp());
        }
        break;

'''

OLD_VCMPBFP = '''    case PPC_INST_VCMPBFP:
    case PPC_INST_VCMPBFP128:
        println("\\t__builtin_debugtrap();");
        break;

'''

OLD_BDNZF = '''        // NOTE: assuming eq here as a shortcut because all the instructions in the game do that
        println("\\t--{}.u64;", ctr());
        println("\\tif ({}.u32 != 0 && !{}.eq) goto loc_{:X};", ctr(), cr(insn.operands[0] / 4), insn.operands[1]);'''

NEW_BDNZF = '''    {
        // BI selects lt/gt/eq/so of cr[BI / 4] (upstream assumed eq)
        static constexpr const char* bits[] = { "lt", "gt", "eq", "so" };
        println("\\t--{}.u64;", ctr());
        println("\\tif ({}.u32 != 0 && !{}.{}) goto loc_{:X};", ctr(), cr(insn.operands[0] / 4), bits[insn.operands[0] % 4], insn.operands[1]);
    }'''

ANCHOR = '    default:\n        return false;\n    }'

# mftb must tick at the 360's 49.875 MHz, not the host TSC rate.
OLD_MFTB = '''        println("\\t{}.u64 = __rdtsc();", r(insn.operands[0]));'''
NEW_MFTB = '''        println("\\t{}.u64 = PPC_QUERY_TIMEBASE();", r(insn.operands[0]));'''

# Memory barriers: upstream drops lwsync/sync/eieio, which only x86's TSO (and the volatile
# guest accesses) gets away with. On ARM hosts they must order memory between threads.
FENCES = {
    'LWSYNC': 'PPC_FENCE_LWSYNC',
    'SYNC': 'PPC_FENCE_SYNC',
    'EIEIO': 'PPC_FENCE_SYNC',
}
OLD_FENCE = '''    case PPC_INST_{0}:
        // no op
        break;'''
NEW_FENCE = '''    case PPC_INST_{0}:
        println("\\t{1}();");
        break;'''

# ...which the runtime provides through this hook in the generated ppc_context.h.
CONTEXT_ANCHOR = '#define PPC_MEMORY_SIZE 0x100000000ull'
CONTEXT_ADDITION = '''#define PPC_MEMORY_SIZE 0x100000000ull

#ifndef PPC_QUERY_TIMEBASE
uint64_t PPCQueryTimebase() noexcept;
#define PPC_QUERY_TIMEBASE() PPCQueryTimebase()
#endif

// lwsync orders all but store-load (acquire-release), sync and eieio everything. x86's TSO
// already gives what the guest relies on (guest accesses are volatile, so the compiler
// keeps their order); ARM hosts need the barrier.
#ifndef PPC_FENCE_LWSYNC
#if defined(__aarch64__) || defined(_M_ARM64)
#define PPC_FENCE_LWSYNC() __atomic_thread_fence(__ATOMIC_ACQ_REL)
#define PPC_FENCE_SYNC() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
#define PPC_FENCE_LWSYNC() ((void)0)
#define PPC_FENCE_SYNC() ((void)0)
#endif
#endif

// stwcx./stdcx.: isync isn't emitted, so the CAS carries the lock idiom's acquire; acq_rel drops __sync's trailing dmb.
#ifndef PPC_RESERVED_CAS
#if defined(__aarch64__) && defined(__GNUC__)
#define PPC_RESERVED_CAS(p, expected, desired) ({ __typeof__(*(p)) daoExpected_ = (expected); \\
    __typeof__(*(p)) daoDesired_ = (desired); __atomic_compare_exchange_n((p), &daoExpected_, daoDesired_, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); })
#else
#define PPC_RESERVED_CAS(p, expected, desired) __sync_bool_compare_and_swap((p), (expected), (desired))
#endif
#endif

// fmadd and its variants (patch_recompiler.py FUSED): one rounding, as on the console, where the host has FMA.
#ifndef PPC_FMA
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__FMA__)
#define PPC_FMA(a, b, c) __builtin_fma((a), (b), (c))
#else
#define PPC_FMA(a, b, c) ((a) * (b) + (c))
#endif
#endif

// The helpers below are forced inline (GCC left ~65,000 calls to them out of line in large functions); their
// rare denormal paths stay out of line.
#if defined(__GNUC__) || defined(__clang__)
#define PPC_FORCE_INLINE inline __attribute__((always_inline))
#define PPC_COLD __attribute__((cold, noinline))
#else
#define PPC_FORCE_INLINE __forceinline
#define PPC_COLD __declspec(noinline)
#endif

// Single <-> double conversions (lfs, stfs) that give the scalar FPU's result in either flush
// mode (patch_recompiler.py SINGLE_CONVERSIONS). Flush-to-zero only changes a denormal single:
// read, it is built from its mantissa (an exact, normal double); written, a result in the
// single's denormal range is rounded at 2^-149 by hand. Everything else converts as before.
PPC_COLD inline double PPCDenormalSingleToDouble(uint32_t bits) noexcept
{
    const double magnitude = double(bits & 0x007FFFFFu) * 0x1p-149;
    return (bits & 0x80000000u) ? -magnitude : magnitude;
}

PPC_FORCE_INLINE double PPCSingleToDouble(uint32_t bits) noexcept
{
    if (((bits & 0x7FFFFFFFu) - 1u) < 0x007FFFFFu) [[unlikely]]
        return PPCDenormalSingleToDouble(bits);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return double(value);
}

PPC_COLD inline uint32_t PPCDoubleToDenormalSingle(double value) noexcept
{
    // The mantissa in units of 2^-149, rounded as float() would (2^23 is the smallest normal).
    const uint32_t mantissa = uint32_t(std::nearbyint(std::fabs(value) * 0x1p149));
    return (std::signbit(value) ? 0x80000000u : 0u) | mantissa;
}

PPC_FORCE_INLINE uint32_t PPCDoubleToSingle(double value) noexcept
{
    const double magnitude = std::fabs(value);
    if (magnitude < 0x1p-126 && magnitude >= 0x1p-150) [[unlikely]]
        return PPCDoubleToDenormalSingle(value);
    const float single = float(value);
    uint32_t bits;
    std::memcpy(&bits, &single, sizeof(bits));
    return bits;
}

// Rounds a double to single precision as the scalar FPU does, in either flush mode (patch_recompiler.py
// SINGLE_ARITHMETIC): a result in the single's denormal range is rounded at 2^-149 by hand (a normal double).
PPC_COLD inline double PPCRoundDenormalSingle(double value) noexcept
{
    return std::nearbyint(value * 0x1p149) * 0x1p-149;
}

PPC_FORCE_INLINE double PPCRoundSingle(double value) noexcept
{
#ifdef DAO_EXACT_SINGLE_DENORMALS
    if (std::fabs(value) < 0x1p-126 && value != 0.0) [[unlikely]]
        return PPCRoundDenormalSingle(value);
#endif
    return double(float(value));
}'''


# ---- Context functions: non_volatile_as_local with functions that share their caller's registers ----
# MSVC's __finally/__except funclets run on their parent's frame (r12) and read the parent's r14-r31,
# and setjmp's callers get ctx back after a longjmp; with r14-r31/f14-f31 as C++ locals both break.
# The TOML's context_functions keep those registers in ctx: a call into one first writes the caller's
# locals to ctx (funclets preserve them, so nothing is read back). The __save/__rest helpers count as
# context functions too, so the context functions' own calls to them still work. ctx's values belong
# to a context function further up the stack, so such a call keeps them around it.

CONFIG_H_ANCHOR = '    uint32_t setJmpAddress = 0;\n'
CONFIG_H_ADDITION = CONFIG_H_ANCHOR + '    std::unordered_set<uint32_t> contextFunctions; // DAO: r14-r31, f14-f31 stay in ctx\n'

CONFIG_CPP_ANCHOR = '        setJmpAddress = main["setjmp_address"].value_or(0u);\n'
CONFIG_CPP_ADDITION = CONFIG_CPP_ANCHOR + r"""        if (auto* list = main["context_functions"].as_array())
        {
            for (auto& entry : *list)
                contextFunctions.insert(*entry.value<uint32_t>());
        }
"""

LOCALS_ANCHOR = '    // TODO: we could cache these formats in an array\n'
LOCALS_ADDITION = ('    // DAO: context functions keep the non-volatile registers in ctx.\n'
                   '    const bool nvLocal = config.nonVolatileRegistersAsLocalVariables && !config.contextFunctions.count(fn.base) != 0;\n'
                   + LOCALS_ANCHOR)

CALL_ANCHOR = '                        println("\\t{}(ctx, base);", targetSymbol->name);\n'
CALL_ADDITION = r"""                        if (nvLocal && config.contextFunctions.count(address) != 0)
                        {
                            // DAO: a funclet (or setjmp's caller) reads its caller's registers from ctx. ctx's
                            // own values belong to a context function further up: kept around the call.
                            println("\t{{");
                            println("\t\tPPCRegister daoSaved_[36];");
                            for (size_t i = 14; i < 32; i++)
                                println("\t\tdaoSaved_[{}] = ctx.r{}; ctx.r{} = {};", i - 14, i, i, r(i));
                            for (size_t i = 14; i < 32; i++)
                                println("\t\tdaoSaved_[{}] = ctx.f{}; ctx.f{} = {};", i + 4, i, i, f(i));
                            println("\t\t{}(ctx, base);", targetSymbol->name);
                            for (size_t i = 14; i < 32; i++)
                                println("\t\tctx.r{} = daoSaved_[{}];", i, i - 14);
                            for (size_t i = 14; i < 32; i++)
                                println("\t\tctx.f{} = daoSaved_[{}];", i, i + 4);
                            println("\t}}");
                        }
                        else
""" + CALL_ANCHOR

DEFINE_OLD = '        if (config.nonVolatileRegistersAsLocalVariables)\n            println("#define PPC_CONFIG_NON_VOLATILE_AS_LOCAL");'
DEFINE_NEW = ('        // DAO: with context functions, ctx keeps r14-r31 (they use them), so no define.\n'
              '        if (config.nonVolatileRegistersAsLocalVariables && config.contextFunctions.empty())\n'
              '            println("#define PPC_CONFIG_NON_VOLATILE_AS_LOCAL");')


def patch_config_h_text(s):
    assert s.count(CONFIG_H_ANCHOR) == 1, 'config.h anchor'
    return '#include <unordered_set>\n' + s.replace(CONFIG_H_ANCHOR, CONFIG_H_ADDITION)


def patch_config_cpp_text(s):
    assert s.count(CONFIG_CPP_ANCHOR) == 1, 'config.cpp anchor'
    return s.replace(CONFIG_CPP_ANCHOR, CONFIG_CPP_ADDITION)


def patch_context_functions(s):
    import re
    for needle in (LOCALS_ANCHOR, CALL_ANCHOR, DEFINE_OLD):
        assert s.count(needle) == 1, needle[:60]
    s = s.replace(LOCALS_ANCHOR, LOCALS_ADDITION).replace(CALL_ANCHOR, CALL_ADDITION).replace(DEFINE_OLD, DEFINE_NEW)
    for old in ('(config.nonVolatileRegistersAsLocalVariables && index >= 14)',
                '(config.nonVolatileRegistersAsLocalVariables && ((index >= 14',
                'if (config.nonVolatileRegistersAsLocalVariables && (targetSymbol->name.find("__rest")'):
        assert s.count(old) >= 1, old
        s = s.replace(old, old.replace('config.nonVolatileRegistersAsLocalVariables', 'nvLocal'))
    # The save/restore helpers: context functions call them, on ctx.
    s, n = re.subn(r'(\n(\s*)(\w+)\.base = config\.(?:rest|save)\w+Address \+ [^;]+;)',
                   r'\1\n\2config.contextFunctions.insert(\3.base);', s)
    assert n == 8, n
    return s


def write_if_changed(path, text):
    """Writes text unless the file already has it (keeps the timestamp, so builds stay incremental)."""
    if os.path.exists(path) and open(path, encoding='utf-8', newline='').read() == text:
        return False
    open(path, 'w', encoding='utf-8', newline='').write(text)
    return True


def read(path):
    return open(path, encoding='utf-8').read()


def patch_file(path, transform, marker):
    """Writes transform(original) to path. The original is kept next to it as .orig, for as
    long as the file is still that original or a patched form of it (marker: text only a
    patched file has, so an older version of this script's patch counts too): a checkout of
    another version replaces the file, and that version becomes the original."""
    orig = path + '.orig'
    current = read(path)
    if not os.path.exists(orig) or (current not in (read(orig), transform(read(orig))) and marker not in current):
        shutil.copyfile(path, orig)
    if write_if_changed(path, transform(read(orig))):
        print('patched', path)


OLD_CR_COMPARE = '''    inline void compare(double left, double right) noexcept
    {
        un = __builtin_isnan(left) || __builtin_isnan(right);
        lt = !un && (left < right);
        gt = !un && (left > right);
        eq = !un && (left == right);
    }'''
NEW_CR_COMPARE = '''    PPC_FORCE_INLINE void compare(double left, double right) noexcept
    {
        un = __builtin_isnan(left) || __builtin_isnan(right);
        lt = !un && (left < right);
        gt = !un && (left > right);
        eq = !un && (left == right);
    }

    PPC_FORCE_INLINE void compare(float left, float right) noexcept
    {
        un = __builtin_isnan(left) || __builtin_isnan(right);
        lt = !un && (left < right);
        gt = !un && (left > right);
        eq = !un && (left == right);
    }

    PPC_FORCE_INLINE void compare(float left, double right) noexcept { compare(double(left), right); }
    PPC_FORCE_INLINE void compare(double left, float right) noexcept { compare(left, double(right)); }'''

OLD_NEON_HELPERS = '''inline simde__m128i simde_mm_adds_epu32(simde__m128i a, simde__m128i b)
{
    return simde_mm_add_epi32(a, simde_mm_min_epu32(simde_mm_xor_si128(a, simde_mm_cmpeq_epi32(a, a)), b));
}

inline simde__m128i simde_mm_avg_epi8(simde__m128i a, simde__m128i b)
{
    simde__m128i c = simde_mm_set1_epi8(char(128));
    return simde_mm_xor_si128(c, simde_mm_avg_epu8(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
}

inline simde__m128i simde_mm_avg_epi16(simde__m128i a, simde__m128i b)
{
    simde__m128i c = simde_mm_set1_epi16(short(32768));
    return simde_mm_xor_si128(c, simde_mm_avg_epu16(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
}

inline simde__m128 simde_mm_cvtepu32_ps_(simde__m128i src1)
{
    simde__m128i xmm1 = simde_mm_add_epi32(src1, simde_mm_set1_epi32(127));
    simde__m128i xmm0 = simde_mm_slli_epi32(src1, 31 - 8);
    xmm0 = simde_mm_srli_epi32(xmm0, 31);
    xmm0 = simde_mm_add_epi32(xmm0, xmm1);
    xmm0 = simde_mm_srai_epi32(xmm0, 8);
    xmm0 = simde_mm_add_epi32(xmm0, simde_mm_set1_epi32(0x4F800000));
    simde__m128 xmm2 = simde_mm_cvtepi32_ps(src1);
    return simde_mm_blendv_ps(xmm2, simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(src1));
}

inline simde__m128i simde_mm_perm_epi8_(simde__m128i a, simde__m128i b, simde__m128i c)
{
    simde__m128i d = simde_mm_set1_epi8(0xF);
    simde__m128i e = simde_mm_sub_epi8(d, simde_mm_and_si128(c, d));
    return simde_mm_blendv_epi8(simde_mm_shuffle_epi8(a, e), simde_mm_shuffle_epi8(b, e), simde_mm_slli_epi32(c, 3));
}

inline simde__m128i simde_mm_cmpgt_epu8(simde__m128i a, simde__m128i b)
{
    simde__m128i c = simde_mm_set1_epi8(char(128));
    return simde_mm_cmpgt_epi8(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
}

inline simde__m128i simde_mm_cmpgt_epu16(simde__m128i a, simde__m128i b)
{
    simde__m128i c = simde_mm_set1_epi16(short(32768));
    return simde_mm_cmpgt_epi16(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
}

inline simde__m128i simde_mm_vctsxs(simde__m128 src1)
{
    simde__m128 xmm2 = simde_mm_cmpunord_ps(src1, src1);
    simde__m128i xmm0 = simde_mm_cvttps_epi32(src1);
    simde__m128i xmm1 = simde_mm_cmpeq_epi32(xmm0, simde_mm_set1_epi32(INT_MIN));
    xmm1 = simde_mm_andnot_si128(simde_mm_castps_si128(src1), xmm1);
    simde__m128 dest = simde_mm_blendv_ps(simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(simde_mm_set1_epi32(INT_MAX)), simde_mm_castsi128_ps(xmm1));
    return simde_mm_andnot_si128(simde_mm_castps_si128(xmm2), simde_mm_castps_si128(dest));
}'''

NEW_NEON_HELPERS = '''inline simde__m128i simde_mm_adds_epu32(simde__m128i a, simde__m128i b)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_u32(vqaddq_u32(vreinterpretq_u32_s64(a), vreinterpretq_u32_s64(b)));
#else
    return simde_mm_add_epi32(a, simde_mm_min_epu32(simde_mm_xor_si128(a, simde_mm_cmpeq_epi32(a, a)), b));
#endif
}

inline simde__m128i simde_mm_avg_epi8(simde__m128i a, simde__m128i b)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_s8(vrhaddq_s8(vreinterpretq_s8_s64(a), vreinterpretq_s8_s64(b)));
#else
    simde__m128i c = simde_mm_set1_epi8(char(128));
    return simde_mm_xor_si128(c, simde_mm_avg_epu8(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
#endif
}

inline simde__m128i simde_mm_avg_epi16(simde__m128i a, simde__m128i b)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_s16(vrhaddq_s16(vreinterpretq_s16_s64(a), vreinterpretq_s16_s64(b)));
#else
    simde__m128i c = simde_mm_set1_epi16(short(32768));
    return simde_mm_xor_si128(c, simde_mm_avg_epu16(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
#endif
}

inline simde__m128 simde_mm_cvtepu32_ps_(simde__m128i src1)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vcvtq_f32_u32(vreinterpretq_u32_s64(src1));
#else
    simde__m128i xmm1 = simde_mm_add_epi32(src1, simde_mm_set1_epi32(127));
    simde__m128i xmm0 = simde_mm_slli_epi32(src1, 31 - 8);
    xmm0 = simde_mm_srli_epi32(xmm0, 31);
    xmm0 = simde_mm_add_epi32(xmm0, xmm1);
    xmm0 = simde_mm_srai_epi32(xmm0, 8);
    xmm0 = simde_mm_add_epi32(xmm0, simde_mm_set1_epi32(0x4F800000));
    simde__m128 xmm2 = simde_mm_cvtepi32_ps(src1);
    return simde_mm_blendv_ps(xmm2, simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(src1));
#endif
}

inline simde__m128i simde_mm_perm_epi8_(simde__m128i a, simde__m128i b, simde__m128i c)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    uint8x16x2_t tbl = {{ vreinterpretq_u8_s64(a), vreinterpretq_u8_s64(b) }};
    uint8x16_t idx = veorq_u8(vandq_u8(vreinterpretq_u8_s64(c), vdupq_n_u8(0x1F)), vdupq_n_u8(0x0F));
    return vreinterpretq_s64_u8(vqtbl2q_u8(tbl, idx));
#else
    simde__m128i d = simde_mm_set1_epi8(0xF);
    simde__m128i e = simde_mm_sub_epi8(d, simde_mm_and_si128(c, d));
    return simde_mm_blendv_epi8(simde_mm_shuffle_epi8(a, e), simde_mm_shuffle_epi8(b, e), simde_mm_slli_epi32(c, 3));
#endif
}

inline simde__m128i simde_mm_cmpgt_epu8(simde__m128i a, simde__m128i b)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_u8(vcgtq_u8(vreinterpretq_u8_s64(a), vreinterpretq_u8_s64(b)));
#else
    simde__m128i c = simde_mm_set1_epi8(char(128));
    return simde_mm_cmpgt_epi8(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
#endif
}

inline simde__m128i simde_mm_cmpgt_epu16(simde__m128i a, simde__m128i b)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_u16(vcgtq_u16(vreinterpretq_u16_s64(a), vreinterpretq_u16_s64(b)));
#else
    simde__m128i c = simde_mm_set1_epi16(short(32768));
    return simde_mm_cmpgt_epi16(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
#endif
}

inline simde__m128i simde_mm_vctsxs(simde__m128 src1)
{
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
    return vreinterpretq_s64_s32(vcvtq_s32_f32(src1));
#else
    simde__m128 xmm2 = simde_mm_cmpunord_ps(src1, src1);
    simde__m128i xmm0 = simde_mm_cvttps_epi32(src1);
    simde__m128i xmm1 = simde_mm_cmpeq_epi32(xmm0, simde_mm_set1_epi32(INT_MIN));
    xmm1 = simde_mm_andnot_si128(simde_mm_castps_si128(src1), xmm1);
    simde__m128 dest = simde_mm_blendv_ps(simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(simde_mm_set1_epi32(INT_MAX)), simde_mm_castsi128_ps(xmm1));
    return simde_mm_andnot_si128(simde_mm_castps_si128(xmm2), simde_mm_castps_si128(dest));
#endif
}'''


def patch_context_text(s):
    assert s.count(CONTEXT_ANCHOR) == 1, 'ppc_context anchor'
    assert s.count(OLD_CR_COMPARE) == 1, 'cr compare'
    assert s.count(OLD_NEON_HELPERS) == 1, 'neon helpers'
    return (s.replace(CONTEXT_ANCHOR, CONTEXT_ADDITION)
             .replace(OLD_CR_COMPARE, NEW_CR_COMPARE)
             .replace(OLD_NEON_HELPERS, NEW_NEON_HELPERS))


# Float instructions that only move bits: a 64-bit load or store, a register copy, a sign-bit
# operation, or storing a register's low word. Flush-to-zero can't change their result, but
# XenonRecomp switched the FPU out of the vector unit's flush mode before each one, and an FPCR
# write is slow on the console's A57 (on x86 an MXCSR write is no better). In vector code that
# keeps floats in memory, each lfd/stfd/fmr between two vector operations cost two such writes.
# lfs/stfs stay: they convert between single and double, which flush-to-zero does change.
MODELESS = ('FMR', 'FNEG', 'FABS', 'FNABS', 'LFD', 'LFDX', 'STFD', 'STFDX', 'STFIWX')
OLD_MODELESS = '    case PPC_INST_{0}:\n        printSetFlushMode(false);\n'
NEW_MODELESS = '    case PPC_INST_{0}:\n        // DAO: a bit move, no flush mode (patch_recompiler.py MODELESS)\n'


# lfs/stfs and their indexed and update forms convert between single and double, which
# flush-to-zero changes for denormal singles only. With PPCSingleToDouble/PPCDoubleToSingle (above)
# they give the same result in either mode, so they no longer switch the FPU out of the vector
# unit's flush mode: lfs alone caused 919 of the 1,204 unconditional switches back in ppc_switch/, and
# a profile under Ryubing had 11-12% of the game and render threads and 25% of the audio mixer's
# right after an FPCR write.
SINGLE_LOADS = ('LFS', 'LFSX')
SINGLE_STORES = ('STFS', 'STFSX')
SINGLE_UPDATES = ('LFSU', 'STFSU', 'LFSUX', 'STFSUX')
OLD_SINGLE_UPDATE = '        case PPC_INST_{0}:\n            printSetFlushMode(false);\n'
NEW_SINGLE_UPDATE = '        case PPC_INST_{0}:\n            // DAO: either flush mode (SINGLE_CONVERSIONS)\n'
OLD_TO_DOUBLE = r'println("\t{}.f64 = double({}.f32);", f(insn.operands[0]), temp());'
NEW_TO_DOUBLE = r'println("\t{}.f64 = PPCSingleToDouble({}.u32);", f(insn.operands[0]), temp());'
OLD_TO_SINGLE = r'println("\t{}.f32 = float({}.f64);", temp(), f(insn.operands[0]));'
NEW_TO_SINGLE = r'println("\t{}.u32 = PPCDoubleToSingle({}.f64);", temp(), f(insn.operands[0]));'


# Double-precision scalar operations and int/float vector conversions: flush-to-zero changes them only for a double
# denormal (below 2^-1022; a single's denormal is a normal double) or not at all (an integer converted, a denormal
# rounded or truncated to an integer gives 0 either way). They no longer switch modes: fcmpu alone was 334 of the
# 1,313 unconditional FPCR writes left in ppc_switch/, frsqrte 132. FCTID stays (its rounding mode can round a
# denormal away from 0), as do all single-precision arithmetic, compares, min/max and vrfim/vrfip.
DOUBLE_MODELESS = ('FADD', 'FSUB', 'FMUL', 'FDIV', 'FMADD', 'FMSUB', 'FNMSUB', 'FSQRT', 'FSEL', 'FCMPU', 'FCTIDZ',
                   'FCTIWZ', 'FCFID')
VECTOR_MODELESS = ('VRFIN128', 'VRFIZ128', 'VCFPSXWS128')
VECTOR_MODELESS_BLOCK = ('VCSXWFP128', 'VCUXWFP128')
NEW_DOUBLE_MODELESS = '    case PPC_INST_{0}:\n        // DAO: no flush mode (patch_recompiler.py DOUBLE_MODELESS)\n'


# fmadd and its variants round once on the console. Generated as PPC_FMA (ppc_context.h): fused where the
# host has FMA (one A57 instruction for the two before; rexglue-sdk-nx uses std::fma too), the old multiply
# and add on an x86 build without FMA (sandybridge), where std::fma would be a library call.
FUSED = {
    '{}.f64 = {}.f64 * {}.f64 + {}.f64;': '{}.f64 = PPC_FMA({}.f64, {}.f64, {}.f64);',
    '{}.f64 = double(float({}.f64 * {}.f64 + {}.f64));': '{}.f64 = double(float(PPC_FMA({}.f64, {}.f64, {}.f64)));',
    '{}.f64 = {}.f64 * {}.f64 - {}.f64;': '{}.f64 = PPC_FMA({}.f64, {}.f64, -{}.f64);',
    '{}.f64 = double(float({}.f64 * {}.f64 - {}.f64));': '{}.f64 = double(float(PPC_FMA({}.f64, {}.f64, -{}.f64)));',
    '{}.f64 = double(float(-({}.f64 * {}.f64 + {}.f64)));': '{}.f64 = double(float(-PPC_FMA({}.f64, {}.f64, {}.f64)));',
    '{}.f64 = -({}.f64 * {}.f64 - {}.f64);': '{}.f64 = -PPC_FMA({}.f64, {}.f64, -{}.f64);',
    '{}.f64 = double(float(-({}.f64 * {}.f64 - {}.f64)));': '{}.f64 = double(float(-PPC_FMA({}.f64, {}.f64, -{}.f64)));',
}


# rlwinm rD,rS,n,0,31-n (slwi, 32,753 of the 71,876 rlwinm in ppc_switch) as the plain shift it is. GCC turned
# the 64-bit rotate and mask into ror + and (two A57 instructions) and could not fold it into an address.
OLD_RLWINM = ('''    case PPC_INST_RLWINM:
        println("\\t{}.u64 = __builtin_rotateleft64({}.u32 | ({}.u64 << 32), {}) & 0x{:X};", r(insn.operands[0]), r(insn.operands[1]), r(insn.operands[1]), insn.operands[2], ComputeMask(insn.operands[3] + 32, insn.operands[4] + 32));
''')
NEW_RLWINM = ('''    case PPC_INST_RLWINM:
        // DAO: a left shift as one (patch_recompiler.py OLD_RLWINM)
        if (insn.operands[3] == 0 && insn.operands[2] + insn.operands[4] == 31)
            println("\\t{}.u64 = uint32_t({}.u32 << {});", r(insn.operands[0]), r(insn.operands[1]), insn.operands[2]);
        else
            println("\\t{}.u64 = __builtin_rotateleft64({}.u32 | ({}.u64 << 32), {}) & 0x{:X};", r(insn.operands[0]), r(insn.operands[1]), r(insn.operands[1]), insn.operands[2], ComputeMask(insn.operands[3] + 32, insn.operands[4] + 32));
''')


def patch_rlwinm(s):
    assert s.count(OLD_RLWINM) == 1, 'rlwinm'
    return s.replace(OLD_RLWINM, NEW_RLWINM)


def patch_fused(s):
    for old, new in FUSED.items():
        old, new = 'println("\\t' + old + '"', 'println("\\t' + new + '"'
        assert s.count(old) == 1, old
        s = s.replace(old, new)
    return s


# Single-precision arithmetic computes in double and rounds to single; flush-to-zero changes only a result in the
# single's denormal range, which PPCRoundSingle rounds by hand. So they no longer switch the FPU out of the vector
# unit's flush mode: interleaved with vector code they caused ~1 million FPCR writes per second in Highever
# (37,700 per frame under Ryubing; sub_82595468 alone 30%). FCTID stays (rounds with the guest's mode on a denormal).
SINGLE_ARITHMETIC = ('FADDS', 'FSUBS', 'FMULS', 'FDIVS', 'FMADDS', 'FMSUBS', 'FNMADDS', 'FNMSUBS', 'FSQRTS', 'FRSP',
                     'FRES')


def patch_single_arithmetic(s):
    for insn in SINGLE_ARITHMETIC:
        head = OLD_MODELESS.format(insn)
        assert s.count(head) == 1, head
        start = s.index(head)
        end = s.index('        break;\n', start)
        block = s[start:end]
        if insn == 'FRES':
            body = block.replace('= float(1.0 / {}.f64);', '= PPCRoundSingle(1.0 / {}.f64);')
        else:
            assert block.count('= double(float(') == 1 and block.count('));", ') == 1, insn
            body = block.replace('= double(float(', '= PPCRoundSingle(').replace('));", ', ');", ')
        assert 'PPCRoundSingle' in body, insn
        body = body.replace(head, '    case PPC_INST_{0}:\n        // DAO: either flush mode (SINGLE_ARITHMETIC)\n'.format(insn))
        s = s[:start] + body + s[end:]
    return s


def patch_double_modeless(s):
    pairs = [(OLD_MODELESS.format(i), NEW_DOUBLE_MODELESS.format(i)) for i in DOUBLE_MODELESS]
    pairs += [('    case PPC_INST_{0}:\n        printSetFlushMode(true);\n'.format(i), NEW_DOUBLE_MODELESS.format(i))
              for i in VECTOR_MODELESS]
    pairs += [('    case PPC_INST_{0}:\n    {{\n        printSetFlushMode(true);\n'.format(i),
               '    case PPC_INST_{0}:\n    {{\n        // DAO: no flush mode (patch_recompiler.py DOUBLE_MODELESS)\n'.format(i))
              for i in VECTOR_MODELESS_BLOCK]
    for old, new in pairs:
        assert s.count(old) == 1, old
        s = s.replace(old, new)
    return s


def patch_single_conversions(s):
    assert s.count(OLD_TO_DOUBLE) == 4 and s.count(OLD_TO_SINGLE) == 4, 'single conversions'
    for insn in SINGLE_LOADS + SINGLE_STORES:
        old = OLD_MODELESS.format(insn)
        assert s.count(old) == 1, old
        s = s.replace(old, '    case PPC_INST_{0}:\n        // DAO: either flush mode (SINGLE_CONVERSIONS)\n'.format(insn))
    for insn in SINGLE_UPDATES:
        old = OLD_SINGLE_UPDATE.format(insn)
        assert s.count(old) == 1, old
        s = s.replace(old, NEW_SINGLE_UPDATE.format(insn))
    return s.replace(OLD_TO_DOUBLE, NEW_TO_DOUBLE).replace(OLD_TO_SINGLE, NEW_TO_SINGLE)


# stwcx./stdcx. through PPC_RESERVED_CAS (ppc_context.h): acquire-release on ARM hosts instead of a full barrier.
OLD_RESERVED_CAS = 'print("\\t{}.eq = __sync_bool_compare_and_swap(reinterpret_cast<'
NEW_RESERVED_CAS = 'print("\\t{}.eq = PPC_RESERVED_CAS(reinterpret_cast<'


def patch_recompiler_text(s):
    assert s.count(OLD_RESERVED_CAS) == 2, 'reserved cas'
    s = s.replace(OLD_RESERVED_CAS, NEW_RESERVED_CAS)
    for needle in (ANCHOR, OLD_VCMPBFP, OLD_BDNZF, OLD_MFTB) + tuple(OLD_FENCE.format(i) for i in FENCES) + \
            tuple(OLD_MODELESS.format(i) for i in MODELESS):
        assert s.count(needle) == 1, needle[:60]
    for insn in MODELESS:
        s = s.replace(OLD_MODELESS.format(insn), NEW_MODELESS.format(insn))
    s = s.replace(OLD_VCMPBFP, '').replace(OLD_BDNZF, NEW_BDNZF).replace(OLD_MFTB, NEW_MFTB)
    for insn, macro in FENCES.items():
        s = s.replace(OLD_FENCE.format(insn), NEW_FENCE.format(insn, macro))
    return patch_single_arithmetic(patch_rlwinm(patch_fused(patch_double_modeless(patch_single_conversions(patch_context_functions(s.replace(ANCHOR, NEW_CASES + ANCHOR)))))))


def patch(path):
    """Patches recompiler.cpp at path (and XenonUtils/ppc_context.h next to it)."""
    patch_file(path, patch_recompiler_text, 'DAO additions')
    patch_file(os.path.join(os.path.dirname(path), '..', 'XenonUtils', 'ppc_context.h'), patch_context_text,
               'PPCQueryTimebase')
    here = os.path.dirname(path)
    patch_file(os.path.join(here, 'recompiler_config.h'), patch_config_h_text, 'contextFunctions')
    patch_file(os.path.join(here, 'recompiler_config.cpp'), patch_config_cpp_text, 'context_functions')


def main():
    patch(sys.argv[1])


if __name__ == '__main__':
    main()
