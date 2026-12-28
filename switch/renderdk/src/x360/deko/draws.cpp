// nfsmw - deko3d renderer: each draw of the ring. See nfsmw_dk_render.h.
//
// The decisions are the Vulkan backend's (nfsmw_native_draws.cpp, Draw), ported as they are and in the same
// order: what can be skipped, the depth bias, the indices and the vertex ranges, the textures of each sampler, the
// constants, the framing and the specialization bits. The recording is deko3d's own: no pipeline is looked up or
// created. The shaders are bound when they change, each block of state (rasterizer, blending, color mask, depth and
// stencil, vertex input, viewport, scissor) is emitted only when it differs from what this command list last got,
// textures are bound as handles, and the three constant blocks are uniform buffers in the upload ring.
//
// Shaders: one DKSH per (library shader, specialization value masked to the bits it reads, and for a vertex shader
// the interpolators its pixel shader reads), from the DKSH cache (rex/ui/deko3d/cache_dksh.h). A vertex shader variant
// that is not there yet draws with the one that keeps every interpolator, while the exact one compiles on the
// worker; anything else missing is compiled on the spot and added to the cache, which is saved on the SD card.

#include <rex/cvar.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>

#include <xxhash.h>

#include <algorithm>
#include <cstdlib>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <span>

#include <rex/ui/deko3d/compiler.h>
#include <rex/ui/deko3d/glsl.h>
#include <rex/x360/deko/render.h>
#include <rex/x360/shader_entry.h>
#include <rex/x360/xenos.h>
// The glow's bright pass variants (nfsmw_glow_sky), made from the game's shader by tools/switch/dk_glow.py
// and not distributed. Without them the setting keeps the game's shader, as in the Vulkan build.

// The same settings as the Vulkan build's (nfsmw_native_draws.cpp): names, types and defaults.
REXCVAR_DEFINE_BOOL(nfsmw_native_inv_size_tex, true, "NFSMW",
                    "Native renderer (18/09, build 164): the shaders take 1/texture size from the "
                    "constants instead of asking the texture for it on every offset sample")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(nfsmw_native_pcf_cheap, true, "NFSMW",
                    "Native renderer (20/09): a single shadow map sample instead of the 3x3 pattern at half "
                    "texel")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_native_shadows_bias_pending, 20, "NFSMW",
                     "Native renderer (25/09, build 181): slope-scaled depth bias in the shadow "
                     "map, in tenths (20 = 2.0). Removes the acne. Changes live")
    .range(0, 200);
REXCVAR_DEFINE_INT32(nfsmw_native_shadows_bias_constant, 0, "NFSMW",
                     "Native renderer (25/09, build 181): constant depth bias in the shadow "
                     "map, in thousands of 24-bit units (1 = 1000). 0 = no constant. Changes live")
    .range(0, 1000);
REXCVAR_DEFINE_INT32(nfsmw_dk_shadows_bias_pitch, 1600, "NFSMW",
                     "Minimum width of a depth-only target to give it the shadow bias above when the "
                     "game sets none (1600 = the NFS map; Dead Space 2 uses 960)")
    .range(64, 8192);
REXCVAR_DEFINE_BOOL(nfsmw_native_skip_invisible, true, "NFSMW",
                    "Native renderer (20/09): skip the draws that can't change a single pixel (a blend that "
                    "copies the target, or an alpha test with the NEVER function)");
REXCVAR_DEFINE_BOOL(nfsmw_native_without_blur, true, "NFSMW",
                    "Remove the radial blur from the final composite. It is 7 of the 12 samples of the "
                    "only full-screen quad of the postprocess (1.5-2.0 ms real). It loses "
                    "the edge smearing when accelerating and with NOS: the image is sharper");
REXCVAR_DEFINE_INT32(nfsmw_dk_send_partial, 0, "NFSMW",
                     "deko3d: every N draws, what the frame has recorded is sent to the GPU (Core::SendPartial), so "
                     "that the GPU draws while the CPU keeps recording. 0 = one submit per frame (avoids mid-scene "
                     "render target rebinds/ZCULL flushes when frames_in_flight >= 1)")
    .range(0, 100000);
REXCVAR_DEFINE_BOOL(nfsmw_native_z_early, true, "NFSMW",
                    "Native renderer (20/09): in the draws that test depth but do NOT "
                    "write it (smoke, particles, glass, decals), declare EarlyFragmentTests in the "
                    "pixel shader so the GPU tests depth BEFORE shading instead of after");
REXCVAR_DEFINE_BOOL(nfsmw_native_sky_deferred, true, "NFSMW",
                    "Native renderer (22/09): defer the sky draw until after the opaque draws "
                    "of the same pass, instead of drawing it first on an empty Z-buffer. It is a single "
                    "opaque draw that tests depth and doesn't write it, so the image is identical");
REXCVAR_DEFINE_BOOL(nfsmw_dk_constants_per_differences, true, "NFSMW",
                    "deko3d: shader constants are sent as differences (only the registers that changed, "
                    "inside the command list) instead of copying the whole block on every draw. false = copy")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(nfsmw_native_without_ps_without_color, true, "NFSMW",
                    "Native renderer (17/09, build 157): in draws that write no color, no fragment "
                    "stage if the pixel shader can't discard pixels");
// Defined in nfsmw_dk_targets.cpp (the game hooks read them too).
REXCVAR_DECLARE(bool, nfsmw_shadows_without_vegetation);
REXCVAR_DECLARE(bool, nfsmw_dk_profile_barrier);
REXCVAR_DECLARE(bool, nfsmw_dk_profile_variants);
REXCVAR_DECLARE(bool, nfsmw_native_ps_only_alpha);
// deko3d only.
REXCVAR_DEFINE_BOOL(nfsmw_dk_compile_in_background, true, "NFSMW",
                    "deko3d: the exact variant of a vertex shader that isn't in the cache is compiled in the "
                    "background; meanwhile, the one that keeps all interpolators draws. false = compiled on the spot")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::x360 {
namespace {

namespace gr = rex::graphics;
namespace xenos = rex::graphics::xenos;

constexpr uint32_t kSpecInvSizeTex = uint32_t(1) << 9;
constexpr uint32_t kSpecPcfCheap = uint32_t(1) << 15;
constexpr uint32_t kSpecFunctionAlphaOffset = 16;
// SPEC_CONSTANT_WITHOUT_BLUR (shader_common.h): the final composite without its radial blur.
constexpr uint32_t kSpecWithoutBlur = uint32_t(1) << 19;
// The containers the Vulkan backend singles out by fingerprint: the race's final composite (p_000139) and the
// glow's bright pass (p_000094).
// D3D's vertex shader for clears by draw (D3dClearAlias).
constexpr uint64_t kD3dClearVs = 0x7DBBAE712AC60F46ull;
constexpr uint64_t kHashComposition = 0x19C0C358044A29BFull;
constexpr uint64_t kHashBrightPass = 0xE849A9F6D3323B87ull;
// Pixel shader variants (Shader's variant_ps, in the DKSH cache key): the GLSL with
// layout(early_fragment_tests) (the Vulkan path's kSpecZEarly, which patches the SPIR-V), and the bright pass
// replaced by its natural or soft variant.
// nfsmw_native_sky_deferred: the sky's pixel shader (the only one whose constant table names CloudIntensity and
// SkyAlphaTag), the dome's index count (160 triangles) and the frames the guard watches.
constexpr uint64_t kHashSky = 0x28AA3CDAC6C19705ull;
constexpr uint32_t kIndicesDomeSky = 480;
constexpr uint64_t kSkyFramesTest = 90;
// SPEC_CONSTANT_SHADOW_MIN (shader_common.h): tfetch2DShadowMin takes the minimum with its pair (binding 16 + R).
constexpr uint32_t kSpecShadowMin = uint32_t(1) << 23;
constexpr uint32_t kSideShadowsDraws = 1600;  // a depth-only target this wide is the shadow map
constexpr uint16_t kSwizzlePairShadow = 0;    // kSwizzleRRRR (nfsmw_dk_textures.cpp): depth in every channel
constexpr uint32_t kVariantZEarly = 1;
constexpr uint32_t kVariantGlowNatural = 2;
constexpr uint32_t kVariantGlowSoft = 4;
constexpr uint32_t kVariantWithoutOutput0 = 8;  // oC0 not written (its target is masked off)
constexpr uint32_t kWordInvSize = 90;
constexpr uint32_t kMaxVerticesPerDraw = uint32_t(1) << 20;
constexpr uint32_t kUboBytesVs = 256 * 16;
constexpr uint32_t kUboBytesPs = 256 * 16;  // all 256: D3D's own blit reads c255
constexpr uint32_t kUboBytesShared = 31 * 16;
constexpr uint32_t kAllOutputs = ~0u;

// The 16-byte registers of [from, until) (bytes) that differ from `shadow` are pushed into the block at `block` and
// copied to `shadow`; runs of changed registers go in one push. Returns the registers pushed.
uint32_t PushDifferences(DkCmdBuf cmd, DkGpuAddr block, uint32_t block_size, const uint32_t* current,
                            uint32_t* shadow, uint32_t from, uint32_t until, uint64_t& pushes) {
  auto equal = [&](uint32_t r) {
    uint64_t a[2], b[2];
    std::memcpy(a, current + r * 4, 16);
    std::memcpy(b, shadow + r * 4, 16);
    return a[0] == b[0] && a[1] == b[1];
  };
  uint32_t pushed = 0;
  const uint32_t end = until / 16;
  for (uint32_t r = from / 16; r < end;) {
#if defined(__aarch64__)
    // Four registers (64 bytes) at a time while they are all equal: most of the block does not change between draws.
    while (r + 4 <= end) {
      const uint8_t* a = reinterpret_cast<const uint8_t*>(current + r * 4);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(shadow + r * 4);
      const uint8x16_t d = vorrq_u8(vorrq_u8(veorq_u8(vld1q_u8(a), vld1q_u8(b)), veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16))),
                                    vorrq_u8(veorq_u8(vld1q_u8(a + 32), vld1q_u8(b + 32)), veorq_u8(vld1q_u8(a + 48), vld1q_u8(b + 48))));
      if (vmaxvq_u8(d) != 0) {
        break;
      }
      r += 4;
    }
    if (r >= end) {
      break;
    }
#endif
    if (equal(r)) {
      ++r;
      continue;
    }
    uint32_t f = r + 1;
    while (f < end && !equal(f)) {
      ++f;
    }
    const uint32_t bytes = (f - r) * 16;
    // DAO: in pieces of 256 bytes at most. Ryubing copies each inline constant buffer update into a small
    // cache and aborts on a larger one ("Destination is too short" in ConstantBufferUpdater.Update); the
    // console takes either.
    for (uint32_t offset = 0; offset < bytes; offset += 256) {
      dkCmdBufPushConstants(cmd, block, block_size, r * 16 + offset, std::min(bytes - offset, 256u),
                            current + r * 4 + offset / 4);
    }
    std::memcpy(shadow + r * 4, current + r * 4, bytes);
    pushed += f - r;
    ++pushes;
    r = f;
  }
  return pushed;
}

// The per-fetch cache's slot: a multiply-xor mix of the six words of a texture fetch constant (it was an XXH3 call per
// sampler per draw; the slot is checked against the whole words anyway).
inline uint64_t FetchKey(const uint32_t* f) {
  uint64_t a, b, c;
  std::memcpy(&a, f, 8);
  std::memcpy(&b, f + 2, 8);
  std::memcpy(&c, f + 4, 8);
  uint64_t h = (a ^ 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
  h = (h ^ (h >> 31) ^ b) * 0x94D049BB133111EBull;
  h = (h ^ (h >> 29) ^ c) * 0xBF58476D1CE4E5B9ull;
  return h ^ (h >> 32);
}

// g_InputRemap (DAO's shader_common.h): 16 codes at shared bytes 296-359, read in the library GLSL as
// floatBitsToUint(g_UboShared_1.v[N].c). Calls f(start, length, location) for each read.
template <typename F>
void ForEachRemapRead(std::string_view glsl, F&& f) {
  static constexpr std::string_view kRead = "floatBitsToUint(g_UboShared_1.v[";
  for (size_t at = glsl.find(kRead); at != std::string_view::npos; at = glsl.find(kRead, at + 1)) {
    size_t i = at + kRead.size();
    uint32_t n = 0;
    while (i < glsl.size() && glsl[i] >= '0' && glsl[i] <= '9') {
      n = n * 10 + uint32_t(glsl[i++] - '0');
    }
    if (i + 4 > glsl.size() || glsl[i] != ']' || glsl[i + 1] != '.' || glsl[i + 3] != ')') {
      continue;
    }
    const size_t c = std::string_view("xyzw").find(glsl[i + 2]);
    const uint32_t byte = n * 16 + uint32_t(c) * 4;
    if (c != std::string_view::npos && byte >= 296 && byte < 360) {
      f(at, i + 4 - at, (byte - 296) / 4);
    }
  }
}

// The remap locations a vertex shader reads, one bit each.
uint32_t RemapSlots(std::string_view glsl) {
  uint32_t slots = 0;
  ForEachRemapRead(glsl, [&](size_t, size_t, uint32_t location) { slots |= 1u << location; });
  return slots;
}

// The DKSH key of a vertex layout's codes at those locations; never 0 (0 reads them from the constants).
uint32_t RemapKey(const std::array<uint32_t, 16>& remaps, uint32_t slots) {
  uint32_t used[16];
  for (uint32_t l = 0; l < 16; ++l) {
    used[l] = (slots >> l) & 0x1 ? remaps[l] : 0;
  }
  const uint32_t key = uint32_t(XXH3_64bits(used, sizeof(used)));
  return key ? key : 1;
}

// The codes as literals: uam folds remapInput's loop and branches into plain moves.
void FoldInputRemaps(std::string& glsl, const std::array<uint32_t, 16>& remaps) {
  std::string out;
  out.reserve(glsl.size());
  size_t copied = 0;
  ForEachRemapRead(glsl, [&](size_t start, size_t length, uint32_t location) {
    out.append(glsl, copied, start - copied);
    out += std::to_string(remaps[location]) + "u";
    copied = start + length;
  });
  out.append(glsl, copied, std::string::npos);
  glsl.swap(out);
}

// layout(early_fragment_tests) in the GLSL of a pixel shader: before its first declaration, after every preprocessor
// line (SPIRV-Cross puts an #extension under #version, and no declaration may come before an #extension).
void DeclareEarlyZ(std::string& glsl) {
  size_t pos = glsl.find("\nlayout(");
  if (pos == std::string::npos) {
    pos = glsl.find("\nvoid main(");
  }
  glsl.insert(pos == std::string::npos ? glsl.size() : pos + 1, "layout(early_fragment_tests) in;\n");
}

// A pixel shader variant's GLSL edits.
void ApplyVariantPs(std::string& glsl, uint32_t variant) {
  if (variant & kVariantZEarly) {
    DeclareEarlyZ(glsl);
  }
  if (variant & kVariantWithoutOutput0) {
    // The statements assigning oC0 go, so what only feeds them (texture reads) goes too.
    for (size_t at = glsl.find("\n"); at != std::string::npos; at = glsl.find("\n", at + 1)) {
      const size_t start = glsl.find_first_not_of(" \t", at + 1);
      if (start != std::string::npos &&
          (glsl.compare(start, 4, "oC0 ") == 0 || glsl.compare(start, 4, "oC0.") == 0)) {
        const size_t end = glsl.find(';', start);
        if (end != std::string::npos) {
          glsl.erase(start, end + 1 - start);
        }
      }
    }
  }
}

// The 16-bit indices of a draw with NEON, 16 per iteration (the Vulkan backend's Indices16Neon, checked there
// against the plain loop). With kWrite false only their minimum and maximum (the draw's vertex range, before the
// upload space is known); with true they are also written to `output`, the store or the ring (CPU-uncached: written
// once, in order).
template <bool kWrite>
void Indices16(const uint8_t* data, uint32_t count, uint16_t* output, bool rotate, uint32_t& min,
                 uint32_t& max) {
  uint32_t i = 0;
  uint32_t mn = 0xFFFF;
  uint32_t mx = 0;
#if defined(__aarch64__)
  if (count >= 16) {
    uint16x8_t min_a = vdupq_n_u16(0xFFFF);
    uint16x8_t min_b = min_a;
    uint16x8_t max_a = vdupq_n_u16(0);
    uint16x8_t max_b = max_a;
    if (rotate) {
      for (; i + 16 <= count; i += 16) {
        const uint16x8_t a = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(data + size_t(i) * 2)));
        const uint16x8_t b = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(data + size_t(i) * 2 + 16)));
        if constexpr (kWrite) {
          vst1q_u16(output + i, a);
          vst1q_u16(output + i + 8, b);
        }
        min_a = vminq_u16(min_a, a);
        min_b = vminq_u16(min_b, b);
        max_a = vmaxq_u16(max_a, a);
        max_b = vmaxq_u16(max_b, b);
      }
    } else {
      for (; i + 16 <= count; i += 16) {
        const uint16x8_t a = vreinterpretq_u16_u8(vld1q_u8(data + size_t(i) * 2));
        const uint16x8_t b = vreinterpretq_u16_u8(vld1q_u8(data + size_t(i) * 2 + 16));
        if constexpr (kWrite) {
          vst1q_u16(output + i, a);
          vst1q_u16(output + i + 8, b);
        }
        min_a = vminq_u16(min_a, a);
        min_b = vminq_u16(min_b, b);
        max_a = vmaxq_u16(max_a, a);
        max_b = vmaxq_u16(max_b, b);
      }
    }
    mn = vminvq_u16(vminq_u16(min_a, min_b));
    mx = vmaxvq_u16(vmaxq_u16(max_a, max_b));
  }
#endif
  for (; i < count; ++i) {
    uint16_t v;
    std::memcpy(&v, data + size_t(i) * 2, 2);
    if (rotate) {
      v = std::byteswap(v);
    }
    if constexpr (kWrite) {
      output[i] = v;
    }
    mn = std::min<uint32_t>(mn, v);
    mx = std::max<uint32_t>(mx, v);
  }
  min = mn;
  max = mx;
}

