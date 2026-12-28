// Hand-written versions of hot game functions (Switch profile, update thread): NEON or plain C++.
// Float results: each fmuls/fmadds/fadds is one float operation with one rounding, as on the console
// (the generated code rounds fmadds twice, through double). Denormals follow the host's flush mode.
#if !DAO_TU6_ONLY
#include "stdafx.h"
#include "kernel/function.h"
#include "kernel/memory.h"

#if defined(__aarch64__) || defined(DAO_NEON_TEST)
#ifdef DAO_NEON_TEST
#define SIMDE_ENABLE_NATIVE_ALIASES
#include <simde/arm/neon.h>
#else
#include <arm_neon.h>
#endif

namespace
{
    // Four big-endian guest floats.
    inline float32x4_t LoadBE(const uint8_t* p)
    {
        return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
    }

    inline void StoreBE(uint8_t* p, float32x4_t v)
    {
        vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
    }

    inline uint32_t LoadBE32(const uint8_t* p)
    {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return __builtin_bswap32(v);
    }

    inline void StoreBE32(uint8_t* p, uint32_t v)
    {
        v = __builtin_bswap32(v);
        std::memcpy(p, &v, 4);
    }

    inline float LoadF(const uint8_t* p)
    {
        const uint32_t v = LoadBE32(p);
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    inline void StoreF(uint8_t* p, float f)
    {
        uint32_t v;
        std::memcpy(&v, &f, 4);
        StoreBE32(p, v);
    }
}

// sub_82FDA900: A = A * B for 2x3 affine matrices (r3 = A, r4 = B, six floats each, row by row):
// A'[row] = A[row][0] * B.row0 + A[row][1] * B.row1, plus A[row][2] in the third column.
static void AffineMultiplyHook(PPCContext& ctx, uint8_t* base, PPCFunc* original)
{
    const uint32_t a = ctx.r3.u32, b = ctx.r4.u32;
    if (a < b + 24 && b < a + 24)
        return original(ctx, base);  // overlapping: the original re-reads B after its first store
    uint8_t* pa = base + a;
    const uint8_t* pb = base + b;
    const float32x4_t b0123 = LoadBE(pb), b2345 = LoadBE(pb + 8);
    const float32x4_t a0123 = LoadBE(pa), a2345 = LoadBE(pa + 8);
    const float32x4_t row1 = vextq_f32(b2345, b2345, 1);  // B3 B4 B5 B2
    const float32x4_t minusZero = vdupq_n_f32(-0.0f);     // x + -0 == x, signed zeros included
    float32x4_t out0 = vfmaq_f32(vmulq_laneq_f32(b0123, a0123, 0), row1, vdupq_laneq_f32(a0123, 1));
    out0 = vaddq_f32(out0, vcopyq_laneq_f32(minusZero, 2, a0123, 2));
    float32x4_t out1 = vfmaq_f32(vmulq_laneq_f32(b0123, a2345, 1), row1, vdupq_laneq_f32(a2345, 2));
    out1 = vaddq_f32(out1, vcopyq_laneq_f32(minusZero, 2, a2345, 3));
    // A'0..A'2 (and a scratch lane), then A'2..A'5 over the scratch: 24 bytes written in all.
    StoreBE(pa, out0);
    StoreBE(pa + 8, vcopyq_laneq_f32(vextq_f32(out1, out1, 3), 0, out0, 2));
}
GAME_HOOK_ONE(sub_82FDA900, AffineMultiplyHook)

// sub_82FDAD60: the rect r5 (x0 y0 x1 y1) through the affine matrix r3, bounds of its corners to r4.
// Scalar float: eight values, and the original's operand order differs per corner.
static void AffineRectBoundsHook(PPCContext& ctx, uint8_t* base, PPCFunc*)
{
    float m[6], r[4];
    for (int i = 0; i < 6; i++)
    {
        const uint32_t v = LoadBE32(base + ctx.r3.u32 + 4 * i);
        std::memcpy(&m[i], &v, 4);
    }
    for (int i = 0; i < 4; i++)
    {
        const uint32_t v = LoadBE32(base + ctx.r5.u32 + 4 * i);
        std::memcpy(&r[i], &v, 4);
    }
    const float x0 = r[0], y0 = r[1], x1 = r[2], y1 = r[3];
    const float m1y0 = m[1] * y0, m4y0 = m[4] * y0, m0x0 = m[0] * x0, m0x1 = m[0] * x1;
    const float m3x0 = m[3] * x0, m3x1 = m[3] * x1;
    const float X00 = std::fma(m[0], x0, m1y0) + m[2], Y00 = std::fma(m[3], x0, m4y0) + m[5];
    const float X10 = std::fma(m[0], x1, m1y0) + m[2], Y10 = std::fma(m[3], x1, m4y0) + m[5];
    const float X11 = std::fma(m[1], y1, m0x1) + m[2], Y11 = std::fma(m[4], y1, m3x1) + m[5];
    const float X01 = std::fma(m[1], y1, m0x0) + m[2], Y01 = std::fma(m[4], y1, m3x0) + m[5];
    // The original's compare chain; its bge is "not less", so NaN takes that side.
    float minX = X00 < X10 ? X00 : X10, minY = Y00 < Y10 ? Y00 : Y10;
    float maxX = X10 < X00 ? X00 : X10, maxY = Y10 < Y00 ? Y00 : Y10;
    minX = minX < X11 ? minX : X11, minY = minY < Y11 ? minY : Y11;
    maxX = X11 < maxX ? maxX : X11, maxY = Y11 < maxY ? maxY : Y11;
    minX = minX < X01 ? minX : X01, minY = minY < Y01 ? minY : Y01;
    maxX = X01 < maxX ? maxX : X01, maxY = Y01 < maxY ? maxY : Y01;
    const float out[4] = {minX, minY, maxX, maxY};
    for (int i = 0; i < 4; i++)
    {
        uint32_t v;
        std::memcpy(&v, &out[i], 4);
        StoreBE32(base + ctx.r4.u32 + 4 * i, v);
    }
}
GAME_HOOK_ONE(sub_82FDAD60, AffineRectBoundsHook)

// sub_8310E7E8: a box (r3: min xyz, max xyz) against the planes r4 (nx ny nz d each) selected by the bits
// of r6. Returns 0 at the first plane the box is fully behind; otherwise 1, with *r5 the planes it crosses.
static void BoxPlanesHook(PPCContext& ctx, uint8_t* base, PPCFunc*)
{
    const uint8_t* box = base + ctx.r3.u32;
    uint32_t planes = ctx.r4.u32;
    uint8_t* maskOut = base + ctx.r5.u32;
    const uint32_t selected = ctx.r6.u32;
    float half, zero;
    {
        const uint32_t h = LoadBE32(base + 0x82006520), z = LoadBE32(base + 0x82000E88);
        std::memcpy(&half, &h, 4);
        std::memcpy(&zero, &z, 4);
    }
    const float32x4_t lo = LoadBE(box), hi = LoadBE(box + 8);  // x0 y0 z0 x1 / z0 x1 y1 z1
    const float x0 = vgetq_lane_f32(lo, 0), y0 = vgetq_lane_f32(lo, 1), z0 = vgetq_lane_f32(lo, 2);
    const float x1 = vgetq_lane_f32(hi, 1), y1 = vgetq_lane_f32(hi, 2), z1 = vgetq_lane_f32(hi, 3);
    const float cx = (x0 + x1) * half, cy = (y1 + y0) * half, cz = (z1 + z0) * half;
    const float ex = x1 - cx, ey = y1 - cy, ez = z1 - cz;
    uint32_t mask = 0;
    StoreBE32(maskOut, 0);
    uint32_t bit = 1;
    while (bit <= selected && bit != 0)
    {
        // Four planes at a time, the lanes in the original's order; never past the last selected plane.
        const uint32_t left = 32 - __builtin_clz(selected) - __builtin_ctz(bit);
        float32x4_t q[4];
        for (uint32_t i = 0; i < 4; i++)
            q[i] = i < left ? LoadBE(base + planes + 16 * i) : vdupq_n_f32(0.0f);
        float32x4x4_t p;
        {
            const float32x4x2_t t01 = vtrnq_f32(q[0], q[1]), t23 = vtrnq_f32(q[2], q[3]);
            p.val[0] = vcombine_f32(vget_low_f32(t01.val[0]), vget_low_f32(t23.val[0]));
            p.val[1] = vcombine_f32(vget_low_f32(t01.val[1]), vget_low_f32(t23.val[1]));
            p.val[2] = vcombine_f32(vget_high_f32(t01.val[0]), vget_high_f32(t23.val[0]));
            p.val[3] = vcombine_f32(vget_high_f32(t01.val[1]), vget_high_f32(t23.val[1]));
        }
        const float32x4_t nx = p.val[0], ny = p.val[1], nz = p.val[2], d = p.val[3];
        const float32x4_t center = vaddq_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(ny, cy), nx, cx), nz, cz), d);
        const float32x4_t radius =
            vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(vabsq_f32(ny), ey), vabsq_f32(nx), ex), vabsq_f32(nz), ez);
        float far[4], near[4];
        vst1q_f32(far, vaddq_f32(center, radius));
        vst1q_f32(near, vsubq_f32(center, radius));
        for (int lane = 0; lane < 4 && bit <= selected && bit != 0; lane++, bit <<= 1, planes += 16)
        {
            if (!(bit & selected))
                continue;
            if (far[lane] < zero)
            {
                ctx.r3.u64 = 0;
                return;
            }
            if (near[lane] < zero)
            {
                mask |= bit;
                StoreBE32(maskOut, mask);
            }
        }
    }
    ctx.r3.u64 = 1;
}
GAME_HOOK_ONE(sub_8310E7E8, BoxPlanesHook)

