#pragma once
// Force-included (with DAORecompLib/mmio_hook.h) into the generated guest code when it is
// built with GCC (devkitA64). XenonRecomp emits a few clang-only builtins, and our Switch
// post-codegen passes (switch/post_codegen.py) expand through the helpers below.
#ifndef __clang__
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__cplusplus)
#include <arm_neon.h>
#endif

// __builtin_assume(cond): GCC has no such builtin; tell it the condition holds instead.
#define __builtin_assume(cond) do { if (!(cond)) __builtin_unreachable(); } while (0)

static inline uint32_t dao_rotl32(uint32_t v, uint32_t n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
static inline uint64_t dao_rotl64(uint64_t v, uint32_t n) { n &= 63; return n ? (v << n) | (v >> (64 - n)) : v; }
#define __builtin_rotateleft32(v, n) dao_rotl32((v), (n))
#define __builtin_rotateleft64(v, n) dao_rotl64((v), (n))

#define __builtin_debugtrap() __builtin_trap()

// Guest loads as volatile asm (each still happens, in order, never hoisted): GCC treats a volatile load as clobbering ctx.
#if defined(__cplusplus) && defined(__aarch64__) && defined(DAO_GUEST_ASM_LOADS)
static inline uint8_t DaoGuestLoad8(const uint8_t* p) { uint32_t v; __asm__ volatile("ldrb %w0, %1" : "=r"(v) : "m"(*p)); return uint8_t(v); }
static inline uint16_t DaoGuestLoad16(const uint8_t* p) { uint32_t v; __asm__ volatile("ldrh %w0, %1" : "=r"(v) : "m"(*reinterpret_cast<const uint16_t*>(p))); return uint16_t(v); }
static inline uint32_t DaoGuestLoad32(const uint8_t* p) { uint32_t v; __asm__ volatile("ldr %w0, %1" : "=r"(v) : "m"(*reinterpret_cast<const uint32_t*>(p))); return v; }
static inline uint64_t DaoGuestLoad64(const uint8_t* p) { uint64_t v; __asm__ volatile("ldr %x0, %1" : "=r"(v) : "m"(*reinterpret_cast<const uint64_t*>(p))); return v; }
#define PPC_LOAD_U8(x) DaoGuestLoad8(base + (x))
#define PPC_LOAD_U16(x) __builtin_bswap16(DaoGuestLoad16(base + (x)))
#define PPC_LOAD_U32(x) __builtin_bswap32(DaoGuestLoad32(base + (x)))
#define PPC_LOAD_U64(x) __builtin_bswap64(DaoGuestLoad64(base + (x)))
#endif

// Plain guest loads (GCC may combine and keep them); loop heads reread through PPC_LOOP_BARRIER (switch/loop_barriers.py).
#if defined(__cplusplus) && defined(__aarch64__) && defined(DAO_GUEST_PLAIN_LOADS) && !defined(DAO_GUEST_ASM_LOADS)
typedef uint16_t __attribute__((aligned(1), may_alias)) DaoGuestU16;
typedef uint32_t __attribute__((aligned(1), may_alias)) DaoGuestU32;
typedef uint64_t __attribute__((aligned(1), may_alias)) DaoGuestU64;
struct DaoGuestWindow { uint8_t bytes[0x100000000ull]; };
#define PPC_LOAD_U8(x) (*(const uint8_t*)(base + (x)))
#define PPC_LOAD_U16(x) __builtin_bswap16(*(const DaoGuestU16*)(base + (x)))
#define PPC_LOAD_U32(x) __builtin_bswap32(*(const DaoGuestU32*)(base + (x)))
#define PPC_LOAD_U64(x) __builtin_bswap64(*(const DaoGuestU64*)(base + (x)))
// Clobbers the 4 GB guest window only, so ctx and host locals stay in registers.
#define PPC_LOOP_BARRIER() __asm__ volatile("" : "+m"(*reinterpret_cast<DaoGuestWindow*>(base)))
#endif
#ifndef PPC_LOOP_BARRIER
#define PPC_LOOP_BARRIER() ((void)0)
#endif

// Guest stores as volatile asm too: a volatile store also made GCC spill and reload ctx around it.
#if defined(__cplusplus) && defined(__aarch64__) && defined(DAO_GUEST_ASM_STORES)
static inline void DaoGuestStore8(uint8_t* p, uint8_t v) { __asm__ volatile("strb %w1, %0" : "=m"(*p) : "r"(uint32_t(v))); }
static inline void DaoGuestStore16(uint8_t* p, uint16_t v) { __asm__ volatile("strh %w1, %0" : "=m"(*reinterpret_cast<uint16_t*>(p)) : "r"(uint32_t(v))); }
static inline void DaoGuestStore32(uint8_t* p, uint32_t v) { __asm__ volatile("str %w1, %0" : "=m"(*reinterpret_cast<uint32_t*>(p)) : "r"(v)); }
static inline void DaoGuestStore64(uint8_t* p, uint64_t v) { __asm__ volatile("str %x1, %0" : "=m"(*reinterpret_cast<uint64_t*>(p)) : "r"(v)); }
#define PPC_STORE_U8(x, y) DaoGuestStore8(base + (x), uint8_t(y))
#define PPC_STORE_U16(x, y) DaoGuestStore16(base + (x), __builtin_bswap16(uint16_t(y)))
#define PPC_STORE_U32(x, y) DaoGuestStore32(base + (x), __builtin_bswap32(uint32_t(y)))
#define PPC_STORE_U64(x, y) DaoGuestStore64(base + (x), __builtin_bswap64(uint64_t(y)))
#endif

// ---- Post-codegen pass helpers (switch/post_codegen.py) ----
#ifdef __cplusplus

// 1. Vector 16-byte reverse (VectorMaskL) and NEON bit-select (vsel).
#if defined(__aarch64__) && !defined(DAO_VEC_NEON_OFF)
#define DAO_VEC_BYTESWAP(v)                                                   \
    ([](auto dao_v_) noexcept {                                               \
        uint8x16_t dao_b_ = vreinterpretq_u8_s64(dao_v_);                     \
        uint8x16_t dao_r_ = vrev64q_u8(dao_b_);                               \
        return vreinterpretq_s64_u8(vextq_u8(dao_r_, dao_r_, 8));             \
    }(v))
#define DAO_VSEL(c, a, b)                                                     \
    vreinterpretq_s64_u8(vbslq_u8(vreinterpretq_u8_s64(c),                    \
                                  vreinterpretq_u8_s64(b),                    \
                                  vreinterpretq_u8_s64(a)))
#else
#define DAO_VEC_BYTESWAP(v) simde_mm_shuffle_epi8((v), simde_mm_load_si128((simde__m128i*)VectorMaskL))
#define DAO_VSEL(c, a, b) simde_mm_or_si128(simde_mm_andnot_si128((c), (a)), simde_mm_and_si128((c), (b)))
#endif

// 2. Native IEEE FP sign operations (fneg / fabs / fnabs without FP<->INT domain crossing) and inline fctiwz.
static inline __attribute__((always_inline)) double DAO_FNEG(double x) noexcept { return -x; }
static inline __attribute__((always_inline)) float  DAO_FNEG(float x) noexcept  { return -x; }
static inline __attribute__((always_inline)) double DAO_FABS(double x) noexcept { return __builtin_fabs(x); }
static inline __attribute__((always_inline)) float  DAO_FABS(float x) noexcept  { return __builtin_fabsf(x); }
static inline __attribute__((always_inline)) double DAO_FNABS(double x) noexcept { return -__builtin_fabs(x); }
static inline __attribute__((always_inline)) float  DAO_FNABS(float x) noexcept  { return -__builtin_fabsf(x); }

// fctiwz: truncate double to signed 32-bit int with saturation (NaN -> INT_MIN = 0x80000000, matching PPC).
// On AArch64 fcvtzs already saturates >= INT_MAX to INT_MAX and <= INT_MIN to INT_MIN, with zero stack spill.
static inline __attribute__((always_inline)) int32_t DAO_FCTIWZ(double x) noexcept {
#if defined(__aarch64__)
    int32_t r;
    __asm__("fcvtzs %w0, %d1" : "=r"(r) : "w"(x));
    return __builtin_isnan(x) ? INT32_MIN : r;
#else
    if (__builtin_isnan(x) || x <= double(INT32_MIN)) return INT32_MIN;
    if (x >= double(INT32_MAX)) return INT32_MAX;
    return int32_t(x);
#endif
}

// fctidz: truncate double to signed 64-bit int with saturation (NaN -> INT64_MIN, matching PPC).
static inline __attribute__((always_inline)) int64_t DAO_FCTIDZ(double x) noexcept {
#if defined(__aarch64__)
    int64_t r;
    __asm__("fcvtzs %x0, %d1" : "=r"(r) : "w"(x));
    return __builtin_isnan(x) ? INT64_MIN : r;
#else
    if (__builtin_isnan(x) || x <= -9223372036854775808.0) return INT64_MIN;
    if (x >= 9223372036854775808.0) return INT64_MAX;
    return int64_t(x);
#endif
}

// fctid: round double according to current FPCR rounding mode to signed 64-bit int (NaN -> INT64_MIN).
static inline __attribute__((always_inline)) int64_t DAO_FCTID(double x) noexcept {
#if defined(__aarch64__)
    double rounded;
    int64_t r;
    __asm__("frinti %d0, %d2\n\tfcvtzs %x1, %d0" : "=&w"(rounded), "=r"(r) : "w"(x));
    return __builtin_isnan(x) ? INT64_MIN : r;
#else
    return DAO_FCTIDZ(std::nearbyint(x));
#endif
}

// 3. Read-only .rdata constant folding (toggleable with -DDAO_RO_CONSTANTS_OFF).
#ifdef DAO_RO_CONSTANTS_OFF
#define DAO_RO_LFS(addr, freg, lit, fallback) do fallback while (0)
#define DAO_RO_U8(addr, val, orig)  (orig)
#define DAO_RO_U16(addr, val, orig) (orig)
#define DAO_RO_U32(addr, val, orig) (orig)
#define DAO_RO_U64(addr, val, orig) (orig)
#else
#define DAO_RO_LFS(addr, freg, lit, fallback) do { (freg).f64 = (lit); } while (0)
#define DAO_RO_U8(addr, val, orig)  ((uint8_t)(val))
#define DAO_RO_U16(addr, val, orig) ((uint16_t)(val))
#define DAO_RO_U32(addr, val, orig) ((uint32_t)(val))
#define DAO_RO_U64(addr, val, orig) ((uint64_t)(val))
#endif

// 4. Non-argument volatile register localization (r0, r11, r12, f0).
#ifdef DAO_NONARG_LOCALS_OFF
#define DAO_NONARG_LOCAL(local, reg) auto& local = ctx.reg
#define DAO_NONARG_SYNC_OUT(reg, local) ((void)0)
#define DAO_NONARG_SYNC_IN(local, reg)  ((void)0)
#elif defined(DAO_NONARG_LOCALS_POISON)
#define DAO_NONARG_LOCAL(local, reg) PPCRegister local; local.u64 = 0xDEADBEEFDEADBEEFull
#define DAO_NONARG_SYNC_OUT(reg, local) do { ctx.reg = (local); } while (0)
#define DAO_NONARG_SYNC_IN(local, reg)  do { (local) = ctx.reg; } while (0)
#else
#define DAO_NONARG_LOCAL(local, reg) PPCRegister local{}
#define DAO_NONARG_SYNC_OUT(reg, local) do { ctx.reg = (local); } while (0)
#define DAO_NONARG_SYNC_IN(local, reg)  do { (local) = ctx.reg; } while (0)
#endif

// 5. Leaf function register localization (r3-r10, f1-f13, v0-v13, v32-v63).
#ifdef DAO_LEAF_LOCALS_OFF
#define DAO_LEAF_LOCAL_REG_INIT(local, reg) auto& local = ctx.reg
#define DAO_LEAF_LOCAL_REG_ZERO(local, reg) auto& local = ctx.reg
#define DAO_LEAF_LOCAL_VEC_INIT(local, reg) auto& local = ctx.reg
#define DAO_LEAF_LOCAL_VEC_ZERO(local, reg) auto& local = ctx.reg
#define DAO_LEAF_WB(reg, local) ((void)0)
#else
#define DAO_LEAF_LOCAL_REG_INIT(local, reg) PPCRegister local = ctx.reg
#define DAO_LEAF_LOCAL_REG_ZERO(local, reg) PPCRegister local{}
#define DAO_LEAF_LOCAL_VEC_INIT(local, reg) PPCVRegister local = ctx.reg
#define DAO_LEAF_LOCAL_VEC_ZERO(local, reg) PPCVRegister local{}
#define DAO_LEAF_WB(reg, local) do { ctx.reg = (local); } while (0)
#endif

// 6. Proven single-precision float arithmetic & pure-single local float registers.
struct DaoSingleReg { float f64; };

static inline __attribute__((always_inline)) float DaoBitsToFloat(uint32_t bits) noexcept {
    float v;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}
static inline __attribute__((always_inline)) uint32_t DaoFloatToBits(float v) noexcept {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

#ifdef DAO_SINGLE_FLOATS_OFF
#define DAO_SINGLE_LOCAL(name) PPCRegister name{}
#define DAO_SF_FROM_U32(bits) PPCSingleToDouble(bits)
#define DAO_SF_TO_U32(val)    PPCDoubleToSingle(val)
#define DAO_SF_ADD(a, b)      PPCRoundSingle(double(a) + double(b))
#define DAO_SF_SUB(a, b)      PPCRoundSingle(double(a) - double(b))
#define DAO_SF_MUL(a, b)      PPCRoundSingle(double(a) * double(b))
#define DAO_SF_DIV(a, b)      PPCRoundSingle(double(a) / double(b))
#define DAO_SF_FMADD(a, b, c)  PPCRoundSingle(PPC_FMA(double(a), double(b), double(c)))
#define DAO_SF_FMSUB(a, b, c)  PPCRoundSingle(PPC_FMA(double(a), double(b), -double(c)))
#define DAO_SF_FNMADD(a, b, c) PPCRoundSingle(-PPC_FMA(double(a), double(b), double(c)))
#define DAO_SF_FNMSUB(a, b, c) PPCRoundSingle(-PPC_FMA(double(a), double(b), -double(c)))
#define DAO_SF_SQRT(a)        PPCRoundSingle(sqrt(double(a)))
#define DAO_SF_FRES(a)        PPCRoundSingle(1.0 / double(a))
#else
#define DAO_SINGLE_LOCAL(name) DaoSingleReg name{}
#define DAO_SF_FROM_U32(bits) DaoBitsToFloat(bits)
#define DAO_SF_TO_U32(val)    DaoFloatToBits(float(val))
#define DAO_SF_ADD(a, b)      (float(a) + float(b))
#define DAO_SF_SUB(a, b)      (float(a) - float(b))
#define DAO_SF_MUL(a, b)      (float(a) * float(b))
#define DAO_SF_DIV(a, b)      (float(a) / float(b))
#define DAO_SF_FMADD(a, b, c)  __builtin_fmaf(float(a), float(b), float(c))
#define DAO_SF_FMSUB(a, b, c)  __builtin_fmaf(float(a), float(b), -float(c))
#define DAO_SF_FNMADD(a, b, c) (-__builtin_fmaf(float(a), float(b), float(c)))
#define DAO_SF_FNMSUB(a, b, c) (-__builtin_fmaf(float(a), float(b), -float(c)))
#define DAO_SF_SQRT(a)        __builtin_sqrtf(float(a))
#define DAO_SF_FRES(a)        (1.0f / float(a))
#endif

// 7. Dead context-register write elimination & dead ctx.lr stores.
#ifdef DAO_DEAD_DEFS_OFF
#define DAO_DEAD_DEF(reg, stmt) do { stmt } while (0)
#define DAO_DEAD_LR(stmt)       do { stmt } while (0)
#elif defined(DAO_DEAD_DEFS_POISON)
#define DAO_DEAD_DEF(reg, stmt) do { (reg).u64 = 0xDEADBEEFDEADBEEFull; } while (0)
#define DAO_DEAD_LR(stmt)       do { ctx.lr = 0xDEADBEEFu; } while (0)
#else
#define DAO_DEAD_DEF(reg, stmt) ((void)0)
#define DAO_DEAD_LR(stmt)       ((void)0)
#endif

// 8. Inline constant-size small memcpy/memset.
#ifdef DAO_INLINE_MEMCALLS_OFF
#define DAO_INLINE_MEMCPY(n) sub_829CA7F0(ctx, base)
#define DAO_INLINE_MEMSET(n) sub_829CA750(ctx, base)
#else
#define DAO_INLINE_MEMCPY(n) do { std::memmove(base + ctx.r3.u32, base + ctx.r4.u32, (n)); } while (0)
#define DAO_INLINE_MEMSET(n) do { std::memset(base + ctx.r3.u32, int(ctx.r4.u8), (n)); } while (0)
#endif

#endif // __cplusplus
#endif // !__clang__