// The other index cases as 32 bits: 32-bit indices (24 significant bits), any byte order, the restart index (written
// as 0xFFFFFFFF, deko3d's restart value) and the index offset (VGT_INDX_OFFSET). min > max: restarts only.
template <bool kWrite>
void Indices32(const uint8_t* data, uint32_t count, bool indices32, xenos::Endian order, bool restart,
                 uint32_t restart_index, uint32_t offset, uint32_t* output, uint32_t& min,
                 uint32_t& max) {
  uint32_t mn = UINT32_MAX, mx = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t v;
    if (indices32) {
      uint32_t raw;
      std::memcpy(&raw, data + size_t(i) * 4, 4);
      v = xenos::GpuSwap(raw, order) & 0xFFFFFF;
    } else {
      // The GPU reads 16-bit indices as 32-bit words and swaps the whole word: with k8in32 or k16in32 the two indices
      // of a word trade places (GpuSwap of a single uint16_t only knows kNone and k8in16, and returned the others
      // unswapped: indices like 0x0100 for 1, triangles across a whole mesh). Each index is the matching half of its
      // swapped word; the same result as before for kNone and k8in16.
      uint32_t word = 0;
      const uint8_t* pair = data + size_t(i & ~1u) * 2;
      // The last index of an odd count has no partner: its word's other half is padding the GPU reads too, unless
      // it would cross into the next page.
      std::memcpy(&word, pair, (i + 1 == count && !(i & 1) && (uintptr_t(pair) & 0xFFF) > 0xFFC) ? 2 : 4);
      word = xenos::GpuSwap(word, order);
      v = (i & 1) ? (word >> 16) : (word & 0xFFFF);
    }
    if (restart && v == restart_index) {
      if constexpr (kWrite) {
        output[i] = UINT32_MAX;
      }
      continue;
    }
    v = (v + offset) & 0xFFFFFF;
    mn = std::min(mn, v);
    mx = std::max(mx, v);
    if constexpr (kWrite) {
      output[i] = v;
    }
  }
  min = mn;
  max = mx;
}

// The Xbox 360 vertex format as deko3d's attribute size and type (FormatAttribute in the Vulkan backend). false if
// it is not supported.
bool Attribute(uint32_t format, bool integer_input, bool with_sign, bool integer, DkVtxAttribSize& size,
                DkVtxAttribType& type, bool& r11g11b10) {
  r11g11b10 = false;
  const DkVtxAttribType normal = integer_input ? (with_sign ? DkVtxAttribType_Sint : DkVtxAttribType_Uint)
                                 : integer       ? (with_sign ? DkVtxAttribType_Sscaled : DkVtxAttribType_Uscaled)
                                                : (with_sign ? DkVtxAttribType_Snorm : DkVtxAttribType_Unorm);
  const DkVtxAttribType float_type = integer_input ? DkVtxAttribType_Uint : DkVtxAttribType_Float;
  switch (format) {
    case 6:  // k_8_8_8_8
      size = DkVtxAttribSize_4x8;
      type = normal;
      return true;
    case 7:  // k_2_10_10_10
      size = DkVtxAttribSize_10_10_10_2;
      type = normal;
      return true;
    case 16:  // k_10_11_11: a packed normal the shader decodes itself
      if (!integer_input) {
        return false;
      }
      r11g11b10 = true;
      size = DkVtxAttribSize_1x32;
      type = DkVtxAttribType_Uint;
      return true;
    case 25:  // k_16_16
      size = DkVtxAttribSize_2x16;
      type = normal;
      return true;
    case 26:  // k_16_16_16_16
      size = DkVtxAttribSize_4x16;
      type = normal;
      return true;
    case 31:  // k_16_16_FLOAT
    case 32:  // k_16_16_16_16_FLOAT
      if (integer_input) {
        return false;
      }
      size = format == 31 ? DkVtxAttribSize_2x16 : DkVtxAttribSize_4x16;
      type = DkVtxAttribType_Float;
      return true;
    case 33:  // k_32
    case 34:  // k_32_32
    case 35:  // k_32_32_32_32
      if (!integer_input) {
        return false;
      }
      size = format == 33 ? DkVtxAttribSize_1x32 : format == 34 ? DkVtxAttribSize_2x32 : DkVtxAttribSize_4x32;
      type = with_sign ? DkVtxAttribType_Sint : DkVtxAttribType_Uint;
      return true;
    // Floats: a uint4 input reinterprets the bits (asfloat in the shader).
    case 36:  // k_32_FLOAT
      size = DkVtxAttribSize_1x32;
      type = float_type;
      return true;
    case 37:  // k_32_32_FLOAT
      size = DkVtxAttribSize_2x32;
      type = float_type;
      return true;
    case 57:  // k_32_32_32_FLOAT
      size = DkVtxAttribSize_3x32;
      type = float_type;
      return true;
    case 38:  // k_32_32_32_32_FLOAT
      size = DkVtxAttribSize_4x32;
      type = float_type;
      return true;
    default:
      return false;
  }
}

// Xenos blend factor -> deko3d (the Vulkan backend's kFactores).
DkBlendFactor Factor(uint32_t f) {
  switch (f) {
    case 1: return DkBlendFactor_One;
    case 4: return DkBlendFactor_SrcColor;
    case 5: return DkBlendFactor_InvSrcColor;
    case 6: return DkBlendFactor_SrcAlpha;
    case 7: return DkBlendFactor_InvSrcAlpha;
    case 8: return DkBlendFactor_DstColor;
    case 9: return DkBlendFactor_InvDstColor;
    case 10: return DkBlendFactor_DstAlpha;
    case 11: return DkBlendFactor_InvDstAlpha;
    case 12: return DkBlendFactor_ConstColor;
    case 13: return DkBlendFactor_InvConstColor;
    case 14: return DkBlendFactor_ConstAlpha;
    case 15: return DkBlendFactor_InvConstAlpha;
    case 16: return DkBlendFactor_SrcAlphaSaturate;
    default: return DkBlendFactor_Zero;
  }
}

// Xenos blend op: 0 add, 1 subtract, 2 min, 3 max, 4 reverse subtract (which deko3d has).
DkBlendOp Operation(uint32_t op) {
  switch (op) {
    case 1: return DkBlendOp_Sub;
    case 2: return DkBlendOp_Min;
    case 3: return DkBlendOp_Max;
    case 4: return DkBlendOp_RevSub;
    default: return DkBlendOp_Add;
  }
}

template <class T>
bool Equal(const T& a, const T& b) {
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

template <class T>
T Zeros() {
  T t;
  std::memset(&t, 0, sizeof(t));
  return t;
}

}  // namespace

// ---- Vertex input (the Vulkan backend's Entry, EntryKey and ComputeEntry)

uint64_t RenderDk::EntryKey(const DrawRequest& p) const {
  const ShaderEntry& vs = *p.vs;
  const auto& patched = p.vs_microcode;
  if (patched.size() != vs.microcode.size() || vs.elements.size() > 32) {
    return 0;
  }
  std::array<uint32_t, 32 * 6> words;
  size_t n = 0;
  for (const VertexFetchElement& element : vs.elements) {
    const size_t i = size_t(element.instruction) * 3;
    if (i + 2 >= patched.size()) {
      return 0;
    }
    words[n++] = (uint32_t(element.instruction) << 16) | (uint32_t(element.usage) << 8) | element.usage_index;
    words[n++] = vs.microcode[i];
    words[n++] = vs.microcode[i + 1];
    words[n++] = patched[i];
    words[n++] = patched[i + 1];
    words[n++] = patched[i + 2];
  }
  const uint64_t key = XXH3_64bits_withSeed(words.data(), n * sizeof(uint32_t), uint64_t(uintptr_t(p.vs)));
  return key ? key : 1;
}

const VertexInputDk* RenderDk::Entry(const DrawRequest& p) {
  if (entry_generation_ == p.vs_generation && vs_entry_ == p.vs) {
    return current_entry_;
  }
  entry_generation_ = p.vs_generation;
  vs_entry_ = p.vs;
  const uint64_t key = EntryKey(p);
  if (key) {
    if (const auto it = entries_.find(key); it != entries_.end()) {
      current_entry_ = it->second.get();
      return current_entry_;
    }
  }
  auto entry = std::make_unique<VertexInputDk>();
  if (!ComputeEntry(p, *entry)) {
    current_entry_ = nullptr;
    return nullptr;
  }
  current_entry_ = entry.get();
  if (key && entries_.size() < 4096) {
    entries_.emplace(key, std::move(entry));
  } else {
    // Without a key it is kept anyway (the pointer must stay valid while it is the current one).
    entries_.emplace(uint64_t(uintptr_t(current_entry_)) | (uint64_t(1) << 63), std::move(entry));
  }
  return current_entry_;
}

bool RenderDk::ComputeEntry(const DrawRequest& p, VertexInputDk& entry) {
  const ShaderEntry& vs = *p.vs;
  entry.remaps.fill(kRemapIdentity);
  const auto& patched = p.vs_microcode;
  if (patched.size() != vs.microcode.size()) {
    return Reject(20, "the ring's VS doesn't have the container's length");
  }
  for (DkVtxAttribState& a : entry.attributes) {
    a = Zeros<DkVtxAttribState>();
    a.isFixed = 1;  // a location the declaration does not give reads a constant
    a.size = DkVtxAttribSize_4x32;
    a.type = DkVtxAttribType_Float;
  }
  uint32_t locations_used = 0;
  // Whether an element's own instruction, patched, still fetches its register and components.
  auto own_matches = [&](const VertexFetchElement& e) {
    const size_t i = size_t(e.instruction) * 3;
    return ((patched[i] >> 12) & 0x3F) == ((vs.microcode[i] >> 12) & 0x3F) && (patched[i] & 0x1F) == 0 &&
           WrittenMask(patched[i + 1] & 0xFFF) == WrittenMask(vs.microcode[i + 1] & 0xFFF);
  };
  for (const VertexFetchElement& element : vs.elements) {
    const uint32_t reg = (vs.microcode[size_t(element.instruction) * 3] >> 12) & 0x3F;
    const uint32_t original = vs.microcode[size_t(element.instruction) * 3 + 1] & 0xFFF;
    // The element's own instruction first, when the patched one there writes the same register and components.
    // Searching by register alone took the wrong fetch when two write the same register (Dragon Age's vfx0_addv
    // fetches position and then color into r1: the color got the position's swizzle, without the D3DCOLOR red/blue
    // swap, and fire was blue). The search stays for the others: in some shaders the patched fetch at an element's
    // index writes other components (EA958ACB: texcoord1 into r2.zw, the patched fetch there into r2.xy).
    size_t q = SIZE_MAX;
    const size_t own = size_t(element.instruction) * 3;
    const bool own_found = ((patched[own] >> 12) & 0x3F) == reg && (patched[own] & 0x1F) == 0 &&
                           WrittenMask(patched[own + 1] & 0xFFF) == WrittenMask(original);
    if (own_found) {
      q = own;
    }
    for (const VertexFetchElement& other : own_found ? std::span<const VertexFetchElement>()
                                                     : std::span<const VertexFetchElement>(vs.elements)) {
      const size_t i = size_t(other.instruction) * 3;
      if (((patched[i] >> 12) & 0x3F) != reg || (patched[i] & 0x1F) != 0) {
        continue;
      }
      if (&other != &element && own_matches(other)) {
        continue;  // another element's own fetch (vfx0_cs_addv: the texcoord took the position's)
      }
      if (q == SIZE_MAX) {
        q = i;
      }
      if (WrittenMask(patched[i + 1] & 0xFFF) == WrittenMask(original)) {
        q = i;  // the one that writes the same components
        break;
      }
    }
    if (q == SIZE_MAX) {
      return Reject(21, "vertex fetch not found in the patched VS");
    }
    const uint32_t d0 = patched[q], d1 = patched[q + 1], d2 = patched[q + 2];
    const uint32_t slot = ((d0 >> 20) & 0x1F) * 3 + ((d0 >> 25) & 0x3);
    const uint32_t format = (d1 >> 16) & 0x3F;
    const uint32_t stride = (d2 & 0xFF) * 4;
    const int32_t offset = (int32_t(d2 << 1) >> 9) * 4;
    if (element.manual) {
      // Read by the shader at the index it computes (dsVfetch): the whole buffer as a storage buffer, described here.
      if (offset < 0) {
        return Reject(24, "vertex offset negative or too large");
      }
      uint32_t b = 0;
      while (b < entry.slots_manual.size() && entry.slots_manual[b] != slot) {
        ++b;
      }
      if (b == entry.slots_manual.size()) {
        if (b >= 4) {
          return Reject(26, "more than 4 vertex buffers read by the shader itself");
        }
        entry.slots_manual.push_back(slot);
      }
      VertexInputDk::Manual m;
      m.k = uint32_t(&element - vs.elements.data());
      m.slot = slot;
      m.format = format;
      m.offset = uint32_t(offset);
      m.stride = stride;
      m.remap = CodeRemap(original, d1 & 0xFFF);
      m.with_sign = (d1 >> 12) & 0x1;
      m.integer = (d1 >> 13) & 0x1;
      entry.manual.push_back(m);
      continue;
    }
    const int32_t location = UsageLocation(element.usage, element.usage_index);
    if (location < 0 || location >= 16 || ((locations_used >> location) & 0x1)) {
      Warn(22, "vertex element without a free location in the shader: left out");
      continue;
    }
    DkVtxAttribSize size;
    DkVtxAttribType type;
    bool r11g11b10 = false;
    if (!Attribute(format, IntegerInput(element.usage), (d1 >> 12) & 0x1, (d1 >> 13) & 0x1, size, type,
                    r11g11b10)) {
      return Reject(300 + format, "vertex format not supported yet");
    }
    if (r11g11b10) {
      entry.specialization |= 0x1;
    }
    if (offset < 0 || offset >= (1 << 14)) {
      return Reject(24, "vertex offset negative or too large");
    }
    uint32_t link = 0;
    while (link < entry.links.size() && entry.links[link].slot != slot) {
      ++link;
    }
    if (link == entry.links.size()) {
      if (link >= 16) {
        return Reject(9, "too many vertex streams");
      }
      entry.links.push_back({slot, stride});
    } else if (!entry.links[link].stride) {
      entry.links[link].stride = stride;
    }
    DkVtxAttribState& a = entry.attributes[uint32_t(location)];
    a = Zeros<DkVtxAttribState>();
    a.bufferId = link;
    a.isFixed = 0;
    a.offset = uint32_t(offset);
    a.size = size;
    a.type = type;
    entry.n_attributes = std::max(entry.n_attributes, uint32_t(location) + 1);
    entry.remaps[uint32_t(location)] = CodeRemap(original, d1 & 0xFFF);
    entry.list.push_back({uint32_t(location), link, uint32_t(offset)});
    locations_used |= uint32_t(1) << location;
  }
  for (size_t b = 0; b < entry.links.size(); ++b) {
    if (!entry.links[b].stride) {
      return Reject(25, "vertex stream without a stride");
    }
    entry.state_buffers[b] = {entry.links[b].stride, 0};
  }
  return true;
}

// ---- Framing (the Vulkan backend's ComputeFraming; deko3d receives the same numbers: its clip-space y points
// up like Direct3D's, and the library is compiled without -fvk-invert-y). viewport = {x, y, width, height, near,
// far}; the height may come out negative (a flipped target): the recording turns that into a viewport swizzle.

uint32_t RenderDk::ComputeFraming(const uint32_t* r, uint32_t vte, bool without_crop, uint32_t mode_sc,
                                    float viewport[6], float ndc[4], DkScissor& scissor) {
  float scale_x = (vte & 0x1) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_XSCALE]) : 1.0f;
  float center_x = (vte & 0x2) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_XOFFSET]) : 0.0f;
  float scale_y = (vte & 0x4) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_YSCALE]) : 1.0f;
  float center_y = (vte & 0x8) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_YOFFSET]) : 0.0f;
  const float scale_z = (vte & 0x10) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_ZSCALE]) : 1.0f;
  const float center_z = (vte & 0x20) ? Float(r[gr::XE_GPU_REG_PA_CL_VPORT_ZOFFSET]) : 0.0f;
  const uint32_t window = r[gr::XE_GPU_REG_PA_SC_WINDOW_OFFSET];
  const int32_t window_x = int32_t((window & 0x7FFF) << 17) >> 17;
  const int32_t window_y = int32_t(((window >> 16) & 0x7FFF) << 17) >> 17;
  if ((mode_sc >> 16) & 0x1) {
    center_x += float(window_x);
    center_y += float(window_y);
  }
  if (pass_scale_ != 1.0f) {
    scale_x *= pass_scale_;
    center_x *= pass_scale_;
    scale_y *= pass_scale_;
    center_y *= pass_scale_;
  }
  viewport[0] = center_x - std::abs(scale_x);
  viewport[2] = 2.0f * std::abs(scale_x);
  // A negative YSCALE (the D3D norm) gives a positive height; a positive one, an inverted height.
  viewport[1] = center_y + scale_y;
  viewport[3] = -2.0f * scale_y;
  if (!((r[gr::XE_GPU_REG_PA_CL_CLIP_CNTL] >> 19) & 0x1)) {
    Warn(14, "OpenGL clip space (dx_clip_space_def = 0): Z not adjusted");
  }
  viewport[4] = std::clamp(center_z, 0.0f, 1.0f);
  viewport[5] = std::clamp(center_z + scale_z, 0.0f, 1.0f);
  ndc[0] = 1.0f;
  ndc[1] = 1.0f;
  ndc[2] = 0.0f;
  ndc[3] = 0.0f;
  const uint32_t pass_width = g_.pass_width, pass_height = g_.pass_height;
  if (without_crop) {
    const float width = float(pass_width);
    const float height = float(pass_height);
    ndc[0] = scale_x * 2.0f / width;
    ndc[2] = (center_x - width * 0.5f) * 2.0f / width;
    ndc[1] = -scale_y * 2.0f / height;
    ndc[3] = -(center_y - height * 0.5f) * 2.0f / height;
    viewport[0] = 0.0f;
    viewport[1] = 0.0f;
    viewport[2] = width;
    viewport[3] = height;
  }
  scissor = DkScissor{};
  if (viewport[2] < 1.0f || std::abs(viewport[3]) < 1.0f) {
    return 1;
  }
  const uint32_t tl = r[gr::XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL];
  const uint32_t br = r[gr::XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR];
  int32_t x0 = int32_t(tl & 0x3FFF), y0 = int32_t((tl >> 16) & 0x3FFF);
  int32_t x1 = int32_t(br & 0x3FFF), y1 = int32_t((br >> 16) & 0x3FFF);
  if (!((tl >> 31) & 0x1)) {
    x0 += window_x;
    y0 += window_y;
    x1 += window_x;
    y1 += window_y;
  }
  if (pass_scale_ != 1.0f) {
    x0 = int32_t(std::floor(float(x0) * pass_scale_));
    y0 = int32_t(std::floor(float(y0) * pass_scale_));
    x1 = int32_t(std::ceil(float(x1) * pass_scale_));
    y1 = int32_t(std::ceil(float(y1) * pass_scale_));
  }
  x0 = std::clamp(x0, 0, int32_t(pass_width));
  x1 = std::clamp(x1, 0, int32_t(pass_width));
  y0 = std::clamp(y0, 0, int32_t(pass_height));
  y1 = std::clamp(y1, 0, int32_t(pass_height));
  if (x1 <= x0 || y1 <= y0) {
    return 2;
  }
  scissor = DkScissor{uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0)};
  return 0;
}