PPC_FUNC(sub_82FDA900);
PPC_FUNC(sub_82FDAD60);
PPC_FUNC(sub_8308F418);

// sub_8305F5F8: a UI node's bounds to r3 (x0 y0 x1 y1): each child's (virtual +40, given the parent
// matrix r5 times the child's at +72) and the node's own (+436, through r5), merged. Same guest frame.
static void NodeBoundsHook(PPCContext& ctx, uint8_t* base, PPCFunc*)
{
    const uint32_t out = ctx.r3.u32, node = ctx.r4.u32, parent = ctx.r5.u32;
    const uint32_t frame = ctx.r1.u32 - 224;
    PPC_STORE_U32(frame, ctx.r1.u32);
    ctx.r1.u32 = frame;
    const uint32_t rect = frame + 80, own = frame + 96, ret = frame + 112, matrix = frame + 128;
    const float zero = LoadF(base + 0x82000E88);
    for (int i = 0; i < 4; i++)
    {
        StoreF(base + out + 4 * i, zero);
        StoreF(base + rect + 4 * i, zero);
    }
    // An empty (or NaN) bounds takes the new rect whole; otherwise the original's compares, NaN included.
    auto merge = [&](const float* r)
    {
        float o[4];
        for (int i = 0; i < 4; i++)
            o[i] = LoadF(base + out + 4 * i);
        if (!(o[0] < o[2]) || !(o[1] < o[3]))
            std::memcpy(o, r, sizeof(o));
        else
        {
            o[0] = o[0] > r[0] ? r[0] : o[0];
            o[1] = o[1] > r[1] ? r[1] : o[1];
            o[2] = o[2] > r[2] ? o[2] : r[2];
            o[3] = o[3] > r[3] ? o[3] : r[3];
        }
        for (int i = 0; i < 4; i++)
            StoreF(base + out + 4 * i, o[i]);
    };
    const uint32_t count = PPC_LOAD_U32(node + 176);
    for (uint32_t i = 0; i < count; i++)
    {
        const uint32_t child = PPC_LOAD_U32(PPC_LOAD_U32(node + 172) + 4 * i);
        if (!child)
            continue;
        std::memcpy(base + matrix, base + parent, 24);
        ctx.r3.u64 = matrix;
        ctx.r4.u64 = child + 72;
        sub_82FDA900(ctx, base);
        ctx.r3.u64 = ret;
        ctx.r4.u64 = child;
        ctx.r5.u64 = matrix;
        ctx.lr = 0x8305F6BC;
        dao::kernel::g_memory.FindFunction(PPC_LOAD_U32(PPC_LOAD_U32(child) + 40))(ctx, base);
        float r[4];
        for (int k = 0; k < 4; k++)
        {
            r[k] = LoadF(base + ctx.r3.u32 + 4 * k);
            StoreF(base + rect + 4 * k, r[k]);
        }
        if (r[0] < r[2] && r[1] < r[3])
            merge(r);
    }
    if (const uint32_t self = PPC_LOAD_U32(node + 436))
    {
        ctx.r3.u64 = self;
        ctx.r4.u64 = rect;
        ctx.lr = 0x8305F79C;
        sub_8308F418(ctx, base);
        if (LoadF(base + rect) < LoadF(base + rect + 8) && LoadF(base + rect + 4) < LoadF(base + rect + 12))
        {
            for (int k = 0; k < 4; k++)
                StoreF(base + own + 4 * k, zero);
            ctx.r3.u64 = parent;
            ctx.r4.u64 = own;
            ctx.r5.u64 = rect;
            sub_82FDAD60(ctx, base);
            float b[4];
            for (int k = 0; k < 4; k++)
                b[k] = LoadF(base + own + 4 * k);
            merge(b);
        }
    }
    ctx.r3.u64 = out;
    ctx.r1.u32 = frame + 224;
}
GAME_HOOK_ONE(sub_8305F5F8, NodeBoundsHook)
#endif
#endif