// ---- Render targets of a draw. Nothing to close or open: binding others is all a pass change costs.

bool RenderDk::BeginPass(const uint64_t keys[5], uint32_t pitch, uint32_t msaa, bool overwrite_color0) {
  EmitPendingSky();  // the deferred sky belongs to the pass that ends here
  std::array<ImageDk*, 5> images{};
  for (uint32_t i = 0; i < 4; ++i) {
    if (keys[i]) {
      images[i] = ColorTarget(uint32_t(keys[i] >> 24) & 0xFFF, uint32_t(keys[i] >> 16) & 0xF, pitch);
      if (!images[i]) {
        return Reject(40, "no color target");
      }
    }
  }
  if (keys[4]) {
    images[4] = DepthTarget(uint32_t(keys[4] >> 24) & 0xFFF, uint32_t(keys[4] >> 16) & 0x1, pitch);
    if (!images[4]) {
      return Reject(41, "no depth target");
    }
  }
  if (overwrite_color0 && images[0] && images[0]->contents_invalid) {
    images[0]->contents_invalid = false;
  }
  // A target whose content a resolve without copy gave away gets it back before it is drawn on (the shadow map's car
  // pass, while the shadow minimum applies, gets a pending clear instead).
  for (ImageDk* image : images) {
    if (image) {
      image->msaa = msaa;
      BeforeTargetChange(image);  // the front buffer still painted from it gets its copy first
      RestoreContents(*image, false);
    }
  }
  Before3D();
  // Creating a target records its first clear and forgets the emitted state: the binding comes after.
  uint32_t width = UINT32_MAX, height = UINT32_MAX;
  DkImageView views[4];
  const DkImageView* colors[4] = {};
  uint32_t n = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    if (images[i]) {
      dkImageViewDefaults(&views[n], &images[i]->image);
      colors[n] = &views[n];
      ++n;
      width = std::min(width, images[i]->width);
      height = std::min(height, images[i]->height);
    }
  }
  DkImageView view_z;
  if (images[4]) {
    dkImageViewDefaults(&view_z, &images[4]->image);
    width = std::min(width, images[4]->width);
    height = std::min(height, images[4]->height);
  }
  const uint32_t category = TargetCategory(pitch, keys);  // GPU time by pass type (the C2 report)
  pass_category_ = category;
  const bool erase_z = images[4] && images[4]->clear_pending;
  GpuMark(erase_z ? kGpuClears : category);
  DkCmdBuf cmd = core_.commands();
  dkCmdBufBindRenderTargets(cmd, colors, n, images[4] ? &view_z : nullptr);
  // The clears the game asked for when it resolved, done now that the targets are bound (nfsmw_dk_clear_z_deferred,
  // nfsmw_dk_clear_color_deferred): the depth's ZCULL data starts the pass valid. Only the useful area.
  bool clear = false;
  for (uint32_t i = 0, index = 0; i < 4; ++i) {
    if (images[i]) {
      if (images[i]->clear_pending) {
        if (!clear && !erase_z) {
          GpuMark(kGpuClears);
        }
        images[i]->clear_pending = false;
        ClearRows(*images[i], index, 0, ClearHeight(*images[i]));
        clear = true;
      }
      ++index;
    }
  }
  if (erase_z) {
    ImageDk& z = *images[4];
    z.clear_pending = false;
    ClearRows(z, 0, 0, ClearHeight(z));
    clear = true;
  }
  if (clear) {
    GpuMark(category);
    g_.valid = false;  // the scissor is the clear's: this draw emits all of its state again
  }
  images_pass_ = images;
  // A new pass for the deferred sky's "first draw of the pass" only when the targets change, not when the same ones
  // are bound again after a copy.
  if (erase_z || std::memcmp(keys_pass_previous_, keys, sizeof(keys_pass_previous_)) != 0) {
    std::copy(keys, keys + 5, keys_pass_previous_);
    draws_in_pass_ = 0;
  }
  // nfsmw_native_shadow_min: if this is the car pass of the shadow map, its draws are checked.
  const bool only_depth = pitch >= kSideShadowsDraws && keys[4] && !keys[0] && !keys[1] && !keys[2] &&
                                !keys[3];
  cars_shadow_pass_ = images[4] && CarsShadowPass(images[4], only_depth);
  std::copy(keys, keys + 5, g_.pass);
  g_.pass_valid = true;
  g_.pass_width = width;
  g_.pass_height = height;
  ++series_images_;  // a new pass: the framing cache keys on it
  g_.pass_series = series_images_;
  pass_scale_ = 1.0f;
  return true;
}

// ---- The deferred sky

void RenderDk::EmitPendingSky() {
  if (!sky_pending_) {
    return;
  }
  sky_pending_ = false;
  ++sky_emitted_;
  const SkyDk& c = sky_;
  const Recorded& e = c.state;
  DkCmdBuf cmd = core_.commands();
  // Everything it would have emitted in its own place, from what it left in g_; then nothing tracked holds.
  const DkShader* shaders[2] = {e.vs, e.ps};
  dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
  dkCmdBufBindRasterizerState(cmd, &e.raster);
  dkCmdBufBindColorState(cmd, &e.color);
  dkCmdBufBindColorWriteState(cmd, &e.masks);
  for (uint32_t i = 0; i < 4; ++i) {
    if ((e.color.blendEnableMask >> i) & 0x1) {
      dkCmdBufBindBlendState(cmd, i, &e.blends[i]);
    }
  }
  dkCmdBufBindDepthStencilState(cmd, &e.depth);
  if (e.depth.stencilTestEnable) {
    dkCmdBufSetStencil(cmd, DkFace_Front, uint8_t(e.stencil[0] >> 16), uint8_t(e.stencil[0]), uint8_t(e.stencil[0] >> 8));
    dkCmdBufSetStencil(cmd, DkFace_Back, uint8_t(e.stencil[1] >> 16), uint8_t(e.stencil[1]), uint8_t(e.stencil[1] >> 8));
  }
  dkCmdBufSetBlendConst(cmd, e.blend_constant[0], e.blend_constant[1], e.blend_constant[2],
                        e.blend_constant[3]);
  if (e.raster.depthBiasEnableMask) {
    dkCmdBufSetDepthBias(cmd, e.bias[0], 0.0f, e.bias[1]);
  }
  dkCmdBufSetPrimitiveRestart(cmd, e.restart, 0xFFFFFFFFu);
  const DkViewport v = {e.viewport[0], e.viewport[1], e.viewport[2], e.viewport[3], e.viewport[4], e.viewport[5]};
  dkCmdBufSetViewports(cmd, 0, &v, 1);
  const DkViewportSwizzle sw = {DkSwizzle_PositiveX, e.flipped ? DkSwizzle_NegativeY : DkSwizzle_PositiveY,
                                DkSwizzle_PositiveZ, DkSwizzle_PositiveW};
  dkCmdBufSetViewportSwizzles(cmd, 0, &sw, 1);
  dkCmdBufSetScissors(cmd, 0, &e.scissor, 1);
  dkCmdBufBindVtxAttribState(cmd, e.entry->attributes.data(), e.entry->n_attributes);
  dkCmdBufBindVtxBufferState(cmd, e.entry->state_buffers.data(), uint32_t(e.entry->links.size()));
  if (e.n_textures) {
    dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, e.textures.data(), e.n_textures);
  }
  dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0, e.ubo[0], kUboBytesVs);
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 1, e.ubo[1], kUboBytesPs);
  dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 2, e.ubo[2], kUboBytesShared);
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 2, e.ubo[2], kUboBytesShared);
  for (uint32_t b = 0; b < c.n_buffers; ++b) {
    dkCmdBufBindVtxBuffers(cmd, b, &c.buffers[b], 1);  // one per call (deko3d 0.5.0, see Draw)
  }
  if (c.with_indices) {
    dkCmdBufBindIdxBuffer(cmd, c.indices_16 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32, c.indices);
    dkCmdBufDrawIndexed(cmd, c.primitive, c.n_indices, 1, 0, -int32_t(c.vmin), 0);
  } else {
    dkCmdBufDraw(cmd, c.primitive, c.count, 1, 0, 0);
  }
  ++draws_in_pass_;
  // The next draw emits all of its own state again; the pass stays bound. What it compares without g_.valid (the
  // shaders and the uniform buffers) is what the sky left bound.
  g_.valid = false;
  g_.vs = e.vs;
  g_.ps = e.ps;
  g_.gs = nullptr;
  std::copy(std::begin(e.ubo), std::end(e.ubo), std::begin(g_.ubo));
}

// Once per frame (Present): the guard counts the frames in which the dome appears.
void RenderDk::CloseSkyGuardFrame() {
  const uint32_t in_this_one = sky_guard_in_frame_;
  sky_guard_in_frame_ = 0;
  if (sky_guard_ != kSkyWatching || in_this_one == 0) {
    return;  // a frame without the dome (menus, loading) says nothing
  }
  sky_guard_max_ = std::max(sky_guard_max_, in_this_one);
  if (in_this_one == 1) {
    ++sky_guard_with_one_;
  }
  if (++sky_guard_frames_ < kSkyFramesTest) {
    return;
  }
  if (sky_guard_max_ == 1 && sky_guard_with_one_ >= kSkyFramesTest) {
    sky_guard_ = kSkyDeferring;
    REXLOG_INFO("[deko3d] sky: guard PASSED ({} frames with exactly one dome, never two); the scene's sky "
                "is deferred from now on",
                sky_guard_with_one_);
  } else {
    sky_guard_ = kSkyDiscarded;
    REXLOG_WARN("[deko3d] sky: guard NOT passed (at most {} domes in a frame, {} of {} with one); the "
                "defers nothing",
                sky_guard_max_, sky_guard_with_one_, sky_guard_frames_);
  }
}

// ---- Shaders

RenderDk::InfoShader& RenderDk::Info(const ShaderEntry& entry) {
  InfoShader& info = info_shaders_[&entry];
  if (!info.hash) {
    const auto& spirv = entry.spirv;
    info.hash = deko::HashSpirv(spirv) ^ entry.glsl_salt;
    info.mask = deko::SpecializationMask(spirv);
  }
  if (!entry.vertices && !info.interpolators_ready) {
    // What the pixel shader reads: the vertex shader variant (the PC tool does the same, nfsmw_dksh.cpp).
    const deko::GlslDeko parsed = deko::GlslFromLibrary(entry.glsl, false, 0);
    info.interpolators = parsed.interpolators;
    info.textures_shadow = parsed.textures_shadow;
    info.interpolators_ready = true;
  }
  return info;
}

const DkShader* RenderDk::Shader(const ShaderEntry& entry, uint32_t specialization, uint32_t outputs,
                                   uint32_t variant_ps, const std::array<uint32_t, 16>* remaps) {
  InfoShader& info = Info(entry);
  // DAO_DK_FOLD_REMAPS=0: vertex shaders read their input remaps from the constants (one DKSH per shader).
  static const bool fold_remaps = [] {
    const char* e = std::getenv("DAO_DK_FOLD_REMAPS");
    return !(e && e[0] == '0');
  }();
  uint32_t remap_key = 0;
  if (entry.vertices && remaps && fold_remaps) {
    if (!info.remap_ready) {
      info.remap_slots = RemapSlots(entry.glsl);
      info.remap_ready = true;
    }
    if (info.remap_slots) {
      remap_key = RemapKey(*remaps, info.remap_slots);
    }
  }
  // The SPIR-V: the library's, or the bright pass replaced by a glow variant (same inputs and constants, so the
  // library shader's mask applies). DAO: the GLSL compiled below is always the library's (GlslFromLibrary); DAO
  // has no SPIR-V variants (default RenderHooks).
  std::span<const uint32_t> spirv(entry.spirv);
  if (variant_ps) {
    const std::span<const uint32_t> v = hooks_.SpirvVariant(variant_ps);
    if (!v.empty()) {
      spirv = v;
    }
  }
  const uint32_t spec = specialization & info.mask;
  const uint32_t variant = entry.vertices ? outputs : variant_ps;
  const LoadedKey key{&entry, spec, variant, remap_key};
  if (const auto it = loaded_.find(key); it != loaded_.end()) {
    return it->second.get();
  }
  const deko::CacheDksh::Key cache_key{info.hash, spec, variant, remap_key};
  char name[80];
  std::snprintf(name, sizeof(name), "%s n%u %08X %08X R%08X", entry.vertices ? "VS" : "PS", entry.number, spec,
                variant, remap_key);
  auto load = [&](const std::vector<uint8_t>& dksh) -> const DkShader* {
    auto shader = std::make_unique<DkShader>();
    if (!core_.LoadShader(*shader, dksh, name)) {
      shader.reset();
    }
    const DkShader* pointer = shader.get();
    if (pointer) {
      // For the GPU profile: uam's DkshHeader (code_sz at 12, programs_off at 16) and the program header's num_gprs
      // (at 8) and per_warp_scratch_sz (at 20).
      ShaderDataDk data{info.hash, entry.number, spec, variant, entry.vertices};
      uint32_t header[6] = {};
      if (dksh.size() >= sizeof(header)) {
        std::memcpy(header, dksh.data(), sizeof(header));
        data.bytes_code = header[3];
        uint32_t program[6] = {};
        if (uint64_t(header[4]) + sizeof(program) <= dksh.size()) {
          std::memcpy(program, dksh.data() + header[4], sizeof(program));
          data.regs = program[2];
          data.scratch = program[5];
        }
      }
      data_shaders_[pointer] = data;
    }
    loaded_.emplace(key, std::move(shader));
    return pointer;
  };
  if (const std::vector<uint8_t>* dksh = cache_.Find(cache_key)) {
    ++hits_cache_;
    return load(*dksh);
  }
  static const bool in_background = REXCVAR_GET(nfsmw_dk_compile_in_background);
  if (remap_key && in_background) {
    // The folded variant compiles on the worker; meanwhile the one reading the constants draws the same.
    const uint64_t h = XXH3_64bits(&cache_key, sizeof(cache_key));
    if (in_background_.emplace(h, true).second) {
      deko::GlslDeko g = deko::GlslFromLibrary(entry.glsl, true, spec, variant);
      if (!g.glsl.empty()) {
        FoldInputRemaps(g.glsl, *remaps);
        std::weak_ptr<Tray> tray = tray_;
        compiler_.Enqueue(true, std::move(g.glsl), [tray, cache_key](deko::Compiler::Result r) {
          if (const auto b = tray.lock()) {
            std::lock_guard<std::mutex> latch(b->lock);
            if (r.ok) {
              b->done.emplace_back(cache_key, std::move(r.dksh));
            } else {
              ++b->failed;
            }
          }
        });
      }
    }
    return Shader(entry, specialization, outputs, variant_ps, nullptr);
  }
  if (entry.vertices && variant != kAllOutputs && in_background &&
      cache_.Find({info.hash, spec, kAllOutputs})) {
    // The variant with every interpolator draws the same (the pixel shader ignores the rest) while the exact one
    // compiles on the worker; it is not remembered here, so the next draw looks in the cache again.
    const uint64_t h = XXH3_64bits(&cache_key, sizeof(cache_key));
    if (in_background_.emplace(h, true).second) {
      const deko::GlslDeko g = deko::GlslFromLibrary(entry.glsl, true, spec, variant);
      if (!g.glsl.empty()) {
        std::weak_ptr<Tray> tray = tray_;
        compiler_.Enqueue(true, g.glsl, [tray, cache_key](deko::Compiler::Result r) {
          if (const auto b = tray.lock()) {
            std::lock_guard<std::mutex> latch(b->lock);
            if (r.ok) {
              b->done.emplace_back(cache_key, std::move(r.dksh));
            } else {
              ++b->failed;
            }
          }
        });
      }
    }
    return Shader(entry, specialization, kAllOutputs);
  }
  if (!entry.vertices && variant_ps && in_background) {
    // A pixel shader variant draws as the library's shader while it compiles on the worker: the same image (early
    // depth only changes speed) or, for the glow, the game's own bright pass for a few frames.
    const uint64_t h = XXH3_64bits(&cache_key, sizeof(cache_key));
    if (in_background_.emplace(h, true).second) {
      deko::GlslDeko g = deko::GlslFromLibrary(entry.glsl, false, spec, kAllOutputs);
      if (!g.glsl.empty()) {
        if (!entry.vertices) {
          ApplyVariantPs(g.glsl, variant_ps);
        }
        std::weak_ptr<Tray> tray = tray_;
        compiler_.Enqueue(false, g.glsl, [tray, cache_key](deko::Compiler::Result r) {
          if (const auto b = tray.lock()) {
            std::lock_guard<std::mutex> latch(b->lock);
            if (r.ok) {
              b->done.emplace_back(cache_key, std::move(r.dksh));
            } else {
              ++b->failed;
            }
          }
        });
      }
    }
    return Shader(entry, specialization, outputs, 0);
  }
  // DAO_DK_COMPILE_BACKGROUND_ONLY (default on): missing shaders compile on the worker; their draws wait.
  static const bool background_only = [] {
    const char* e = std::getenv("DAO_DK_COMPILE_BACKGROUND_ONLY");
    return !(e && e[0] == '0');
  }();
  if (background_only && in_background) {
    const uint64_t h = XXH3_64bits(&cache_key, sizeof(cache_key));
    if (in_background_.emplace(h, true).second) {
      deko::GlslDeko g =
          deko::GlslFromLibrary(entry.glsl, entry.vertices, spec, entry.vertices ? variant : kAllOutputs);
      if (g.glsl.empty()) {
        REXLOG_ERROR("[deko3d] {}: could not be turned into GLSL: {}", name, g.error);
        loaded_.emplace(key, nullptr);
        return nullptr;
      }
      if (!entry.vertices) {
        ApplyVariantPs(g.glsl, variant_ps);
      }
      ++compiled_background_only_;
      if (compiled_background_only_ <= 64) {
        REXLOG_INFO("[deko3d] {} compiling in the background, its draws skipped meanwhile", name);
      }
      std::weak_ptr<Tray> tray = tray_;
      compiler_.Enqueue(entry.vertices, std::move(g.glsl), [tray, cache_key](deko::Compiler::Result r) {
        if (const auto b = tray.lock()) {
          std::lock_guard<std::mutex> latch(b->lock);
          if (r.ok) {
            b->done.emplace_back(cache_key, std::move(r.dksh));
          } else {
            ++b->failed;
          }
        }
      });
    }
    return nullptr;
  }
  // On the spot (it blocks the ring thread for one compile: ~40-100 ms on the console).
  const uint64_t start = deko::NowNs();
  deko::GlslDeko g =
      deko::GlslFromLibrary(entry.glsl, entry.vertices, spec, entry.vertices ? variant : kAllOutputs);
  if (g.glsl.empty()) {
    REXLOG_ERROR("[deko3d] {}: could not be turned into GLSL: {}", name, g.error);
    loaded_.emplace(key, nullptr);
    return nullptr;
  }
  if (!entry.vertices) {
    ApplyVariantPs(g.glsl, variant_ps);
  } else if (remap_key) {
    FoldInputRemaps(g.glsl, *remaps);
  }
  const deko::Compiler::Result r = compiler_.Compile(entry.vertices, g.glsl);
  if (!r.ok) {
    REXLOG_ERROR("[deko3d] {}: uam doesn't compile it: {}", name, r.log);
    loaded_.emplace(key, nullptr);
    return nullptr;
  }
  ++compiled_in_act_;
  if (compiled_in_act_ <= 64) {
    REXLOG_INFO("[deko3d] {} compiled on the spot in {:.1f} ms ({} bytes of DKSH)", name,
                double(deko::NowNs() - start) / 1e6, r.dksh.size());
  }
  cache_.Add(cache_key, r.dksh);
  cache_dirty_ = true;
  return load(r.dksh);
}

void RenderDk::CollectCompilations() {
  std::vector<std::pair<deko::CacheDksh::Key, std::vector<uint8_t>>> done;
  uint32_t failed = 0;
  {
    std::lock_guard<std::mutex> latch(tray_->lock);
    done.swap(tray_->done);
    failed = tray_->failed;
    tray_->failed = 0;
  }
  for (auto& [key, dksh] : done) {
    cache_.Add(key, std::move(dksh));
    ++compiled_in_background_;
    cache_dirty_ = true;
  }
  if (failed) {
    REXLOG_WARN("[deko3d] {} background compilations failed (the full variant is used instead)", failed);
  }
}

// ---- The draw

// D3D's clear by draw. Its vertex shader (a built-in, 7DBBAE71...) takes positions in pixels and a float4 color per
// vertex (32_32_32 at 0, 32_32_32_32_FLOAT at 12, big-endian). D3D clears a color target in two parts: one draw
// writes the color to its lower rows, and a depth-only draw on the same EDRAM base at half the pitch fills the rest,
// with a depth value whose bits read back as that color (the same EDRAM tiles, counted in tiles of 80x16 samples:
// the depth part may be multisampled and narrower, so its rows map to color rows through the tile index). Here depth and color are separate images, so that part is done as a clear of the color rows it
// covers (Dragon Age: the distortion map's neutral grey; left black, the distortion pass shifted the scene).
void RenderDk::D3dClearAlias(const uint64_t keys[5], uint32_t msaa, const uint8_t* vertices, uint32_t stride,
                             uint32_t count) {
  if (!vertices || stride < 28 || !count) {
    d3d_color_clear_.valid = false;
    return;
  }
  auto load = [&](uint32_t vertex, uint32_t word) {
    const uint8_t* b = vertices + vertex * stride + word * 4;
    const uint32_t bits = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
  };
  const auto base_of = [](uint64_t key) { return uint32_t(key >> 24) & 0xFFF; };
  if (keys[0] && !keys[1] && !keys[4]) {
    d3d_color_clear_ = {true, base_of(keys[0]), uint32_t(keys[0] >> 16) & 0xF, uint32_t(keys[0]) & 0x3FFF, msaa,
                        {load(0, 3), load(0, 4), load(0, 5), load(0, 6)}};
    return;
  }
  const D3dColorClear clear = d3d_color_clear_;
  d3d_color_clear_.valid = false;
  if (!clear.valid || keys[0] || !keys[4] || base_of(keys[4]) != clear.base) {
    return;
  }
  // Tiles per row and pixel rows per tile row: 4x samples are 2x2 per pixel, 2x 1x2.
  const auto tiles_per_row = [](uint32_t pitch, uint32_t samples) { return ((pitch << (samples >= 2)) + 79) / 80; };
  const auto rows_per_tile = [](uint32_t samples) { return samples ? 8u : 16u; };
  const uint32_t tiles_depth = tiles_per_row(uint32_t(keys[4]) & 0x3FFF, msaa);
  const uint32_t tiles_color = tiles_per_row(clear.pitch, clear.msaa);
  if (!tiles_depth || !tiles_color) {
    return;
  }
  float y_min = FLT_MAX, y_max = -FLT_MAX;
  for (uint32_t v = 0; v < count; ++v) {
    y_min = std::min(y_min, load(v, 1));
    y_max = std::max(y_max, load(v, 1));
  }
  ImageDk* target = ColorTarget(clear.base, clear.format, clear.pitch);
  if (!target) {
    return;
  }
  const uint32_t first = uint32_t(std::max(0.0f, std::floor((y_min + 0.5f) / rows_per_tile(msaa)))) * tiles_depth;
  const uint32_t last = uint32_t(std::max(0.0f, std::ceil((y_max + 0.5f) / rows_per_tile(msaa)))) * tiles_depth;
  const int32_t y0 = int32_t(first / tiles_color * rows_per_tile(clear.msaa));
  const int32_t y1 = int32_t((last + tiles_color - 1) / tiles_color * rows_per_tile(clear.msaa));
  ClearRect(*target, 0, y0, int32_t(target->width), y1, clear.color, 0.0f, 0, false);
  g_.pass_valid = false;
}

// D3D's clears by draw, on the other targets in the same EDRAM tiles. Without predicated tiling (Dragon Age with
// DAO_SCENE_TILES=1), D3D clears the 1280x720 scene by drawing 640x720 with 4x MSAA on the same EDRAM bases: as many
// samples in half the width, so the same tiles. Here a target is an image per base, format and pitch, so that draw
// only cleared a 640-wide image of its own, and the scene's depth and color kept the last frame's (the depth test
// then left a white player-shaped hole). With tiling, the tiles' resolves clear instead (RB_COPY_CONTROL).
// So: the tiles the clear covers, and in every other target of the same kind (color of the same format; any depth)
// whose tiles they overlap, the pixels those tiles hold, cleared to the same value. Tiles only partly covered are
// left alone. EDRAM wrapping past its 2048 tiles is not followed.
// A depth-only clear is not a depth clear when it is the depth half of a color clear (D3dClearAlias): its value is
// the color's bits. Those come right after the color half on the same base, or have a negative depth (black);
// clearing the depth targets there with them darkened the scene's bottom rows (a shadow map's depth).
void RenderDk::D3dClearOverlaps(const uint64_t keys[5], uint32_t masks, uint32_t msaa, uint32_t control_depth,
                                uint32_t stencil_reference, const uint8_t* vertices, uint32_t stride,
                                uint32_t count) {
  const uint32_t color_base_before = d3d_clear_color_base_;
  d3d_clear_color_base_ = keys[0] ? uint32_t(keys[0] >> 24) & 0xFFF : UINT32_MAX;
  if (!vertices || stride < 28 || !count) {
    return;
  }
  auto load = [&](uint32_t vertex, uint32_t word) {
    const uint8_t* b = vertices + vertex * stride + word * 4;
    const uint32_t bits = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
  };
  // The draw is a rectangle list, 3 vertices a rectangle (an L-shaped clear is two): each is taken on its own.
  float x_min = 0.0f, x_max = 0.0f, y_min = 0.0f, y_max = 0.0f;
  // Tiles of 80x16 samples: 4x samples are 2x2 per pixel, 2x 1x2.
  const auto tiles_per_row = [](uint32_t pitch, uint32_t samples) { return ((pitch << (samples >= 2)) + 79) / 80; };
  const auto rows_per_tile = [](uint32_t samples) { return samples ? 8u : 16u; };
  const auto base_of = [](uint64_t key) { return int32_t(uint32_t(key >> 24) & 0xFFF); };
  // The draw's rectangle in tiles: rows [row0, row1) and columns [column0, column1) of tiles from its base, only
  // the tiles it covers whole.
  struct Span {
    int32_t base, across, row0, row1, column0, column1;
  };
  auto covered = [&](uint64_t key, Span& span) {
    const uint32_t pitch = uint32_t(key) & 0x3FFF;
    if (!pitch) {
      return false;
    }
    const int32_t rows = int32_t(rows_per_tile(msaa)), samples_x = msaa >= 2 ? 2 : 1;
    const int32_t top = std::max(0, int32_t(std::floor(y_min + 0.5f))), bottom = int32_t(std::ceil(y_max + 0.5f));
    const int32_t left = std::max(0, int32_t(std::floor(x_min + 0.5f))), right = int32_t(std::ceil(x_max + 0.5f));
    span.base = base_of(key);
    span.across = int32_t(tiles_per_row(pitch, msaa));
    span.row0 = (top + rows - 1) / rows;
    span.row1 = bottom / rows;
    span.column0 = (left * samples_x + 79) / 80;
    span.column1 = std::min(span.across, right * samples_x / 80);
    if (right >= int32_t(pitch)) {
      span.column1 = span.across;  // to the end of the row: a last tile wider than the pitch counts as covered
    }
    return span.row1 > span.row0 && span.column1 > span.column0;
  };
  // In target t (its own base and pitch), the tiles of the span it holds whole, as a rectangle.
  // A span of whole rows maps to any target as a range of tiles; a narrower one only to a target with as many tiles
  // per row whose base is a whole number of rows away (D3D clears an 800x800 shadow map's depth with a 360-wide 4x
  // draw on the same base, 9 of its 10 tiles per row, and the rest with a second draw on the target itself).
  auto clear_overlap = [&](ImageDk& t, uint64_t key_t, const Span& span, const float* color, float z, uint8_t stencil,
                           bool only_depth) {
    const int32_t across = int32_t(tiles_per_row(uint32_t(key_t) & 0x3FFF, t.msaa));
    const int32_t rows = int32_t(rows_per_tile(t.msaa)), samples_x = t.msaa >= 2 ? 2 : 1;
    const int32_t offset = span.base - base_of(key_t);
    if (!across) {
      return;
    }
    int32_t x0 = 0, x1 = int32_t(t.width), y0 = 0, y1 = 0;
    if (span.column0 == 0 && span.column1 == span.across) {
      const int32_t from = std::max(0, offset + span.row0 * span.across), until = offset + span.row1 * span.across;
      if (until <= 0) {
        return;
      }
      y0 = (from + across - 1) / across * rows;
      y1 = until / across * rows;
    } else {
      if (across != span.across || offset % across != 0) {
        return;
      }
      y0 = std::max(0, offset / across + span.row0) * rows;
      y1 = (offset / across + span.row1) * rows;
      x0 = span.column0 * 80 / samples_x;
      x1 = span.column1 == across ? int32_t(t.width) : span.column1 * 80 / samples_x;
    }
    if (y1 > y0 && x1 > x0) {
      if (dumping_) {
        REXLOG_INFO("[deko3d] dump clear overlap: from base {:03X} on {} base {:03X} pitch {} msaa {}: ({},{})-({},{})",
                    span.base, t.depth ? "depth" : "color", base_of(key_t), uint32_t(key_t) & 0x3FFF, t.msaa, x0, y0,
                    x1, y1);
      }
      ClearRect(t, x0, y0, x1, y1, color, z, stencil, false, only_depth);
    }
  };
  // The targets are keyed (base << 20) | (format << 16) | pitch; the draw's keys carry the same fields at bit 24.
  const auto map_key = [](uint64_t key) {
    return (uint64_t(uint32_t(key >> 24) & 0xFFF) << 20) | (uint64_t(uint32_t(key >> 16) & 0xF) << 16) |
           (uint32_t(key) & 0x3FFF);
  };
  // Depth written everywhere (enabled, written, ALWAYS); the stencil too if it is replaced everywhere.
  const bool writes_z = ((control_depth >> 1) & 0x1) && ((control_depth >> 2) & 0x1) && ((control_depth >> 4) & 0x7) == 7;
  const bool writes_stencil = (control_depth & 0x1) && ((control_depth >> 8) & 0x7) == 7 &&
                              ((control_depth >> 14) & 0x7) == 2 && ((stencil_reference >> 16) & 0xFF) == 0xFF;
  const float z = load(0, 2);
  const bool color_half = !keys[0] && (std::signbit(z) || color_base_before == (uint32_t(keys[4] >> 24) & 0xFFF));
  const uint32_t per_rectangle = count % 3 == 0 ? 3 : count;
  for (uint32_t first = 0; first + per_rectangle <= count; first += per_rectangle) {
    x_min = y_min = FLT_MAX;
    x_max = y_max = -FLT_MAX;
    for (uint32_t v = first; v < first + per_rectangle; ++v) {
      x_min = std::min(x_min, load(v, 0));
      x_max = std::max(x_max, load(v, 0));
      y_min = std::min(y_min, load(v, 1));
      y_max = std::max(y_max, load(v, 1));
    }
    Span span{};
    if (keys[0] && (masks & 0xF) == 0xF && covered(keys[0], span)) {
      const float color[4] = {load(0, 3), load(0, 4), load(0, 5), load(0, 6)};
      const uint32_t format = uint32_t(keys[0] >> 16) & 0xF;
      const uint64_t own = map_key(keys[0]);
      for (auto& [key_t, t] : targets_) {
        if (key_t != own && uint32_t(key_t >> 16 & 0xF) == format) {
          clear_overlap(t, (key_t >> 20) << 24 | (key_t & 0xFFFF), span, color, 0.0f, 0, false);
        }
      }
    }
    if (keys[4] && writes_z && !color_half && z <= 1.0f && covered(keys[4], span)) {
      const uint64_t own = map_key(keys[4]);
      for (auto& [key_t, t] : depths_) {
        if (key_t != own) {
          clear_overlap(t, (key_t >> 20) << 24 | (key_t & 0xFFFF), span, nullptr, z, uint8_t(stencil_reference),
                        !writes_stencil);
        }
      }
    }
  }
}

bool RenderDk::Draw(const DrawRequest& p) {
  const uint32_t* r = p.regs;
  if (!r || !p.vs || p.vs->spirv.empty()) {
    return false;
  }
  const uint64_t start_ns = deko::NowNs();
  const uint64_t wait_start_ns = core_.NsWaitingForFence();  // waits for the GPU are not recording time
  // Stage times (ns_stages_), without the waits for the GPU that may happen inside a stage.
  uint64_t mark_stage = start_ns, wait_stage = wait_start_ns;
  auto cut_stage = [&](uint32_t stage) {
    const uint64_t now = deko::NowNs(), wait = core_.NsWaitingForFence();
    ns_stages_[stage] += (now - mark_stage) - (wait - wait_stage);
    mark_stage = now;
    wait_stage = wait;
  };
  // nfsmw_dk_send_partial: what the frame recorded so far goes to the GPU now, so it draws while this thread keeps
  // recording (one submission per frame left it idle until the frame closed: 2-10 ms a frame in Dead Space 3's
  // fights). Everything is bound again afterwards. From gears2-nx's sdk-patches/0039.
  if (const int32_t each = REXCVAR_GET(nfsmw_dk_send_partial);
      each > 0 && ++draws_without_send_ >= uint32_t(each) && core_.OpenWork()) {
    draws_without_send_ = 0;
    core_.SendPartial();
    ForgetState();
    g_.pass_valid = false;
  }
  // A guest wait for the GPU: the game may rewrite vertex memory it already drew from (DedupeVertices).
  if (const uint32_t sync = g_ring_syncs.load(std::memory_order_relaxed); sync != dedupe_sync_view_) {
    dedupe_sync_view_ = sync;
    dedupe_.Forget();
    geometry_.Forget();
  }
  // --- Primitive
  const uint32_t mode_edram = r[gr::XE_GPU_REG_RB_MODECONTROL] & 0x7;
  if (mode_edram != uint32_t(xenos::EdramMode::kColorDepth) && mode_edram != 5) {
    return Reject(1, "EDRAM mode without color or depth");
  }
  // Mode 5 (depth only): the Xenos does not run the pixel shader.
  const ShaderEntry* ps = mode_edram == uint32_t(xenos::EdramMode::kColorDepth) ? p.ps : nullptr;
  if (!ps && mode_edram == uint32_t(xenos::EdramMode::kColorDepth)) {
    return false;
  }
  if (ps && ps->spirv.empty()) {
    return false;
  }
  const uint32_t initiator = r[gr::XE_GPU_REG_VGT_DRAW_INITIATOR];
  const uint32_t type = initiator & 0x3F;
  const uint32_t src = (initiator >> 6) & 0x3;
  const bool indices32 = (initiator >> 11) & 0x1;
  const uint32_t count = initiator >> 16;
  if (!count) {
    return true;
  }
  DkPrimitive primitive;
  bool supports_restart = false;
  bool rects = false;  // drawn as triangles that gs_rects_ completes
  switch (type) {
    case 2:
      primitive = DkPrimitive_Lines;
      break;
    case 3:
      primitive = DkPrimitive_LineStrip;
      supports_restart = true;
      break;
    case 4:
      primitive = DkPrimitive_Triangles;
      break;
    case 5:
      primitive = DkPrimitive_TriangleFan;
      supports_restart = true;
      break;
    case 6:
      primitive = DkPrimitive_TriangleStrip;
      supports_restart = true;
      break;
    case 8:  // rectangle list: three corners each, the fourth made by the geometry shader
      if (!gs_rects_valid_) {
        return Reject(408, "rect list without the geometry shader");
      }
      primitive = DkPrimitive_Triangles;
      rects = true;
      break;
    case 13:
      primitive = DkPrimitive_Quads;  // native (the Vulkan backend makes triangle lists of them)
      break;
    case 1:
      // Point list: Dead Space 2 reduces the scene's luminance into its 64x8 exposure target with points. Their size
      // is set before the draw (PA_ITS_POINT_SIZE).
      primitive = DkPrimitive_Points;
      {
        // Which shaders draw points, and the fixed size they get (the vertex shader's own size is not used).
        static uint32_t logged = 0;
        if (logged < 12) {
          ++logged;
          REXLOG_INFO("[deko3d] point list: VS {:016X} PS {:016X}, PA_ITS_POINT_SIZE {:08X}, {} vertices",
                      p.vs ? p.vs->hash : 0, p.ps ? p.ps->hash : 0, r[gr::XE_GPU_REG_PA_ITS_POINT_SIZE], count);
        }
      }
      break;
    default:
      return Reject(100 + type, "primitive type not supported yet");
  }
  if (src == uint32_t(xenos::SourceSelect::kImmediate)) {
    return Reject(2, "immediate indices");
  }
  const bool without_crop = (r[gr::XE_GPU_REG_PA_CL_CLIP_CNTL] >> 16) & 0x1;
  const uint32_t mode_sc = r[gr::XE_GPU_REG_PA_ITS_SC_MODE_CNTL];
  if (((mode_sc >> 3) & 0x3) == 2 && ((mode_sc >> 5) & 0x7) != 2) {
    return Reject(4, "polygons drawn as points or lines");
  }
  const VertexInputDk* entry = Entry(p);
  if (!entry) {
    return false;
  }

  // --- Render targets and what can be skipped
  const uint32_t pitch = r[gr::XE_GPU_REG_RB_SURFACE_INFO] & 0x3FFF;
  const uint32_t reg_mask =
      mode_edram == uint32_t(xenos::EdramMode::kColorDepth) ? r[gr::XE_GPU_REG_RB_COLOR_MASK] : 0;
  static constexpr uint32_t kInfoColor[4] = {gr::XE_GPU_REG_RB_COLOR_INFO, gr::XE_GPU_REG_RB_COLOR1_INFO,
                                             gr::XE_GPU_REG_RB_COLOR2_INFO, gr::XE_GPU_REG_RB_COLOR3_INFO};
  static constexpr uint32_t kBlend[4] = {gr::XE_GPU_REG_RB_BLENDCONTROL0, gr::XE_GPU_REG_RB_BLENDCONTROL1,
                                          gr::XE_GPU_REG_RB_BLENDCONTROL2, gr::XE_GPU_REG_RB_BLENDCONTROL3};
  uint64_t keys[5] = {};
  uint32_t masks = 0;
  bool has_target = false;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t mask = (reg_mask >> (i * 4)) & 0xF;
    if (!mask || !ps || !((ps->outputs >> i) & 0x1)) {
      continue;
    }
    const uint32_t info = r[kInfoColor[i]];
    const uint32_t format = (info >> 16) & 0xF;
    if (DkImageFormat host; !ColorTargetFormatDk(format, host)) {
      return Reject(200 + format, "color target format not supported yet");
    }
    keys[i] = (uint64_t(1) << 63) | (uint64_t(info & 0xFFF) << 24) | (uint64_t(format) << 16) | pitch;
    masks |= mask << (i * 4);
    has_target = true;
  }
  // A reload into a target that still holds what it was resolved to writes nothing new there.
  bool without_output0 = false;
  note_skip_base_ = 0;
  if (ps && ps->reload) {
    if (masks & 0xF) {
      const uint32_t info = r[kInfoColor[0]];
      ImageDk* target = ColorTarget(info & 0xFFF, (info >> 16) & 0xF, pitch);
      for (const ShaderSampler& sampler : ps->samplers) {
        if (target && sampler.reg < 16) {
          const uint32_t sbase = r[kRegFetch + uint32_t(sampler.reg) * 6 + 1] & 0x1FFFF000u;
          if (target->contents_invalid && target->swap_key && target->resolved_base == sbase) {
            swap_banned_.insert(target->swap_key);
            target->swap_key = 0;
          }
          if (TargetHoldsResolved(*target, sbase)) {
            masks &= ~0xFu;
            without_output0 = true;
            note_skip_base_ = sbase;
            ++reloads_skipped_;
            break;
          }
        }
      }
    }
    if (masks & 0xF0) {
      // Target 1 of xenonreload writes resolved depth bytes back into EDRAM's depth base aliased as
      // color. On deko3d, DepthTarget(base1) is a separate image that already retains its depth buffer,
      // so skip target 1 too (which also prevents MakeDepthBytes from running a full-screen 3D copy).
      const uint32_t info1 = r[kInfoColor[1]];
      const uint32_t base1 = info1 & 0xFFF;
      for (uint32_t dfmt = 0; dfmt < 2 && (masks & 0xF0); ++dfmt) {
        auto dit = depths_.find((uint64_t(base1) << 20) | (uint64_t(dfmt) << 16) | pitch);
        if (dit == depths_.end()) {
          continue;
        }
        for (const ShaderSampler& sampler : ps->samplers) {
          if (sampler.reg < 16 &&
              TargetHoldsResolvedDepth(dit->second, r[kRegFetch + uint32_t(sampler.reg) * 6 + 1] & 0x1FFFF000u)) {
            masks &= ~0xF0u;
            break;
          }
        }
      }
    }
    if (!masks) {
      return true;
    }
  }
  // What this draw samples, for the copies learned as never sampled (cached texture bindings skip ResolvedTexture).
  if (ps && !dead_watch_.empty()) {
    for (const ShaderSampler& sampler : ps->samplers) {
      if (sampler.reg < 16) {
        NoteSampled(r[kRegFetch + uint32_t(sampler.reg) * 6 + 1] & 0x1FFFF000u);
      }
    }
  }
  const uint32_t control_depth = r[gr::XE_GPU_REG_RB_DEPTHCONTROL];
  if (dumping_) {
    // The dump frame's draws, in order: shaders, color target and the textures each sampler register points at.
    std::string textures_text;
    if (ps) {
      for (const ShaderSampler& sampler : ps->samplers) {
        const uint32_t* fetch = r + kRegFetch + uint32_t(sampler.reg) * 6;
        textures_text += fmt::format(" t{}={:08X}/{}x{}/f{} [{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]", sampler.reg,
                                     fetch[1] & 0xFFFFF000, (fetch[2] & 0x1FFF) + 1, ((fetch[2] >> 13) & 0x1FFF) + 1,
                                     fetch[1] & 0x3F, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);
        // DAO_DUMP_TEXTURE=<hex address>[,...]: those textures' first 256 KB as stored, to decode them on the PC.
        static const std::string dump_textures = std::getenv("DAO_DUMP_TEXTURE") ? std::getenv("DAO_DUMP_TEXTURE") : "";
        const std::string address_text = fmt::format("{:08X}", fetch[1] & 0xFFFFF000);
        if (!dump_textures.empty() && dump_textures.find(address_text) != std::string::npos) {
          if (FILE* file = std::fopen(("sdmc:/switch/dao/userdata/tex_" + address_text + ".bin").c_str(), "wb")) {
            std::fwrite(memory_->TranslatePhysical(fetch[1] & 0x1FFFF000), 1, 262144, file);
            std::fclose(file);
          }
        }
      }
    }
    REXLOG_INFO("[deko3d] dump draw: VS {:016X} PS {:016X} color {:016X} masks {:04X} blend {:08X} depth {:08X} "
                "depth info {:08X} surface {:08X} window offset {:08X} stencil {:08X} color control {:08X} alpha ref {}{}",
                p.vs->hash, ps ? ps->hash : 0, keys[0], masks, r[kBlend[0]], control_depth,
                r[gr::XE_GPU_REG_RB_DEPTH_INFO], r[gr::XE_GPU_REG_RB_SURFACE_INFO], r[gr::XE_GPU_REG_PA_SC_WINDOW_OFFSET],
                r[gr::XE_GPU_REG_RB_STENCILREFMASK],
                r[gr::XE_GPU_REG_RB_COLORCONTROL], Float(r[gr::XE_GPU_REG_RB_ALPHA_REF]), textures_text);
    // The first constants of both stages, to check what the shaders get.
    std::string constants;
    for (uint32_t i = 0; i < 12; ++i) {
      const uint32_t at = (i < 6 ? kRegConstantsVs + i * 4 : kRegConstantsPs + (i - 6) * 4);
      constants += fmt::format(" {}{}={:g},{:g},{:g},{:g}", i < 6 ? "vc" : "pc", i < 6 ? i : i - 6, Float(r[at]),
                               Float(r[at + 1]), Float(r[at + 2]), Float(r[at + 3]));
    }
    REXLOG_INFO("[deko3d] dump constants:{}", constants);
  }
  // Draws that cannot change a pixel (nfsmw_native_skip_invisible; the Vulkan backend explains both cases).
  const bool skip_invisible = REXCVAR_GET(nfsmw_native_skip_invisible);  // read each time: the game can switch it (ds2 safe mode)
  if (skip_invisible && masks) {
    const uint32_t control_color = r[gr::XE_GPU_REG_RB_COLORCONTROL];
    const bool alpha_never = ((control_color >> 3) & 0x1) && (control_color & 0x7) == 0;
    uint32_t masks_useful = 0;
    for (uint32_t i = 0; i < 4; ++i) {
      const uint32_t mask_i = (masks >> (i * 4)) & 0xF;
      if (!mask_i) {
        continue;
      }
      const uint32_t m = r[kBlend[i]] & 0x1FFF1FFF;
      const bool copy_color = (m & 0x1F) == 0 && ((m >> 8) & 0x1F) == 1 && ((m >> 5) & 0x7) == 0;
      const bool copy_alpha = ((m >> 16) & 0x1F) == 0 && ((m >> 24) & 0x1F) == 1 && ((m >> 21) & 0x7) == 0;
      if (((mask_i & 0x7) != 0 && !copy_color) || ((mask_i & 0x8) != 0 && !copy_alpha)) {
        masks_useful |= mask_i << (i * 4);
      }
    }
    if (!masks_useful || alpha_never) {
      const bool leaves_trace =
          !alpha_never && ((((control_depth >> 1) & 0x1) && ((control_depth >> 2) & 0x1)) ||
                          (control_depth & 0x1));
      if (!leaves_trace) {
        return true;
      }
    }
  }
  // No color to write: the pixel shader only matters if it can discard or writes depth.
  if (!masks && ps) {
    const uint32_t control_color = r[gr::XE_GPU_REG_RB_COLORCONTROL];
    const bool test_alpha = ((control_color >> 3) & 0x1) && (control_color & 0x7) != 7;
    const bool without_ps_without_color = REXCVAR_GET(nfsmw_native_without_ps_without_color);  // read each time: the game can switch it (ds2 safe mode)
    if (!test_alpha && !ps->discards && !(ps->outputs & 0x10)) {
      if (without_ps_without_color) {
        ps = nullptr;
      }
    } else if (REXCVAR_GET(nfsmw_shadows_without_vegetation) && REXCVAR_GET(nfsmw_native_ps_only_alpha)) {
      // Only the alpha test is left (vegetation in the shadow map): not drawn (nfsmw_shadows_without_vegetation).
      return true;
    }
  }
  if (control_depth & 0x3) {  // stencil or z
    const uint32_t info = r[gr::XE_GPU_REG_RB_DEPTH_INFO];
    keys[4] = (uint64_t(1) << 62) | (uint64_t(info & 0xFFF) << 24) | (uint64_t((info >> 16) & 0x1) << 16) | pitch;
    has_target = true;
  }
  if (!has_target || !pitch) {
    return true;  // writes nothing visible
  }
  const bool shadows_target = pitch >= 1600 && keys[4] && !keys[0] && !keys[1] && !keys[2] && !keys[3];

  // --- Depth bias (GetPreferredFacePolygonOffset and command_processor.cpp's scale, as the Vulkan backend)
  const uint32_t offset = r[gr::XE_GPU_REG_VGT_INDX_OFFSET] & 0xFFFFFF;
  const bool restart = supports_restart && ((mode_sc >> 21) & 0x1);
  float scale_bias = 0.0f, offset_bias = 0.0f;
  if (type >= 4) {
    if (((mode_sc >> 11) & 0x1) && !(mode_sc & 0x1)) {
      scale_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_SCALE]);
      offset_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_OFFSET]);
    }
    if (((mode_sc >> 12) & 0x1) && !((mode_sc >> 1) & 0x1) && scale_bias == 0.0f && offset_bias == 0.0f) {
      scale_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_BACK_SCALE]);
      offset_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_BACK_OFFSET]);
    }
  } else if ((mode_sc >> 13) & 0x1) {
    scale_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_SCALE]);
    offset_bias = Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_OFFSET]);
  }
  float bias[2] = {offset_bias * (((r[gr::XE_GPU_REG_RB_DEPTH_INFO] >> 16) & 0x1)
                                                ? float(uint32_t(1) << 24)
                                                : float((uint32_t(1) << 24) - 1)),
                    scale_bias * (1.0f / 16.0f)};
  // A depth-only target as wide as a shadow map: what bias the game draws it with, once per width (to check).
  const bool only_z = keys[4] && !keys[0] && !keys[1] && !keys[2] && !keys[3];
  if (only_z && type >= 4 && pitch >= 512 && biases_seen_.insert(pitch).second) {
    REXLOG_INFO("[deko3d] depth only, width {}: PA_SU_SC_MODE_CNTL {:08X}, front bias {} / {}, back {} / {}",
                pitch, mode_sc, Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_SCALE]),
                Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_FRONT_OFFSET]),
                Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_BACK_SCALE]),
                Float(r[gr::XE_GPU_REG_PA_ITS_POLY_OFFSET_BACK_OFFSET]));
  }
  const bool shadows_bias =
      shadows_target || (only_z && pitch >= uint32_t(REXCVAR_GET(nfsmw_dk_shadows_bias_pitch)));
  if (shadows_bias && type >= 4 && bias[0] == 0.0f && bias[1] == 0.0f) {
    bias[0] = float(REXCVAR_GET(nfsmw_native_shadows_bias_constant)) * 1000.0f;
    bias[1] = float(REXCVAR_GET(nfsmw_native_shadows_bias_pending)) * 0.1f;
  }
  const bool with_bias = bias[0] != 0.0f || bias[1] != 0.0f;

  // --- Vertex range and indices
  uint32_t vmin = UINT32_MAX;
  uint32_t vmax = 0;
  bool with_indices = false;
  bool indices_16 = false;
  uint32_t n_indices = 0;
  // The indices are either in the geometry store already (indices_store, with their range), or converted straight
  // into the ring at the upload below, in one pass: here only their range is read (the vertex ranges and the upload
  // space depend on it, and the ring slot may still change before the upload).
  const uint8_t* indices_data = nullptr;
  xenos::Endian indices_order = xenos::Endian::kNone;
  uint32_t restart_index = 0;
  deko::GeometryStore::Result indices_store{};
  if (src == uint32_t(xenos::SourceSelect::kDMA)) {
    const uint32_t size = r[gr::XE_GPU_REG_VGT_DMA_SIZE];
    const auto order = static_cast<xenos::Endian>(size >> 30);
    const uint32_t bytes = indices32 ? 4 : 2;
    const uint32_t base = r[gr::XE_GPU_REG_VGT_DMA_BASE] & ~(bytes - 1);
    if (count > (size & 0xFFFFFF) || uint64_t(base & 0x1FFFFFFF) + uint64_t(count) * bytes > kMemoryPhysical) {
      return Reject(7, "indices outside their buffer");
    }
    const uint8_t* data = memory_->TranslatePhysical(base & 0x1FFFFFFF);
    indices_data = data;
    indices_order = order;
    restart_index = r[gr::XE_GPU_REG_VGT_MULTI_PRIM_IB_RESET_INDX] & 0xFFFFFF;
    // The usual case: 16 bits without restart or offset, uploaded as 16 bits. The rest as 32 bits.
    indices_16 = !indices32 && !restart && !offset &&
                    (order == xenos::Endian::k8in16 || order == xenos::Endian::kNone);
    const bool rotate = order == xenos::Endian::k8in16;
    if (geometry_.active()) {
      // Everything the conversion depends on (bit 63: indices; the vertex modes are the byte order alone).
      const uint64_t mode = (uint64_t(1) << 63) | uint64_t(indices32) | (uint64_t(order) << 1) |
                            (uint64_t(restart) << 3) | (uint64_t(offset) << 4) |
                            (uint64_t(restart ? restart_index : 0) << 28);
      indices_store = geometry_.Find(
          data, count * bytes, mode, count * (indices_16 ? 2u : 4u),
          [&](uint8_t* target, uint32_t& min, uint32_t& max) {
            if (indices_16) {
              Indices16<true>(data, count, reinterpret_cast<uint16_t*>(target), rotate, min, max);
            } else {
              Indices32<true>(data, count, indices32, order, restart, restart_index, offset,
                                reinterpret_cast<uint32_t*>(target), min, max);
            }
          });
    }
    if (indices_store.gpu) {
      vmin = indices_store.vmin;
      vmax = indices_store.vmax;
    } else if (indices_16) {
      Indices16<false>(data, count, nullptr, rotate, vmin, vmax);
    } else {
      Indices32<false>(data, count, indices32, order, restart, restart_index, offset, nullptr, vmin,
                         vmax);
    }
    if (vmin > vmax) {
      return true;  // resets only
    }
    with_indices = true;
    n_indices = count;
  } else {
    vmin = offset;
    vmax = offset + count - 1;
  }
  if (vmax - vmin >= kMaxVerticesPerDraw) {
    return Reject(8, "vertex range too large");
  }
  const uint32_t vertices = vmax - vmin + 1;

  // Bytes of each vertex binding in guest memory.
  struct Source {
    const uint8_t* data;
    xenos::Endian order;
    uint32_t bytes;
  };
  std::array<Source, 16> sources{};
  uint32_t bytes_vertices = 0;
  for (size_t b = 0; b < entry->links.size(); ++b) {
    const VertexInputDk::Link& link = entry->links[b];
    const uint32_t d0 = r[kRegFetch + link.slot * 2];
    const uint32_t d1 = r[kRegFetch + link.slot * 2 + 1];
    if ((d0 & 0x3) != uint32_t(xenos::FetchConstantType::kVertex)) {
      return Reject(10, "invalid vertex fetch constant");
    }
    const uint64_t address = uint64_t(d0 & 0x1FFFFFFC);
    const uint64_t available = uint64_t((d1 >> 2) & 0xFFFFFF) * 4;
    const uint64_t start = uint64_t(vmin) * link.stride;
    uint64_t needed = uint64_t(vertices) * link.stride;
    if (start + needed > available) {
      Warn(11, "vertices past the end of their buffer: cropped");
      needed = available > start ? (available - start) / link.stride * link.stride : 0;
    }
    if (!needed || address + start + needed > kMemoryPhysical) {
      return Reject(12, "vertices outside memory");
    }
    sources[b] = {memory_->TranslatePhysical(uint32_t(address + start)), static_cast<xenos::Endian>(d1 & 0x3),
                   uint32_t(needed)};
    if (dumping_ && b == 0) {
      // The first vertex's first 8 words (as stored, big-endian), to check what a draw's vertices hold.
      const uint8_t* v = memory_->TranslatePhysical(uint32_t(address + start));
      std::string words;
      for (uint32_t i = 0; i < 8 && i * 4 < needed; ++i) {
        words += fmt::format(" {:02X}{:02X}{:02X}{:02X}", v[i * 4], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]);
      }
      for (uint32_t k = 1; k < 4 && (k + 1) * link.stride <= needed; ++k) {
        const uint8_t* w = v + k * link.stride;
        words += " |";
        for (uint32_t i = 0; i < 8 && (i + 1) * 4 <= link.stride; ++i) {
          words += fmt::format(" {:02X}{:02X}{:02X}{:02X}", w[i * 4], w[i * 4 + 1], w[i * 4 + 2], w[i * 4 + 3]);
        }
      }
      for (uint32_t l = 0; l < 16; ++l) {
        if (entry->remaps[l] != kRemapIdentity) {
          words += fmt::format(" remap{}={:03X}", l, entry->remaps[l]);
        }
      }
      for (uint32_t l = 0; l < entry->n_attributes; ++l) {
        const DkVtxAttribState& a = entry->attributes[l];
        words += fmt::format(" a{}={}/{}/{}/{}", l, a.bufferId, a.offset, uint32_t(a.size), uint32_t(a.type));
      }
      REXLOG_INFO("[deko3d] dump vertices: slot {} stride {} endian {} at {:08X}:{}", link.slot, link.stride, d1 & 0x3,
                  uint32_t(address + start), words);
      // Small draws: every vertex and index (as stored), to rebuild them on the PC.
      static FILE* all_file = std::getenv("DAO_DUMP_ALL_FILE") ? std::fopen("sdmc:/switch/dao/userdata/dump_all.txt", "w") : nullptr;
      if (all_file ? needed <= 65536 && n_indices <= 16384 : needed <= 512 && (!with_indices || n_indices <= 128)) {
        std::string all;
        for (uint32_t i = 0; i * 4 < needed; ++i) {
          all += fmt::format("{:02X}{:02X}{:02X}{:02X} ", v[i * 4], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]);
        }
        if (with_indices) {
          const uint32_t bytes_index = indices_16 || !indices32 ? 2 : 4;
          all += "| vmin " + std::to_string(vmin) + " indices";
          for (uint32_t i = 0; i < n_indices * bytes_index; ++i) {
            all += fmt::format("{}{:02X}", i % bytes_index ? "" : " ", indices_data[i]);
          }
        }
        if (all_file) {
          std::fprintf(all_file, "VS %016llX stride %u prim %u %s\n", static_cast<unsigned long long>(p.vs->hash),
                       link.stride, r[0x21FC] & 0x3F, all.c_str());
          std::fflush(all_file);
        } else {
          REXLOG_INFO("[deko3d] dump all: {}", all);
        }
      }
    }
    bytes_vertices += (uint32_t(needed) + 15) & ~15u;
  }

  if (p.vs->hash == kD3dClearVs && !entry->links.empty()) {
    const uint32_t msaa = (r[gr::XE_GPU_REG_RB_SURFACE_INFO] >> 16) & 0x3;
    const uint32_t stride = entry->links[0].stride, count = sources[0].bytes / stride;
    D3dClearAlias(keys, msaa, sources[0].data, stride, count);
    D3dClearOverlaps(keys, masks, msaa, control_depth, r[gr::XE_GPU_REG_RB_STENCILREFMASK], sources[0].data, stride,
                     count);
  } else {
    d3d_color_clear_.valid = false;
    d3d_clear_color_base_ = UINT32_MAX;
  }

  cut_stage(0);
  // --- Textures and samplers (they may move on to the next work slot: before anything this draw records)
  EnsureWork();
  // nfsmw_native_shadow_min: the texture with the cars, which is sampled paired with the world's (0 = none).
  const uint32_t dir_cars = ps ? CarsShadowAddress() : 0;
  bool shadow_min_draw = false;
  uint32_t shared[kWordsShared] = {};
  std::array<DkResHandle, 32> textures{};
  uint32_t n_textures = 0;
  uint32_t tex0_width = 0, tex0_height = 0, tex0_format = 0, tex0_sampler = 0;  // for the GPU profile
  // The previous draw's answer, when this one has the same pixel shader and the same fetch words for its samplers
  // and nothing about textures changed since (same work, same texture generation, every answer still valid, no
  // read of the cars' shadow texture, whose reads feed the shadow minimum's guard).
  bool textures_reused = false;
  if (ps && textures_previous_.ps == ps && textures_previous_.work == work_ &&
      textures_previous_.generation == textures_generation_ && frame_ <= textures_previous_.valid_until &&
      !textures_previous_.due_cars && textures_previous_.dir_cars == dir_cars) {
    bool equal = true;
    for (const ShaderSampler& sampler : ps->samplers) {
      if (sampler.reg < 16 &&
          std::memcmp(textures_previous_.fetch.data() + sampler.reg * 6, r + kRegFetch + uint32_t(sampler.reg) * 6,
                      sizeof(uint32_t) * 6) != 0) {
        equal = false;
        break;
      }
    }
    if (equal) {
      textures = textures_previous_.textures;
      n_textures = textures_previous_.n_textures;
      std::memcpy(shared + kWordInvSize, textures_previous_.inverse.data(), sizeof(textures_previous_.inverse));
      tex0_width = textures_previous_.tex0[0];
      tex0_height = textures_previous_.tex0[1];
      tex0_format = textures_previous_.tex0[2];
      tex0_sampler = textures_previous_.tex0[3];
      textures_reused = true;
      ++textures_reused_;
    }
  }
  uint64_t valid_min = UINT64_MAX;
  bool due_cars = false;
  if (ps && !textures_reused) {
    const uint32_t ps_textures_shadow = Info(*ps).textures_shadow;
    for (const ShaderSampler& sampler : ps->samplers) {
      if (sampler.reg >= 16) {
        continue;
      }
      const uint32_t* fetch = r + kRegFetch + uint32_t(sampler.reg) * 6;
      CacheFetch& cache = cache_fetch_[FetchKey(fetch) & (cache_fetch_.size() - 1)];
      if (!(frame_ <= cache.valid_until && cache.generation == textures_generation_ &&
            std::memcmp(cache.fetch.data(), fetch, sizeof(cache.fetch)) == 0)) {
        bool point = false;
        uint32_t width = 0, height = 0;
        uint64_t valid_until = frame_;
        prepare_every_frame_ = ps->hash == 0xE39170F0C6E39CE8ull;  // sf_text.psh: Scaleform's glyph cache
        const uint32_t slot = PrepareTexture(fetch, sampler.type, width, height, point, valid_until);
        cache.valid_until = valid_until;
        cache.sampler = Sampler(fetch, point);
        cache.sampler_shadow = point ? Sampler(fetch, true, true) : 0u;
        cache.slot = slot;
        cache.width = width;
        cache.height = height;
        cache.frame = frame_;
        cache.generation = textures_generation_;
        std::memcpy(cache.fetch.data(), fetch, sizeof(cache.fetch));
      }
      valid_min = std::min(valid_min, cache.valid_until);
      const uint32_t sampler_slot =
          ((ps_textures_shadow & (1u << sampler.reg)) && cache.sampler_shadow) ? cache.sampler_shadow : cache.sampler;
      const DkResHandle h = dkMakeTextureHandle(cache.slot, sampler_slot);
      if (!tex0_width) {
        tex0_width = cache.width;
        tex0_height = cache.height;
        tex0_format = fetch[1] & 0x3F;
        tex0_sampler = cache.sampler;
      }
      textures[sampler.reg] = h;
      n_textures = std::max<uint32_t>(n_textures, sampler.reg + 1u);
      // tfetch2DShadowMin's pair (binding 16 + R): the world's shadow map when the texture with the cars holds the
      // cars only, the texture itself otherwise (the minimum with itself is the same texel).
      const bool able = ps->shadow_min && sampler.map_shadows &&
                         ((fetch[5] >> 9) & 0x3) == uint32_t(xenos::DataDimension::k2DOrStacked);
      DkResHandle pair_h = h;
      if (dir_cars && (fetch[0] & 0x3) == uint32_t(xenos::FetchConstantType::kTexture) &&
          (((fetch[1] >> 12) << 12) & 0x1FFFFFFF) == dir_cars) {
        due_cars = true;
        // Every read of it is reported, also from shaders that cannot take the minimum: that is the guard.
        if (const ImageDk* pair = CarsShadowPartner(able, ps->number); pair && able) {
          pair_h = dkMakeTextureHandle(View(*pair, (fetch[3] >> 1) & 0xFFF, kSwizzlePairShadow), cache.sampler);
          shadow_min_draw = true;
        }
      }
      if (able) {
        textures[16 + sampler.reg] = pair_h;
        n_textures = std::max<uint32_t>(n_textures, 16u + sampler.reg + 1u);
      }
      const float inv[2] = {cache.width ? 1.0f / float(cache.width) : 0.0f,
                            cache.height ? 1.0f / float(cache.height) : 0.0f};
      std::memcpy(shared + kWordInvSize + sampler.reg * 2, inv, sizeof(inv));
    }
    textures_previous_.ps = ps;
    textures_previous_.work = work_;
    textures_previous_.generation = textures_generation_;
    textures_previous_.valid_until = valid_min;
    textures_previous_.due_cars = due_cars || shadow_min_draw;
    textures_previous_.dir_cars = dir_cars;
    std::memcpy(textures_previous_.fetch.data(), r + kRegFetch, sizeof(uint32_t) * 96);
    textures_previous_.textures = textures;
    textures_previous_.n_textures = n_textures;
    std::memcpy(textures_previous_.inverse.data(), shared + kWordInvSize, sizeof(textures_previous_.inverse));
    textures_previous_.tex0 = {tex0_width, tex0_height, tex0_format, tex0_sampler};
  }

  cut_stage(1);
  // --- Upload space for everything this draw needs from here on, all in one slot
  const uint32_t bytes_indices =
      with_indices && !indices_store.gpu ? (indices_16 ? n_indices * 2 : n_indices * 4) : 0;
  const uint32_t bytes_vs = std::min<uint32_t>(p.vs->constants_bytes, kRegsConstants * 4);
  const uint32_t bytes_ps = ps ? std::min<uint32_t>(ps->constants_bytes, kRegsConstants * 4) : 0;
  const uint32_t needed = bytes_vertices + bytes_indices + 16 + 3 * DK_UNIFORM_BUF_ALIGNMENT +
                              std::max(bytes_vs, kUboBytesVs) + std::max(bytes_ps, kUboBytesPs) + kUboBytesShared;
  const uint32_t slice = core_.config().mb_upload << 20;
  if (needed > slice) {
    return Reject(13, "draw larger than the upload ring");
  }
  if (core_.FreeUpload() < needed) {
    ChangeSlot();
  }

  // --- Render targets
  if (lazy_depth_.pending && keys[4]) {
    const bool writes_z = ((control_depth >> 1) & 0x1) && ((control_depth >> 2) & 0x1);
    const bool writes_s = (control_depth & 0x1) &&
                          ((((control_depth >> 11) & 0x7) != 0) || (((control_depth >> 14) & 0x7) != 0) ||
                           (((control_depth >> 17) & 0x7) != 0));
    if (writes_z || writes_s) {
      ImageDk* zt = DepthTarget(uint32_t(keys[4] >> 24) & 0xFFF, uint32_t(keys[4] >> 16) & 0x1, pitch);
      if (zt == lazy_depth_.depth) {
        if (lazy_depth_must_copy_) {
          MaterializeLazyDepth();
        } else {
          lazy_depth_stale_ = lazy_depth_.base;
          lazy_depth_.pending = false;
          ++textures_generation_;
        }
      }
    }
  }
  if (!g_.pass_valid || std::memcmp(g_.pass, keys, sizeof(keys)) != 0) {
    bool overwrite_color0 = false;
    const bool z_always_or_off =
        !keys[4] || (!(control_depth & 0x1) && (!(control_depth & 0x2) || ((control_depth >> 4) & 0x7) == 7));
    if (keys[0] && !keys[1] && !keys[2] && !keys[3] && z_always_or_off &&
        ((ps && ps->fullscreen_overwrite) || p.vs->fullscreen_clear_vs ||
         (p.vs->hash == kD3dClearVs && !with_indices && count == 3 && pitch == 640)) &&
        (masks & 0xF) == 0xF && !((r[gr::XE_GPU_REG_RB_COLORCONTROL] >> 3) & 0x1)) {
      const uint32_t m0 = r[kBlend[0]] & 0x1FFF1FFF;
      const bool color_direct = (m0 & 0x1F) == 1 && ((m0 >> 8) & 0x1F) == 0 && ((m0 >> 5) & 0x7) == 0;
      const bool alpha_direct =
          ((m0 >> 16) & 0x1F) == 1 && ((m0 >> 24) & 0x1F) == 0 && ((m0 >> 21) & 0x7) == 0;
      overwrite_color0 = color_direct && alpha_direct;
    }
    if (!BeginPass(keys, pitch, (r[gr::XE_GPU_REG_RB_SURFACE_INFO] >> 16) & 0x3, overwrite_color0)) {
      return false;
    }
  }
  DkCmdBuf cmd = core_.commands();

  // --- Framing (cached while framing_generation and the pass do not change)
  const uint32_t vte = r[gr::XE_GPU_REG_PA_CL_VTE_CNTL];
  float viewport[6];
  float ndc[4];
  DkScissor scissor;
  uint32_t empty;
  if (framing_generation_ == p.framing_generation && framing_pass_series_ == g_.pass_series) {
    std::memcpy(viewport, framing_viewport_, sizeof(viewport));
    std::memcpy(ndc, framing_ndc_, sizeof(ndc));
    scissor = framing_scissor_;
    empty = framing_empty_;
  } else {
    empty = ComputeFraming(r, vte, without_crop, mode_sc, viewport, ndc, scissor);
    std::memcpy(framing_viewport_, viewport, sizeof(viewport));
    std::memcpy(framing_ndc_, ndc, sizeof(ndc));
    framing_scissor_ = scissor;
    framing_empty_ = empty;
    framing_generation_ = p.framing_generation;
    framing_pass_series_ = g_.pass_series;
  }
  if (empty) {
    return true;  // empty viewport or scissor
  }
  // The useful area of the bound targets: nothing is drawn below the scissor. If this draw reaches rows the last
  // clear of a target left as they were, they are cleared first (nfsmw_dk_erase_area_useful).
  {
    const uint32_t until = scissor.y + scissor.height;
    for (uint32_t i = 0, index = 0; i < 4; ++i) {
      if (ImageDk* image = images_pass_[i]) {
        FullBand(*image, until, true, index++);
      }
    }
    if (images_pass_[4]) {
      FullBand(*images_pass_[4], until, true, 0);
    }
  }

  // --- Specialization and shared constants
  uint32_t specialization = entry->specialization;
  static const bool inv_size = REXCVAR_GET(nfsmw_native_inv_size_tex);
  const bool pcf_cheap = REXCVAR_GET(nfsmw_native_pcf_cheap);  // read each time: the game can switch it (ds2 safe mode)
  if (inv_size) {
    specialization |= kSpecInvSizeTex;
  }
  if (pcf_cheap) {
    specialization |= kSpecPcfCheap;
  }
  if (shadow_min_draw) {
    specialization |= kSpecShadowMin;
  }
  // nfsmw_native_shadow_min: a draw of the shadow map's car pass must leave in depth exactly the minimum of what was
  // there and of its fragments (no stencil and, if it writes Z, a NEVER, LESS or LEQUAL test).
  if (cars_shadow_pass_) {
    const uint32_t control_z = keys[4] ? control_depth : 0;
    const bool writes_z = ((control_z >> 1) & 0x1) && ((control_z >> 2) & 0x1);
    const uint32_t function_z = (control_z >> 4) & 0x7;
    CarsShadowDraw(!(control_z & 0x1) && (!writes_z || function_z == 0 || function_z == 1 || function_z == 3),
                         control_z);
  }
  const uint32_t control_color = r[gr::XE_GPU_REG_RB_COLORCONTROL];
  float alpha_threshold = 0.0f;
  uint32_t function_alpha = 7;  // always
  if (ps && ((control_color >> 3) & 0x1) && (control_color & 0x7) != 7) {
    alpha_threshold = Float(r[gr::XE_GPU_REG_RB_ALPHA_REF]);
    function_alpha = control_color & 0x7;
    specialization |= 0x2 | ((function_alpha & 0x7u) << kSpecFunctionAlphaOffset);
  }
  // nfsmw_native_without_blur: the race's final composite without its radial blur (the Vulkan path's
  // composition_without_blur; its texture side only feeds the lazy depth copies, which this backend has not).
  // The game classifies its own passes (sky, bright pass, composite); a game with no effects classifies none.
  const rex::x360::PassKind kind = ps ? hooks_.Classify(*ps) : rex::x360::PassKind{};
  if (kind.without_blur) {
    specialization |= kSpecWithoutBlur;
  }
  uint32_t variant_ps = kind.variant | (without_output0 ? kVariantWithoutOutput0 : 0);
  // nfsmw_native_z_early, the Vulkan path's rule: a pixel shader that can discard (alpha test or its own kill)
  // makes the GPU shade before testing depth, which only matters if the draw writes depth or stencil. When it only
  // tests depth, testing first is exact and hidden fragments are not shaded. Not for the bright pass and the
  // composite (full-screen, no depth). Game occlusion queries are not measured by this backend, so there is no
  // count to protect.
  if (ps && keys[4] && masks && REXCVAR_GET(nfsmw_native_z_early)) {
    const bool test_z = (control_depth >> 1) & 0x1;
    const bool writes_z = test_z && ((control_depth >> 2) & 0x1);
    const bool stencil = control_depth & 0x1;
    const bool ps_writes_z = ps->outputs & 0x10;
    const bool late = (specialization & 0x2) || ps->discards || ps_writes_z;
    if (test_z && late && !writes_z && !ps_writes_z && !stencil && !kind.screen_full_without_z) {
      variant_ps |= kVariantZEarly;
      ++draws_z_early_;
    }
  }
  shared[64] = (r[kRegBools] & 0xFFFF) | ((r[kRegBools + 4] & 0xFFFF) << 16);
  shared[65] = 0;  // g_SwappedTexcoords
  if (!(r[gr::XE_GPU_REG_PA_ITS_VTX_CNTL] & 0x1)) {  // PixelCenter::kD3DZero
    const float half[2] = {1.0f / viewport[2], -1.0f / std::abs(viewport[3])};
    std::memcpy(&shared[66], half, sizeof(half));
  }
  std::memcpy(&shared[68], &alpha_threshold, sizeof(alpha_threshold));
  shared[69] = function_alpha;
  std::memcpy(&shared[70], ndc, sizeof(ndc));
  std::copy(entry->remaps.begin(), entry->remaps.end(), shared + 74);
  // g_IndexBase (byte 488): the first vertex index of the draw. The draw starts its vertex buffers at vmin (base
  // vertex -vmin for indices; the index offset for auto-indexed draws), so SV_VertexID counts from it, and the vertex
  // shaders that read the Xenos vertex index (r0.x: Dead Space 2's particles) add it back.
  shared[122] = vmin;

  // --- The deferred sky (nfsmw_native_sky_deferred; the Vulkan path's criteria, explained there). The dome is the
  // sky's pixel shader, opaque, testing depth without writing it, no stencil, 480 indices, the first draw of the
  // scene's pass. It may be moved past a draw that is opaque and writes depth (the depth test then discards the sky
  // exactly where that draw painted); the first draw that is not, a pass change or a copy emits it first.
  bool opaque_in_all = true;
  for (uint32_t i = 0; i < 4 && opaque_in_all; ++i) {
    const uint32_t mask_i = (masks >> (i * 4)) & 0xF;
    if (!mask_i) {
      continue;
    }
    const uint32_t m = r[kBlend[i]];
    const bool color_direct = (m & 0x1F) == 1 && ((m >> 8) & 0x1F) == 0 && ((m >> 5) & 0x7) == 0;
    const bool alpha_direct = ((m >> 16) & 0x1F) == 1 && ((m >> 24) & 0x1F) == 0 && ((m >> 21) & 0x7) == 0;
    if (((mask_i & 0x7) && !color_direct) || ((mask_i & 0x8) && !alpha_direct)) {
      opaque_in_all = false;
    }
  }
  const bool test_z_draw = (control_depth >> 1) & 0x1;
  const bool writes_z_draw = test_z_draw && ((control_depth >> 2) & 0x1) && keys[4];
  bool is_sky = false;
  if (kind.sky && masks) {
    const bool is_dome = TargetCategory(pitch, keys) == kGpuScene && opaque_in_all && test_z_draw &&
                            !writes_z_draw && !(control_depth & 0x1) && !(ps->outputs & 0x10) &&
                            with_indices && n_indices == kIndicesDomeSky && draws_in_pass_ == 0;
    if (is_dome && ++sky_guard_in_frame_ > 1 && sky_guard_ != kSkyDiscarded) {
      sky_guard_ = kSkyDiscarded;
      REXLOG_WARN("[deko3d] sky: the guard sees {} domes in the SAME frame; nothing is deferred this session",
                  sky_guard_in_frame_);
    }
    const bool defer_sky = REXCVAR_GET(nfsmw_native_sky_deferred);  // read each time: the game can switch it (ds2 safe mode)
    is_sky = defer_sky && is_dome && sky_guard_ == kSkyDeferring;
  }
  if (sky_pending_ && (is_sky || !(opaque_in_all && writes_z_draw))) {
    EmitPendingSky();  // before this draw binds anything
  }
  Before3D();  // a transfer recorded since the pass began (a cubemap's faces) is finished first

  // --- Shaders
  const DkShader* vs = Shader(*p.vs, specialization, ps ? Info(*ps).interpolators : 0u, 0, &entry->remaps);
  const DkShader* fs = ps ? Shader(*ps, specialization, 0, variant_ps) : (fs_empty_valid_ ? &fs_empty_ : nullptr);
  if (!vs || !fs) {
    return Reject(60, "shader without DKSH");
  }
  core_.InvalidateCodeIfNeeded();  // code copied in the middle of a frame (rex/ui/deko3d/core.h)
  const DkShader* gs = rects ? &gs_rects_ : nullptr;
  if (vs != g_.vs || fs != g_.ps || gs != g_.gs) {
    // A stage in the mask with no shader in the list is unbound: the geometry shader only when it is given.
    const DkShader* shaders[3] = {vs, fs, gs};
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, gs ? 3 : 2);
    g_.vs = vs;
    g_.ps = fs;
    g_.gs = gs;
  }

  // --- Fixed state, each block only when it changes
  {
    DkRasterizerState rs = Zeros<DkRasterizerState>();
    dkRasterizerStateDefaults(&rs);
    const bool front = mode_sc & 0x1, back = (mode_sc >> 1) & 0x1;
    rs.cullMode = front && back ? DkFace_FrontAndBack : front ? DkFace_Front : back ? DkFace_Back : DkFace_None;
    // Only polygons are culled (Xenia's IsPrimitivePolygonal): points and lines have no back face, and rectangle
    // lists are drawn whatever their winding (Dragon Age's xenonreload redraws the scene with one).
    const bool polygonal = !rects && primitive != DkPrimitive_Points && primitive != DkPrimitive_Lines &&
                           primitive != DkPrimitive_LineStrip;
    if (!polygonal) rs.cullMode = DkFace_None;
    // PA_ITS_SC_MODE_CNTL.face: 1 = clockwise is the front. deko3d decides the facing in framebuffer coordinates
    // (row 0 at the top) like Vulkan, and the window positions are the same with a flipped viewport.
    rs.frontFace = (mode_sc & 0x4) ? DkFrontFace_CW : DkFrontFace_CCW;
    rs.provokingVertex = DkProvokingVertex_First;  // the Vulkan path's
    rs.depthBiasEnableMask = with_bias ? DkPolygonFlag_All : 0;
    if (!g_.valid || !Equal(rs, g_.raster)) {
      dkCmdBufBindRasterizerState(cmd, &rs);
      g_.raster = rs;
    }
  }
  // For the GPU profile's repeat test: a draw that blends nothing and writes no depth or stencil gives the same
  // image if it is drawn twice.
  bool repeatable = true;
  {
    DkColorState cs = Zeros<DkColorState>();
    dkColorStateDefaults(&cs);
    DkColorWriteState cw = Zeros<DkColorWriteState>();
    cw.masks = 0;
    std::array<DkBlendState, 4> blends{};
    uint32_t n_colors = 0;
    for (uint32_t i = 0; i < 4; ++i) {
      if (!keys[i]) {
        continue;
      }
      const uint32_t m = r[kBlend[i]] & 0x1FFF1FFF;
      const uint32_t mask = (masks >> (i * 4)) & 0xF;
      const uint32_t src_c = m & 0x1F, op = (m >> 5) & 0x7, target_c = (m >> 8) & 0x1F;
      const uint32_t src_a = (m >> 16) & 0x1F, op_a = (m >> 21) & 0x7, target_a = (m >> 24) & 0x1F;
      // Blending only where it changes a written channel (the Vulkan backend's criterion).
      const bool color_direct = src_c == 1 && target_c == 0 && op == 0;
      const bool alpha_direct = src_a == 1 && target_a == 0 && op_a == 0;
      const bool blend = ((mask & 0x7) && !color_direct) || ((mask & 0x8) && !alpha_direct);
      dkColorStateSetBlendEnable(&cs, n_colors, blend);
      dkColorWriteStateSetMask(&cw, n_colors, mask);
      DkBlendState& b = blends[n_colors];
      b = Zeros<DkBlendState>();
      if (blend) {
        b.colorBlendOp = Operation(op);
        b.srcColorBlendFactor = Factor(src_c);
        b.dstColorBlendFactor = Factor(target_c);
        b.alphaBlendOp = Operation(op_a);
        b.srcAlphaBlendFactor = Factor(src_a);
        b.dstAlphaBlendFactor = Factor(target_a);
      }
      ++n_colors;
    }
    repeatable = cs.blendEnableMask == 0;
    if (!g_.valid || !Equal(cs, g_.color)) {
      dkCmdBufBindColorState(cmd, &cs);
      g_.color = cs;
    }
    if (!g_.valid || !Equal(cw, g_.masks)) {
      dkCmdBufBindColorWriteState(cmd, &cw);
      g_.masks = cw;
    }
    for (uint32_t i = 0; i < n_colors; ++i) {
      if ((cs.blendEnableMask >> i) & 0x1) {
        if (!g_.valid || !Equal(blends[i], g_.blends[i])) {
          dkCmdBufBindBlendState(cmd, i, &blends[i]);
          g_.blends[i] = blends[i];
        }
      }
    }
  }
  {
    DkDepthStencilState ds = Zeros<DkDepthStencilState>();
    ds.depthCompareOp = DkCompareOp_Always;
    ds.stencilFrontFailOp = ds.stencilFrontPassOp = ds.stencilFrontDepthFailOp = DkStencilOp_Keep;
    ds.stencilBackFailOp = ds.stencilBackPassOp = ds.stencilBackDepthFailOp = DkStencilOp_Keep;
    ds.stencilFrontCompareOp = ds.stencilBackCompareOp = DkCompareOp_Always;
    if (keys[4]) {
      const uint32_t d = control_depth;
      ds.depthTestEnable = (d >> 1) & 0x1;
      ds.depthWriteEnable = ((d >> 1) & 0x1) && ((d >> 2) & 0x1);
      ds.depthCompareOp = DkCompareOp(((d >> 4) & 0x7) + 1);  // the Xenos functions in deko3d's order, from 1
      ds.stencilTestEnable = d & 0x1;
      repeatable = repeatable && !ds.depthWriteEnable && !ds.stencilTestEnable;
      ds.stencilFrontFailOp = DkStencilOp(((d >> 11) & 0x7) + 1);
      ds.stencilFrontPassOp = DkStencilOp(((d >> 14) & 0x7) + 1);
      ds.stencilFrontDepthFailOp = DkStencilOp(((d >> 17) & 0x7) + 1);
      ds.stencilFrontCompareOp = DkCompareOp(((d >> 8) & 0x7) + 1);
      if ((d >> 7) & 0x1) {
        ds.stencilBackCompareOp = DkCompareOp(((d >> 20) & 0x7) + 1);
        ds.stencilBackFailOp = DkStencilOp(((d >> 23) & 0x7) + 1);
        ds.stencilBackPassOp = DkStencilOp(((d >> 26) & 0x7) + 1);
        ds.stencilBackDepthFailOp = DkStencilOp(((d >> 29) & 0x7) + 1);
      } else {
        ds.stencilBackCompareOp = ds.stencilFrontCompareOp;
        ds.stencilBackFailOp = ds.stencilFrontFailOp;
        ds.stencilBackPassOp = ds.stencilFrontPassOp;
        ds.stencilBackDepthFailOp = ds.stencilFrontDepthFailOp;
      }
      const uint32_t front = r[gr::XE_GPU_REG_RB_STENCILREFMASK];
      const uint32_t back = ((d >> 7) & 0x1) ? r[gr::XE_GPU_REG_RB_STENCILREFMASK_BF] : front;
      if (ds.stencilTestEnable && (!g_.valid || front != g_.stencil[0] || back != g_.stencil[1])) {
        // ref in bits 0-7, compare mask in 8-15, write mask in 16-23
        dkCmdBufSetStencil(cmd, DkFace_Front, uint8_t(front >> 16), uint8_t(front), uint8_t(front >> 8));
        dkCmdBufSetStencil(cmd, DkFace_Back, uint8_t(back >> 16), uint8_t(back), uint8_t(back >> 8));
        g_.stencil[0] = front;
        g_.stencil[1] = back;
      }
    }
    if (!g_.valid || !Equal(ds, g_.depth)) {
      dkCmdBufBindDepthStencilState(cmd, &ds);
      g_.depth = ds;
    }
  }
  {
    const float blend_constant[4] = {Float(r[gr::XE_GPU_REG_RB_BLEND_RED]),
                                       Float(r[gr::XE_GPU_REG_RB_BLEND_GREEN]),
                                       Float(r[gr::XE_GPU_REG_RB_BLEND_BLUE]),
                                       Float(r[gr::XE_GPU_REG_RB_BLEND_ALPHA])};
    if (!g_.valid || std::memcmp(blend_constant, g_.blend_constant, sizeof(blend_constant)) != 0) {
      dkCmdBufSetBlendConst(cmd, blend_constant[0], blend_constant[1], blend_constant[2], blend_constant[3]);
      std::memcpy(g_.blend_constant, blend_constant, sizeof(blend_constant));
    }
    // No clamp, as Mesa programs it (HowToDeko3d.md, section 6, item 8); deko3d doubles the units like nvc0.
    if (with_bias && (!g_.valid || std::memcmp(bias, g_.bias, sizeof(bias)) != 0)) {
      dkCmdBufSetDepthBias(cmd, bias[0], 0.0f, bias[1]);
      std::memcpy(g_.bias, bias, sizeof(bias));
    }
    if (!g_.valid || restart != g_.restart) {
      dkCmdBufSetPrimitiveRestart(cmd, restart, 0xFFFFFFFFu);
      g_.restart = restart;
    }
  }
  {
    // A negative height (a flipped target) is a positive one with the clip-space y negated: deko3d computes the
    // viewport rectangle unsigned (HowToDeko3d.md, section 6, item 2).
    const bool flipped = viewport[3] < 0.0f;
    float vp[6];
    std::memcpy(vp, viewport, sizeof(vp));
    if (flipped) {
      vp[1] = viewport[1] + viewport[3];
      vp[3] = -viewport[3];
    }
    if (!g_.valid || std::memcmp(vp, g_.viewport, sizeof(vp)) != 0) {
      const DkViewport v = {vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]};
      dkCmdBufSetViewports(cmd, 0, &v, 1);
      std::memcpy(g_.viewport, vp, sizeof(vp));
    }
    if (!g_.valid || flipped != g_.flipped) {
      const DkViewportSwizzle sw = {DkSwizzle_PositiveX, flipped ? DkSwizzle_NegativeY : DkSwizzle_PositiveY,
                                    DkSwizzle_PositiveZ, DkSwizzle_PositiveW};
      dkCmdBufSetViewportSwizzles(cmd, 0, &sw, 1);
      g_.flipped = flipped;
    }
    if (!g_.valid || !Equal(scissor, g_.scissor)) {
      dkCmdBufSetScissors(cmd, 0, &scissor, 1);
      g_.scissor = scissor;
    }
  }
  if (!g_.valid || entry != g_.entry) {
    dkCmdBufBindVtxAttribState(cmd, entry->attributes.data(), entry->n_attributes);
    dkCmdBufBindVtxBufferState(cmd, entry->state_buffers.data(), uint32_t(entry->links.size()));
    g_.entry = entry;
  }
  if (n_textures && (!g_.valid || n_textures > g_.n_textures ||
                     std::memcmp(textures.data(), g_.textures.data(), n_textures * sizeof(DkResHandle)) != 0)) {
    dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, textures.data(), n_textures);
    std::copy(textures.begin(), textures.begin() + n_textures, g_.textures.begin());
    g_.n_textures = std::max(g_.n_textures, n_textures);
  }
  g_.valid = true;

  // --- Uploads: vertices, indices and constants (the space was checked above: this slot)
  cut_stage(2);
  std::array<DkBufExtents, 16> buffers{};
  for (size_t b = 0; b < entry->links.size(); ++b) {
    const Source& source = sources[b];
    // Kept from an earlier frame with the same content (or kept now, the second time it is seen unchanged).
    if (geometry_.active()) {
      const deko::GeometryStore::Result in_store = geometry_.Find(
          source.data, source.bytes, uint64_t(source.order), source.bytes, [&](uint8_t* target, uint32_t&, uint32_t&) {
            CopyVertices(CopyWork{source.data, target, source.bytes / 4, source.order});
          });
      if (in_store.gpu) {
        geometry_.Use(in_store.entry, work_);
        buffers[b] = {in_store.gpu, source.bytes};
        continue;
      }
    }
    // The same guest range in the same order already copied in this work slot: bound again, not copied.
    const uint64_t address = uint64_t(reinterpret_cast<uintptr_t>(source.data));
    uint64_t already = 0;
    if (dedupe_.Find(address, source.bytes, uint32_t(source.order), already)) {
      buffers[b] = {DkGpuAddr(already), source.bytes};
      continue;
    }
    const deko::Upload s = core_.Reserve(source.bytes, 16);
    if (!s) {
      return Reject(13, "no room in the upload ring");
    }
    CopyVertices(CopyWork{source.data, s.cpu, source.bytes / 4, source.order});
    dedupe_.Note(address, source.bytes, uint32_t(source.order), uint64_t(s.gpu));
    buffers[b] = {s.gpu, source.bytes};
  }
  // One call per buffer. deko3d 0.5.0's dkCmdBufBindVtxBuffers reserves 5 words per buffer and writes 6: with n
  // buffers near the end of a command memory piece, up to n - 1 words land in the next piece, the next command
  // overwrites them and the GPU reads that command's header as data (the console's GPU method error of 2026-10-09,
  // HowToDeko3d.md, section 6, item 17). With one buffer, the 5 reserved words leave room for the sixth.
  for (size_t b = 0; b < entry->links.size(); ++b) {
    dkCmdBufBindVtxBuffers(cmd, uint32_t(b), &buffers[b], 1);
  }
  // The fetches the shader does itself (VertexInputDk::manual): each buffer whole, as a storage buffer (its
  // words in host order, as the vertex buffers), and the descriptors in uniform buffer 3 of the vertex stage.
  if (!entry->manual.empty()) {
    for (size_t b = 0; b < entry->slots_manual.size(); ++b) {
      const uint32_t d0 = r[kRegFetch + entry->slots_manual[b] * 2];
      const uint32_t d1 = r[kRegFetch + entry->slots_manual[b] * 2 + 1];
      const uint64_t address = uint64_t(d0 & 0x1FFFFFFC);
      const uint32_t bytes = ((d1 >> 2) & 0xFFFFFF) * 4;
      if ((d0 & 0x3) != uint32_t(xenos::FetchConstantType::kVertex) || !bytes || bytes > (8u << 20) ||
          address + bytes > kMemoryPhysical) {
        return Reject(27, "vertex buffer read by the shader invalid or too large");
      }
      const deko::Upload s = core_.Reserve(bytes, 16);
      if (!s) {
        return Reject(13, "no room in the upload ring");
      }
      CopyVertices(CopyWork{memory_->TranslatePhysical(uint32_t(address)), s.cpu, bytes / 4,
                                  static_cast<xenos::Endian>(d1 & 0x3)});
      dkCmdBufBindStorageBuffer(cmd, DkStage_Vertex, uint32_t(b), s.gpu, bytes);
    }
    const deko::Upload descriptors = core_.Reserve(256, DK_UNIFORM_BUF_ALIGNMENT);
    if (!descriptors) {
      return Reject(13, "no room in the upload ring");
    }
    std::array<uint32_t, 64> v{};
    for (const VertexInputDk::Manual& m : entry->manual) {
      if (m.k >= 16) {
        continue;
      }
      uint32_t b = 0;
      while (entry->slots_manual[b] != m.slot) {
        ++b;
      }
      v[m.k * 4 + 0] = b | (m.format << 8) | (uint32_t(m.with_sign) << 16) | (uint32_t(m.integer) << 17);
      v[m.k * 4 + 1] = m.offset;
      v[m.k * 4 + 2] = m.stride;
      v[m.k * 4 + 3] = m.remap;
    }
    std::memcpy(descriptors.cpu, v.data(), sizeof(v));
    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 3, descriptors.gpu, 256);
  }
  cut_stage(3);
  DkGpuAddr dir_indices = 0;
  if (with_indices) {
    if (indices_store.gpu) {
      geometry_.Use(indices_store.entry, work_);
      dir_indices = indices_store.gpu;
    } else {
      const deko::Upload s = core_.Reserve(bytes_indices, 16);
      if (!s) {
        return Reject(13, "no room in the upload ring");
      }
      uint32_t min, max;
      if (indices_16) {
        Indices16<true>(indices_data, n_indices, reinterpret_cast<uint16_t*>(s.cpu),
                          indices_order == xenos::Endian::k8in16, min, max);
      } else {
        Indices32<true>(indices_data, n_indices, indices32, indices_order, restart, restart_index, offset,
                          reinterpret_cast<uint32_t*>(s.cpu), min, max);
      }
      dir_indices = s.gpu;
    }
    dkCmdBufBindIdxBuffer(cmd, indices_16 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32, dir_indices);
  }
  cut_stage(4);
  const bool per_differences = REXCVAR_GET(nfsmw_dk_constants_per_differences);  // read each time: the game can switch it (ds2 safe mode)
  if (per_differences && !is_sky) {
    constexpr uint32_t kBlockShared = 512;  // dkCmdBufPushConstants wants the block size in 256-byte steps
    if (blocks_work_ != work_) {
      // A new work: the blocks start as the registers are now (the GPU has not started this work: CPU writes).
      const deko::Upload v = core_.Reserve(kUboBytesVs, DK_UNIFORM_BUF_ALIGNMENT);
      const deko::Upload f = core_.Reserve(kUboBytesPs, DK_UNIFORM_BUF_ALIGNMENT);
      const deko::Upload c = core_.Reserve(kBlockShared, DK_UNIFORM_BUF_ALIGNMENT);
      if (!v || !f || !c) {
        return Reject(13, "no room in the upload ring");
      }
      std::memcpy(v.cpu, r + kRegConstantsVs, kUboBytesVs);
      std::memcpy(shadow_vs_.data(), r + kRegConstantsVs, kUboBytesVs);
      std::memcpy(f.cpu, r + kRegConstantsPs, kUboBytesPs);
      std::memcpy(shadow_ps_.data(), r + kRegConstantsPs, kUboBytesPs);
      std::memcpy(c.cpu, shared, sizeof(shared));
      std::memcpy(shadow_shared_.data(), shared, sizeof(shared));
      vs_block_ = v.gpu;
      ps_block_ = f.gpu;
      shared_block_ = c.gpu;
      blocks_work_ = work_;
      block_vs_generation_ = p.vs_constants_generation;
      block_ps_generation_ = p.ps_constants_generation;
      block_vs_covered_ = kUboBytesVs;
      block_ps_covered_ = kUboBytesPs;
    } else {
      // What changed since what was pushed, within what this draw's shaders read.
      if (block_vs_generation_ != p.vs_constants_generation) {
        block_vs_generation_ = p.vs_constants_generation;
        block_vs_covered_ = 0;
      }
      if (bytes_vs > block_vs_covered_) {
        regs_pushed_ += PushDifferences(cmd, vs_block_, kUboBytesVs, r + kRegConstantsVs,
                                                   shadow_vs_.data(), block_vs_covered_, bytes_vs, pushes_);
        block_vs_covered_ = bytes_vs;
      }
      if (ps) {
        if (block_ps_generation_ != p.ps_constants_generation) {
          block_ps_generation_ = p.ps_constants_generation;
          block_ps_covered_ = 0;
        }
        if (bytes_ps > block_ps_covered_) {
          regs_pushed_ += PushDifferences(cmd, ps_block_, kUboBytesPs, r + kRegConstantsPs,
                                                     shadow_ps_.data(), block_ps_covered_, bytes_ps, pushes_);
          block_ps_covered_ = bytes_ps;
        }
      }
      regs_pushed_ += PushDifferences(cmd, shared_block_, kBlockShared, shared,
                                                 shadow_shared_.data(), 0, sizeof(shared), pushes_);
    }
    if (vs_block_ != g_.ubo[0]) {
      dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0, vs_block_, kUboBytesVs);
      g_.ubo[0] = vs_block_;
    }
    if (ps && ps_block_ != g_.ubo[1]) {
      dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 1, ps_block_, kUboBytesPs);
      g_.ubo[1] = ps_block_;
    }
    if (shared_block_ != g_.ubo[2]) {
      dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 2, shared_block_, kBlockShared);
      dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 2, shared_block_, kBlockShared);
      g_.ubo[2] = shared_block_;
    }
  } else {
  // Only the registers each shader reads (ShaderEntry::constants_bytes); the copy is reused while their
  // generation and the slot are the same and it covers what this shader needs. The deferred sky always gets its own
  // copies (they stay as they are until it is replayed).
  if (constants_work_ != work_ || is_sky) {
    constants_work_ = work_;
    constants_vs_generation_ = constants_ps_generation_ = UINT64_MAX;
  }
  if (constants_vs_generation_ != p.vs_constants_generation || bytes_vs > constants_vs_bytes_) {
    const deko::Upload s = core_.Reserve(std::max(bytes_vs, kUboBytesVs), DK_UNIFORM_BUF_ALIGNMENT);
    if (!s) {
      return Reject(13, "no room in the upload ring");
    }
    std::memcpy(s.cpu, r + kRegConstantsVs, bytes_vs);
    constants_vs_gpu_ = s.gpu;
    constants_vs_generation_ = p.vs_constants_generation;
    constants_vs_bytes_ = bytes_vs;
  }
  if (ps && (constants_ps_generation_ != p.ps_constants_generation || bytes_ps > constants_ps_bytes_)) {
    const deko::Upload s = core_.Reserve(std::max(bytes_ps, kUboBytesPs), DK_UNIFORM_BUF_ALIGNMENT);
    if (!s) {
      return Reject(13, "no room in the upload ring");
    }
    std::memcpy(s.cpu, r + kRegConstantsPs, bytes_ps);
    constants_ps_gpu_ = s.gpu;
    constants_ps_generation_ = p.ps_constants_generation;
    constants_ps_bytes_ = bytes_ps;
  }
  if (shared_work_ != work_ || is_sky ||
      std::memcmp(shared, shared_previous_, sizeof(shared)) != 0) {
    const deko::Upload s = core_.Reserve(kUboBytesShared, DK_UNIFORM_BUF_ALIGNMENT);
    if (!s) {
      return Reject(13, "no room in the upload ring");
    }
    std::memcpy(s.cpu, shared, sizeof(shared));
    std::memcpy(shared_previous_, shared, sizeof(shared));
    shared_gpu_ = s.gpu;
    shared_work_ = work_;
  }
  if (constants_vs_gpu_ != g_.ubo[0]) {
    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0, constants_vs_gpu_, kUboBytesVs);
    g_.ubo[0] = constants_vs_gpu_;
  }
  if (ps && constants_ps_gpu_ != g_.ubo[1]) {
    dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 1, constants_ps_gpu_, kUboBytesPs);
    g_.ubo[1] = constants_ps_gpu_;
  }
  if (shared_gpu_ != g_.ubo[2]) {
    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 2, shared_gpu_, kUboBytesShared);
    dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 2, shared_gpu_, kUboBytesShared);
    g_.ubo[2] = shared_gpu_;
  }
  }

  // --- The draw
  if (is_sky) {
    // Deferred: its state is what g_ holds now; its buffers stay in this slot's ring until the work is submitted, and
    // the work is not closed with it pending (CloseWork emits it).
    sky_.state = g_;
    sky_.buffers = buffers;
    sky_.n_buffers = uint32_t(entry->links.size());
    sky_.with_indices = with_indices;
    sky_.indices_16 = indices_16;
    sky_.indices = dir_indices;
    sky_.primitive = primitive;
    sky_.n_indices = n_indices;
    sky_.vmin = vmin;
    sky_.count = count;
    sky_pending_ = true;
    ++sky_deferred_;
  } else {
    // A profiled frame (nfsmw_dk_profile_gpu_s): a timestamp before and after the draw, 32 bytes per draw.
    const bool mark = profiling_ && profile_marks_.size() < kMarksProfile;
    // The repeat test: the first draw of a pass, when drawing it again changes nothing, is drawn and timed twice. A
    // second time much faster than the first means the first paid for something else (a flush, a wait), not for
    // its pixels.
    const bool repeat = mark && repeatable && draws_in_pass_ == 0 && profile_marks_.size() + 5 < kMarksProfile;
    // nfsmw_dk_profile_variants: a full-screen textured draw of that kind is also drawn, before its real second copy
    // (the last one decides the image), with sampler 0 (bilinear, clamped, base level) on every texture (2), with the
    // empty 1x1 textures (3), and writing only target 0 (4): which part of its cost is the sampling, the texture
    // reads or the outputs.
    const uint32_t elements = with_indices ? n_indices : count;
    const bool variants = repeat && n_textures && elements <= 6 && REXCVAR_GET(nfsmw_dk_profile_variants);
    uint32_t times[5] = {0, 1};
    uint32_t n_times = repeat ? 2 : 1;
    if (variants) {
      n_times = 0;
      times[n_times++] = 0;
      times[n_times++] = 2;
      times[n_times++] = 3;
      if (masks & 0xFFF0) {
        times[n_times++] = 4;
      }
      times[n_times++] = 1;
    }
    // nfsmw_dk_profile_barrier: the first draw of each pass (and every copy of the tests) is timed after the GPU has
    // finished everything before it, so no earlier work (a copy, a clear, a wait) is counted as the draw's.
    const bool barrier = mark && (draws_in_pass_ == 0) && REXCVAR_GET(nfsmw_dk_profile_barrier);
    if (dumping_) {
      REXLOG_INFO("[deko3d] dump draw recorded: {} elements, targets {:016X} {:016X} depth {:016X}, viewport {:.0f},{:.0f} "
                  "{:.0f}x{:.0f} z {:.2f}-{:.2f}, scissor {},{} {}x{}, color control {:08X}, {} textures",
                  elements, keys[0], keys[1], keys[4], viewport[0], viewport[1], viewport[2], viewport[3], viewport[4],
                  viewport[5], scissor.x, scissor.y, scissor.width, scissor.height,
                  r[gr::XE_GPU_REG_RB_COLORCONTROL], n_textures);
    }
    for (uint32_t k = 0; k < n_times; ++k) {
      const uint32_t time = times[k];
      const DkGpuAddr mark_time = profile_gpu_ + DkGpuAddr(profile_marks_.size()) * 32;
      if (time == 2 || time == 3) {
        std::array<DkResHandle, 32> other = textures;
        for (uint32_t t = 0; t < n_textures; ++t) {
          other[t] = time == 2 ? (other[t] & 0xFFFFF) : dkMakeTextureHandle(0, 0);
        }
        if (time == 3 && ps) {
          for (const ShaderSampler& sampler : ps->samplers) {
            if (sampler.reg < 16) {
              other[sampler.reg] = dkMakeTextureHandle(Empty(sampler.type), 0);
            }
          }
        }
        dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, other.data(), n_textures);
      } else if (time == 4) {
        DkColorWriteState only0 = g_.masks;
        dkColorWriteStateSetMask(&only0, 1, 0);
        dkColorWriteStateSetMask(&only0, 2, 0);
        dkColorWriteStateSetMask(&only0, 3, 0);
        dkCmdBufBindColorWriteState(cmd, &only0);
      }
      if (mark) {
        if (barrier) {
          dkCmdBufBarrier(cmd, DkBarrier_Full, 0);
        }
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, mark_time);
      }
      if (primitive == DkPrimitive_Points) {
        // PA_ITS_POINT_SIZE: half height (bits 0-15) and half width (16-31) in 12.4 fixed point.
        const uint32_t size = r[gr::XE_GPU_REG_PA_ITS_POINT_SIZE];
        const float side = float(std::max(size & 0xFFFF, size >> 16)) * (2.0f / 16.0f);
        dkCmdBufSetPointSize(cmd, side > 0.0f ? side : 1.0f);
      }
      if (with_indices) {
        dkCmdBufDrawIndexed(cmd, primitive, n_indices, 1, 0, -int32_t(vmin), 0);
      } else {
        dkCmdBufDraw(cmd, primitive, count, 1, 0, 0);
      }
      if (mark) {
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, mark_time + 16);
        profile_marks_.push_back({vs, fs, g_.pass_series, pass_category_, g_.pass_width, g_.pass_height, keys[0],
                                  keys[4], elements, std::abs(viewport[2]), std::abs(viewport[3]), scissor.width,
                                  scissor.height, masks, control_depth, tex0_width, tex0_height, tex0_format,
                                  tex0_sampler, n_textures, time});
        profile_work_ = work_;
      }
      if (time == 2 || time == 3) {
        dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, textures.data(), n_textures);
      } else if (time == 4) {
        dkCmdBufBindColorWriteState(cmd, &g_.masks);
      }
    }
    // The first variant draw of a shader: its pixel constants 0-16 once (the downsample's tap offsets).
    if (variants && ps && constants_registered_.insert(fs).second) {
      std::string c;
      for (uint32_t i = 0; i < 17; ++i) {
        float v[4];
        std::memcpy(v, r + kRegConstantsPs + i * 4, sizeof(v));
        c += fmt::format(" c{}=({:.5g},{:.5g},{:.5g},{:.5g})", i, v[0], v[1], v[2], v[3]);
      }
      REXLOG_INFO("[deko3d] GPU profile: constants of PS n{} in its first variant test:{}", ps->number, c);
    }
    ++draws_in_pass_;
  }
  ++drawn_;
  for (ImageDk* t : images_pass_) if (t) t->drawn_at = drawn_;
  cut_stage(5);
  ns_recording_ += deko::NowNs() - start_ns - (core_.NsWaitingForFence() - wait_start_ns);
  return true;
}

}  // namespace rex::x360
