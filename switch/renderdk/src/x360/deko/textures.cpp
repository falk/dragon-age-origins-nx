// nfsmw - deko3d renderer: the game's textures, samplers and image descriptors. See nfsmw_dk_render.h.
//
// The texture cache is the Vulkan backend's (nfsmw_native_draws.cpp, PrepareTexture), with the same keys, mip
// rules, untiling and check intervals: a texture's guest bytes are fingerprinted, and only untiled and uploaded
// when the fingerprint changes; textures that do not change are checked less and less often, down to once every
// 32-39 frames. What deko3d removes: an image is a layout over the image heap (no allocation, no bind thread), and
// the upload is a copy recorded in the slot's pre-list.
//
// Not yet: the sampled re-check of stable textures, the per-frame check budget and the fingerprint thread (P4), and
// cubemaps made of resolved faces (P3).

#include <rex/cvar.h>
#include <cstdlib>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>

#include <xxhash.h>

#include <algorithm>
#include <cstring>

#include <rex/x360/deko/render.h>
#include <rex/x360/xenos.h>

REXCVAR_DEFINE_BOOL(nfsmw_native_mipmaps, true, "NFSMW",
                    "Native renderer: uploads the mip levels the game brings (as on the Xbox 360). false: only "
                    "the base level, as before build 136")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_native_anisotropic, 0, "NFSMW",
                     "Native renderer (25/09, build 179): anisotropic filtering of the world textures "
                     "(linear samplers with mips). 0 = like the Xbox 360 (trilinear, blurry at an angle and in the distance); "
                     "2, 4, 8 or 16 = sharper at an angle, a bit more GPU")
    .range(0, 16)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_native_textures_mb_max, 512, "NFSMW",
                     "Native renderer: MB of the texture cache before dropping the ones unused for "
                     "120 frames (down to 75 %)")
    .range(64, 2048);
REXCVAR_DEFINE_BOOL(nfsmw_dk_cube_face0, false, "NFSMW",
                    "deko3d: a cube that a shader reads as a 2D texture gives its first face, as on the Xenos. false = "
                    "an empty texture, as before (Dead Space 2: suspected of darkening the final fight)");
REXCVAR_DEFINE_BOOL(nfsmw_dk_depth_in_bytes, true, "NFSMW",
                    "deko3d: a depth copy read as 8_8_8_8 color gives the bytes of its word (stencil in "
                    "X), as on the Xenos (Dead Space 2: the mask of the ghost necromorphs). false = the "
                    "depth in all channels, as before");
// The Vulkan path's texture checks, same names and defaults (nfsmw_native_draws.cpp is not in the deko3d build).
REXCVAR_DEFINE_INT32(nfsmw_native_hashes_sampling, 8, "NFSMW",
                     "Native renderer: STABLE textures are rechecked with the hash of a sample (first and "
                     "last 4 KB block and 1 of every 8, base and mips) instead of all their bytes; if the sample "
                     "changes, the full path is taken. N = 1 of every N rechecks of each texture is still "
                     "full, and the first 3000 do both hashes: with a single disagreement it turns itself off. "
                     "0 = always the full hash")
    .range(0, 64);
REXCVAR_DEFINE_INT32(nfsmw_native_hashes_kb_frame, 6144, "NFSMW",
                     "Native renderer: KB of guest memory the checks of stable textures "
                     "may read in a frame; those that don't fit wait 1-2 frames (8 times in a row at "
                     "most). Spreads out the checks that fell in the same frame. 0 = no limit");

namespace rex::x360 {
namespace {

namespace xenos = rex::graphics::xenos;

constexpr uint16_t kSwizzleRRRR = 0;
constexpr uint16_t kSwizzleRGGG = (1 << 3) | (1 << 6) | (1 << 9);
constexpr uint16_t kSwizzleRGBA = (1 << 3) | (2 << 6) | (3 << 9);
constexpr uint16_t kSwizzleBGRA = 2 | (1 << 3) | (0 << 6) | (3 << 9);
constexpr uint64_t kFramesWithoutUsageForDrop = 120;
constexpr uint32_t kDescriptorsReserved = 8;  // 0-2 empty textures, the rest free for the renderer

// The sampler's type in the constant table (D3DXPARAMETER_TYPE): what the translator declared the texture as.
bool VolumeType(uint16_t type) { return type == 8 || type == 13; }  // Texture3D, Sampler3D
bool CubeType(uint16_t type) { return type == 9 || type == 14; }     // TextureCube, SamplerCube

uint32_t Log2Bytes(uint32_t bytes) { return bytes >= 16 ? 4 : bytes >= 8 ? 3 : bytes >= 4 ? 2 : bytes >= 2 ? 1 : 0; }

// The fetch constant's swizzle through the channels the host format has (GuestToHostSwizzle; MapeoComponents in
// the Vulkan backend). DkImageSwizzle is VkComponentSwizzle minus one.
void Swizzle(uint32_t swizzle_guest, uint16_t swizzle_host, DkImageSwizzle output[4]) {
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t value = (swizzle_guest >> (i * 3)) & 0x7;
    if (value <= 3) {
      output[i] = DkImageSwizzle(DkImageSwizzle_Red + ((swizzle_host >> (value * 3)) & 0x7));
    } else if (value == 4) {
      output[i] = DkImageSwizzle_Zero;
    } else {
      output[i] = DkImageSwizzle_One;
    }
  }
}

// From rexglue-sdk-nx 678f3ff (BSD-3-Clause), with the k_4_4_4_4 case of Format and of the upload.
// k_4_4_4_4 to RGBA8: each 16-bit texel (in host order) holds R in bits 0-3, G 4-7, B 8-11, A 12-15, the layout both
// of Xenia's load shaders imply (the Vulkan one rotates it to B4G4R4A4, the D3D12 one swaps red and blue for DXGI's).
void ExpandRgba4(const uint8_t* source, size_t texels, uint8_t* rgba) {
  for (size_t i = 0; i < texels; ++i) {
    uint16_t v;
    std::memcpy(&v, source + i * 2, 2);
    for (uint32_t c = 0; c < 4; ++c) {
      rgba[i * 4 + c] = uint8_t(((v >> (c * 4)) & 0xF) * 17);
    }
  }
}

// The original untiling, block by block (when the block is not a power of two bytes, which no format here has).
void ReadLevelUsualTiling(const uint8_t* source, uint32_t pitch_blocks, uint32_t log2, uint32_t bytes, uint32_t ox,
                               uint32_t oy, uint32_t bx, uint32_t by, uint32_t bx_host, uint8_t* target) {
  for (uint32_t y = 0; y < by; ++y) {
    for (uint32_t x = 0; x < bx; ++x) {
      const int32_t offset = OffsetTiling2D(int32_t(ox + x), int32_t(oy + y), pitch_blocks, log2);
      std::memcpy(target + (size_t(y) * bx_host + x) * bytes, source + offset, bytes);
    }
  }
}

// The view format for a fetch constant's TextureSign (bits 2-9 of its first word, two per component), or None to keep
// the image's. All four components signed: the Snorm form. Red, green and blue gamma (alpha gamma or unsigned): the
// sRGB form (the Xbox 360's piecewise curve, approximated by sRGB). Anything else: None (read unsigned).
DkImageFormat SignedViewFormat(DkImageFormat format, uint32_t signs) {
  if (signs == 0x55) {  // 1, 1, 1, 1
    switch (format) {
      case DkImageFormat_R8_Unorm: return DkImageFormat_R8_Snorm;
      case DkImageFormat_RG8_Unorm: return DkImageFormat_RG8_Snorm;
      case DkImageFormat_RGBA8_Unorm: return DkImageFormat_RGBA8_Snorm;
      case DkImageFormat_R16_Unorm: return DkImageFormat_R16_Snorm;
      case DkImageFormat_RG16_Unorm: return DkImageFormat_RG16_Snorm;
      case DkImageFormat_RGBA16_Unorm: return DkImageFormat_RGBA16_Snorm;
      case DkImageFormat_R_BC4_Unorm: return DkImageFormat_R_BC4_Snorm;
      case DkImageFormat_RG_BC5_Unorm: return DkImageFormat_RG_BC5_Snorm;
      default: return DkImageFormat_None;
    }
  }
  if ((signs & 0x3F) == 0x3F && ((signs >> 6) == 0 || (signs >> 6) == 3)) {
    switch (format) {
      case DkImageFormat_RGBA8_Unorm: return DkImageFormat_RGBA8_Unorm_sRGB;
      case DkImageFormat_RGBA_BC1: return DkImageFormat_RGBA_BC1_sRGB;
      case DkImageFormat_RGBA_BC2: return DkImageFormat_RGBA_BC2_sRGB;
      case DkImageFormat_RGBA_BC3: return DkImageFormat_RGBA_BC3_sRGB;
      default: return DkImageFormat_None;
    }
  }
  return DkImageFormat_None;
}

}  // namespace

// Same host formats as the Vulkan backend (FormatTexture), as deko3d formats.
bool RenderDk::Format(uint32_t format, FormatDk& f) {
  switch (format) {
    case 2:  // k_8
    case 8:  // k_8_A
      f = {DkImageFormat_R8_Unorm, 1, 1, 0, kSwizzleRRRR};
      return true;
    case 10:  // k_8_8
      f = {DkImageFormat_RG8_Unorm, 1, 2, 2, kSwizzleRGGG};
      return true;
    case 4:  // k_5_6_5 (red in the high bits, as the host's)
      f = {DkImageFormat_RGB565_Unorm, 1, 2, 2, kSwizzleRGBA};
      return true;
    case 6:   // k_8_8_8_8
    case 50:  // k_8_8_8_8_AS_16_16_16_16
      f = {DkImageFormat_RGBA8_Unorm, 1, 4, 4, kSwizzleRGBA};
      return true;
    case 15:  // k_4_4_4_4: no 16-bit host format is filterable everywhere; RGBA8 expanded (ExpandRgba4), as Xenia's
              // Vulkan path falls back to (kLoadShaderIndexRGBA4ToRGBA8)
      f = {DkImageFormat_RGBA8_Unorm, 1, 2, 2, kSwizzleRGBA, true};
      return true;
    case 7:   // k_2_10_10_10
    case 54:  // k_2_10_10_10_AS_16_16_16_16
      f = {DkImageFormat_RGB10A2_Unorm, 1, 4, 4, kSwizzleRGBA};
      return true;
    case 18:  // k_DXT1
    case 51:
      f = {DkImageFormat_RGBA_BC1, 4, 8, 2, kSwizzleRGBA};
      return true;
    case 19:  // k_DXT2_3
    case 52:
      f = {DkImageFormat_RGBA_BC2, 4, 16, 2, kSwizzleRGBA};
      return true;
    case 20:  // k_DXT4_5
    case 53:
      f = {DkImageFormat_RGBA_BC3, 4, 16, 2, kSwizzleRGBA};
      return true;
    case 49:  // k_DXN
      f = {DkImageFormat_RG_BC5_Unorm, 4, 16, 2, kSwizzleRGGG};
      return true;
    case 59:  // k_DXT5A
      f = {DkImageFormat_R_BC4_Unorm, 4, 8, 2, kSwizzleRRRR};
      return true;
    case 24:  // k_16
      f = {DkImageFormat_R16_Unorm, 1, 2, 2, kSwizzleRRRR};
      return true;
    case 25:  // k_16_16
      f = {DkImageFormat_RG16_Unorm, 1, 4, 2, kSwizzleRGGG};
      return true;
    case 26:  // k_16_16_16_16
      f = {DkImageFormat_RGBA16_Unorm, 1, 8, 2, kSwizzleRGBA};
      return true;
    case 30:  // k_16_FLOAT
      f = {DkImageFormat_R16_Float, 1, 2, 2, kSwizzleRRRR};
      return true;
    case 31:  // k_16_16_FLOAT
      f = {DkImageFormat_RG16_Float, 1, 4, 2, kSwizzleRGGG};
      return true;
    case 32:  // k_16_16_16_16_FLOAT
      f = {DkImageFormat_RGBA16_Float, 1, 8, 2, kSwizzleRGBA};
      return true;
    case 36:  // k_32_FLOAT
      f = {DkImageFormat_R32_Float, 1, 4, 4, kSwizzleRRRR};
      return true;
    case 37:  // k_32_32_FLOAT
      f = {DkImageFormat_RG32_Float, 1, 8, 4, kSwizzleRGGG};
      return true;
    case 38:  // k_32_32_32_32_FLOAT
      f = {DkImageFormat_RGBA32_Float, 1, 16, 4, kSwizzleRGBA};
      return true;
    default:
      return false;
  }
}

// ---- Descriptors

uint32_t RenderDk::ReserveImageDescriptor() {
  if (!descriptors_free_.empty()) {
    const uint32_t r = descriptors_free_.back();
    descriptors_free_.pop_back();
    return r;
  }
  if (next_descriptor_ < core_.config().descriptors_image) {
    return next_descriptor_++;
  }
  return 0;
}

void RenderDk::ReleaseDescriptors(uint64_t series) {
  const auto it = views_per_series_.find(series);
  if (it == views_per_series_.end()) {
    return;
  }
  auto& per_release = descriptors_per_release_[work_ % descriptors_per_release_.size()];
  for (uint64_t key : it->second) {
    if (const auto v = views_.find(key); v != views_.end()) {
      per_release.push_back(v->second);
      views_.erase(v);
    }
  }
  views_per_series_.erase(it);
}

void RenderDk::WriteImageDescriptor(uint32_t slot, const DkImageView& view) {
  EnsureWork();
  DkImageDescriptor d;
  dkImageDescriptorInitialize(&d, &view, false, false);
  // In the pre-list: ordered before every draw of this submission, never under a draw that reads it (a freed slot is
  // only reused after its fence).
  dkCmdBufPushData(core_.PreviousCommands(false), core_.ImageDescriptors() + DkGpuAddr(slot) * sizeof(d), &d,
                   sizeof(d));
}

uint32_t RenderDk::View(const ImageDk& image, uint32_t swizzle_guest, uint16_t swizzle_host,
                           DkImageFormat view_format, bool stencil) {
  const uint64_t key = (image.series << 24) ^ (uint64_t(swizzle_guest & 0xFFF) << 12) ^ swizzle_host ^
                         (uint64_t(view_format) << 56) ^ (uint64_t(stencil) << 55);
  if (const auto it = views_.find(key); it != views_.end()) {
    return it->second;
  }
  const uint32_t slot = ReserveImageDescriptor();
  if (!slot) {
    Warn(35, "image descriptor table full");
    return 0;
  }
  DkImageView v;
  dkImageViewDefaults(&v, &image.image);
  Swizzle(swizzle_guest, swizzle_host, v.swizzle);
  if (view_format != DkImageFormat_None) {
    v.format = view_format;
  }
  if (image.depth) {
    v.dsSource = stencil ? DkDsSource_Stencil : DkDsSource_Depth;
  }
  WriteImageDescriptor(slot, v);
  views_.emplace(key, slot);
  views_per_series_[image.series].push_back(key);
  return slot;
}

const ImageDk* RenderDk::SignedResolve(const ImageDk& resolved, uint32_t signs) {
  // Per host channel: the guest's X..W are R..A, or B, G, R, A with the red/blue swap of the resolve.
  int32_t modes[4] = {};
  bool some = false, as_signed = false;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t mode = (signs >> (2 * i)) & 0x3;
    if (mode != 1 && mode != 2) continue;
    const uint32_t h = resolved.swap_rb && (i == 0 || i == 2) ? 2 - i : i;
    modes[h] = int32_t(mode);
    some = true;
    as_signed |= mode == 1;
  }
  if (!some || (as_signed && resolved.format != DkImageFormat_RGBA8_Unorm)) {
    return nullptr;
  }
  if (converted_sign_.size() > 64) {  // resolves recreated at other sizes leave theirs behind
    for (auto& [key, c] : converted_sign_) {
      DestroyImage(c.image);
    }
    converted_sign_.clear();
  }
  ConvertedSign& c = converted_sign_[(resolved.series << 8) | (signs & 0xFF)];
  if (!c.image.alive) {
    if (!CreateImage(c.image, DkImageType_2D, DkImageFormat_RGBA16_Float, resolved.width, resolved.height, 1, 1,
                     DkImageFlags_UsageRender, "signed resolve")) {
      return nullptr;
    }
    REXLOG_INFO("[deko3d] resolve {}x{} read signed {:02X}: converted copy", resolved.width, resolved.height,
                signs);
  }
  if (c.version != resolved.version) {
    if (!Copy3D(resolved, 0, 0, resolved.width, resolved.height, c.image, 0, 0, modes)) {
      return nullptr;
    }
    ForgetState();  // the copy bound its own target and shaders; the draw binds its pass again
    c.version = resolved.version;
    ++c.image.version;
  }
  return &c.image;
}

const ImageDk* RenderDk::CroppedResolve(const ImageDk& resolved, uint32_t width, uint32_t height) {
  if (cropped_.size() > 64) {  // resolves recreated at other sizes leave theirs behind
    for (auto& [key, c] : cropped_) {
      DestroyImage(c.image);
    }
    cropped_.clear();
  }
  ConvertedSign& c = cropped_[(resolved.series << 28) | (uint64_t(width) << 14) | height];
  if (!c.image.alive) {
    // A depth one is copied on the 3D engine as depth (gl_FragDepth, Copy3D): no 2D engine use.
    const uint32_t flags =
        resolved.depth ? DkImageFlags_UsageRender : DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    if (!CreateImage(c.image, DkImageType_2D, resolved.format, width, height, 1, 1, flags, "cropped resolve")) {
      return nullptr;
    }
    REXLOG_INFO("[deko3d] resolve {}x{} read as {}x{}: copy of its corner", resolved.width, resolved.height, width,
                height);
  }
  c.image.swap_rb = resolved.swap_rb;
  if (c.version != resolved.version) {
    if (!Copy3D(resolved, 0, 0, width, height, c.image, 0, 0)) {
      return nullptr;
    }
    ForgetState();  // the copy bound its own target and shaders; the draw binds its pass again
    c.version = resolved.version;
    ++c.image.version;
  }
  return &c.image;
}

const ImageDk* RenderDk::StackedResolve(uint32_t base, const ImageDk& first, uint32_t height) {
  const uint32_t width = first.width, cut_height = first.height, cuts = height / cut_height;
  // A 32-bit depth resolve of width x cut_height texels: the next one starts right after it (tiled or not, the
  // macro tiles of 32 rows end with it when cut_height is a multiple of 32).
  const uint32_t bytes_cut = width * cut_height * 4;
  if (stacked_.size() > 16) {
    for (auto& [key, a] : stacked_) {
      DestroyImage(a.image);
    }
    stacked_.clear();
  }
  StackedDk& a = stacked_[(uint64_t(base) << 28) | (uint64_t(width) << 14) | height];
  if (!a.image.alive) {
    if (!CreateImage(a.image, DkImageType_2D, first.format, width, height, 1, 1, DkImageFlags_UsageRender,
                     "stacked resolves")) {
      return nullptr;
    }
    // Slices not resolved yet read as the far plane, as a new resolved texture does.
    a.image.clear_z = 1.0f;
    a.image.clear_stencil = 0;
    a.image.clear_pending = true;
    DoPendingClear(a.image);
    std::fill(std::begin(a.series), std::end(a.series), 0);
    REXLOG_INFO("[deko3d] depth resolves {}x{} at {:08X} read as {}x{}: {} stacked", width, cut_height,
                base, width, height, cuts);
  }
  bool copied = false;
  for (uint32_t k = 0; k < cuts; ++k) {
    const ImageDk* cut = k ? ResolvedTexture(base + k * bytes_cut, width, cut_height) : &first;
    if (!cut || !cut->depth || cut->width != width || cut->height != cut_height) {
      continue;
    }
    if (a.series[k] == cut->series && a.versions[k] == cut->version) {
      continue;
    }
    if (!Copy3D(*cut, 0, 0, width, cut_height, a.image, 0, k * cut_height)) {
      return nullptr;
    }
    a.series[k] = cut->series;
    a.versions[k] = cut->version;
    copied = true;
  }
  if (copied) {
    ForgetState();  // the copies bound their own target and shaders; the draw binds its pass again
    ++a.image.version;
  }
  return &a.image;
}

uint32_t RenderDk::Empty(uint16_t shader_type) const {
  return VolumeType(shader_type) ? 1 : CubeType(shader_type) ? 2 : 0;
}

bool RenderDk::CreateEmpty() {
  static constexpr DkImageType kTypes[3] = {DkImageType_2D, DkImageType_3D, DkImageType_Cubemap};
  for (uint32_t i = 0; i < 3; ++i) {
    ImageDk& v = empty_[i];
    if (!CreateImage(v, kTypes[i], DkImageFormat_RGBA8_Unorm, 1, 1, 1, 1, 0, "empty texture")) {
      return false;
    }
    const deko::Upload s = Reserve(4 * 6, 256);
    if (!s) {
      return false;
    }
    std::memset(s.cpu, 0, 4 * 6);
    DkImageView view;
    dkImageViewDefaults(&view, &v.image);
    const DkCopyBuf source = {s.gpu, 4, 4};
    const DkImageRect rect = {0, 0, 0, 1, 1, i == 2 ? 6u : 1u};
    dkCmdBufCopyBufferToImage(core_.PreviousCommands(), &source, &view, &rect, 0);
    WriteImageDescriptor(i, view);
  }
  // Sampler 0: bilinear, clamped (the output pass).
  DkSampler s;
  dkSamplerDefaults(&s);
  s.minFilter = s.magFilter = DkFilter_Linear;
  s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
  DkSamplerDescriptor d;
  dkSamplerDescriptorInitialize(&d, &s);
  dkCmdBufPushData(core_.PreviousCommands(false), core_.SamplerDescriptors(), &d, sizeof(d));
  next_descriptor_ = kDescriptorsReserved;
  return true;
}

// The sampler of a fetch constant, as the Vulkan backend builds it (SlotSampler), without its measurement tests.
// `point`: no filtering (depth textures). `shadow_compare`: hardware 2x2 bilinear depth-compare PCF (sampler2DShadow).
uint32_t RenderDk::Sampler(const uint32_t* f, bool point, bool shadow_compare) {
  const uint32_t field_filters = (f[3] >> 19) & 0xFFF;  // mag in 0-1, min in 2-3, mip in 4-5
  const uint32_t field_mips = (f[4] >> 2) & 0xFF;       // minimum in 0-3, maximum in 4-7
  const uint32_t field_bias = (f[4] >> 12) & 0x3FF;     // LOD bias, signed, 5 fractional bits
  const uint64_t key = ((f[0] >> 10) & 0x1FF) | (field_filters << 9) | (field_mips << 21) | ((f[5] & 0x3) << 29) |
                         (point ? 0x80000000u : 0u) | (uint64_t(field_bias) << 32) |
                         (shadow_compare ? (uint64_t(1) << 42) : 0ull);
  if (const auto it = samplers_.find(key); it != samplers_.end()) {
    return it->second;
  }
  if (next_sampler_ >= core_.config().descriptors_sampler) {
    Warn(37, "sampler table full");
    return 0;
  }
  // The Vulkan backend's address modes: the halfway clamps as edge clamps, the mirrored ones as mirror-to-edge.
  static constexpr DkWrapMode kModes[8] = {
      DkWrapMode_Repeat,      DkWrapMode_MirroredRepeat,    DkWrapMode_ClampToEdge,   DkWrapMode_MirrorClampToEdge,
      DkWrapMode_ClampToEdge, DkWrapMode_MirrorClampToEdge, DkWrapMode_ClampToBorder, DkWrapMode_MirrorClampToEdge};
  static const bool bilinear_mips = [] {
    const char* e = std::getenv("DAO_BILINEAR_MIPS");
    return !(e && e[0] == '0');
  }();
  DkSampler s;
  dkSamplerDefaults(&s);
  const uint32_t mip = (field_filters >> 4) & 0x3;
  if (shadow_compare) {
    s.magFilter = DkFilter_Linear;
    s.minFilter = DkFilter_Linear;
    s.mipFilter = DkMipFilter_Nearest;
    s.compareEnable = true;
    s.compareOp = DkCompareOp_Lequal;  // tex >= ref  <=>  ref <= tex
  } else {
    s.magFilter = ((f[3] >> 19) & 0x3) == 1 && !point ? DkFilter_Linear : DkFilter_Nearest;
    s.minFilter = ((f[3] >> 21) & 0x3) == 1 && !point ? DkFilter_Linear : DkFilter_Nearest;
    s.mipFilter = (mip == 1 && !point && !bilinear_mips) ? DkMipFilter_Linear : DkMipFilter_Nearest;
  }
  s.wrapMode[0] = kModes[(f[0] >> 10) & 0x7];
  s.wrapMode[1] = kModes[(f[0] >> 13) & 0x7];
  s.wrapMode[2] = kModes[(f[0] >> 16) & 0x7];
  s.lodClampMin = float(field_mips & 0xF);
  // With real mips, the fetch constant's maximum level limits too; a basemap filter stays on the base level.
  s.lodClampMax = mip == 2 ? s.lodClampMin + 0.25f : std::max(s.lodClampMin, float((f[4] >> 6) & 0xF));
  // The fetch constant's LOD bias (Xenia's sampler_info.cc), plus DAO_TEXTURE_LOD_BIAS=<levels> (default 0): textures
  // sampled that many mip levels smaller. The texture fetch cost of the scene's draws (up to 11 textures each) is
  // most of the GPU frame; daodroid (MIT) measured +1 as 50-55 -> 60 fps on a phone with no visible loss on its
  // small screen. A quality trade, so opt-in.
  static const float extra_bias = [] {
    const char* text = std::getenv("DAO_TEXTURE_LOD_BIAS");
    return text ? std::clamp(float(std::atof(text)), -4.0f, 4.0f) : 0.0f;
  }();
  s.lodBias = float(int32_t(field_bias << 22) >> 22) / 32.0f + (point ? 0.0f : extra_bias);
  if ((f[5] & 0x3) == 1) {  // opaque white; otherwise transparent black
    for (auto& c : s.borderColor) {
      c.value_f = 1.0f;
    }
  }
  static const uint32_t aniso = uint32_t(std::max(0, int32_t(REXCVAR_GET(nfsmw_native_anisotropic))));
  if (aniso > 1 && s.minFilter == DkFilter_Linear && s.mipFilter == DkMipFilter_Linear &&
      s.lodClampMax > s.lodClampMin) {
    s.maxAnisotropy = float(std::min(aniso, 16u));
  }
  const uint32_t slot = next_sampler_++;
  DkSamplerDescriptor d;
  dkSamplerDescriptorInitialize(&d, &s);
  EnsureWork();
  dkCmdBufPushData(core_.PreviousCommands(false), core_.SamplerDescriptors() + DkGpuAddr(slot) * sizeof(d), &d,
                   sizeof(d));
  samplers_.emplace(key, slot);
  return slot;
}

// ---- Untiling (the Vulkan backend's ReadLevel and ReadVolume, with the fast untiling always on: it was checked
// against the block-by-block one on the PC and the console)

bool RenderDk::ReadLevel(uint64_t address, bool tiling, uint32_t pitch_blocks, uint64_t row_bytes,
                         const FormatDk& tf, uint32_t ox, uint32_t oy, uint32_t bx, uint32_t by, uint32_t bx_host,
                         uint8_t* target) {
  if (!bx || !by) {
    return true;
  }
  const uint32_t log2 = Log2Bytes(tf.bytes);
  const uint64_t end =
      tiling ? uint64_t(std::max<int64_t>(OffsetTiling2D(int32_t((ox + bx + 31) & ~31u),
                                                                   int32_t((oy + by + 31) & ~31u), pitch_blocks, log2),
                                           0))
              : row_bytes * (oy + by - 1) + uint64_t(ox + bx) * tf.bytes;
  if (address + end > kMemoryPhysical) {
    return false;
  }
  const uint8_t* source = memory_->TranslatePhysical(uint32_t(address));
  if (!tiling) {
    for (uint32_t y = 0; y < by; ++y) {
      std::memcpy(target + size_t(y) * bx_host * tf.bytes,
                  source + uint64_t(oy + y) * row_bytes + uint64_t(ox) * tf.bytes, size_t(bx) * tf.bytes);
    }
    return true;
  }
  if (tf.bytes == (1u << log2)) {
    switch (log2) {
      case 0: UntileLevel<0>(source, pitch_blocks, ox, oy, bx, by, bx_host, target); break;
      case 1: UntileLevel<1>(source, pitch_blocks, ox, oy, bx, by, bx_host, target); break;
      case 2: UntileLevel<2>(source, pitch_blocks, ox, oy, bx, by, bx_host, target); break;
      case 3: UntileLevel<3>(source, pitch_blocks, ox, oy, bx, by, bx_host, target); break;
      default: UntileLevel<4>(source, pitch_blocks, ox, oy, bx, by, bx_host, target); break;
    }
    return true;
  }
  ReadLevelUsualTiling(source, pitch_blocks, log2, tf.bytes, ox, oy, bx, by, bx_host, target);
  return true;
}

// One texel or block, copied with a size the compiler knows (not a memcpy call per texel).
inline void CopyBlock(uint8_t* target, const uint8_t* source, uint32_t bytes) {
  switch (bytes) {
    case 1: *target = *source; break;
    case 2: std::memcpy(target, source, 2); break;
    case 4: std::memcpy(target, source, 4); break;
    case 8: std::memcpy(target, source, 8); break;
    case 16: std::memcpy(target, source, 16); break;
    default: std::memcpy(target, source, bytes); break;
  }
}

bool RenderDk::ReadVolume(const uint32_t* f, const FormatDk& tf, uint32_t blocks_x, uint32_t blocks_y,
                           uint32_t background, uint32_t blocks_x_host, uint32_t blocks_y_host, uint32_t pitch_blocks,
                           bool tiling, uint8_t* data) {
  const uint64_t address = uint64_t((f[1] >> 12) << 12) & 0x1FFFFFFF;
  const uint32_t log2 = Log2Bytes(tf.bytes);
  const uint64_t row = uint64_t((pitch_blocks + 31) & ~uint32_t(31)) * tf.bytes;
  const uint64_t cut = row * ((blocks_y + 31) & ~uint32_t(31));
  const uint64_t end =
      tiling ? uint64_t(std::max<int64_t>(OffsetTiling3D(int32_t((blocks_x + 31) & ~31u),
                                                                   int32_t((blocks_y + 31) & ~31u),
                                                                   int32_t((background + 3) & ~3u), pitch_blocks, blocks_y,
                                                                   log2),
                                           0))
              : cut * background;
  if (address + end > kMemoryPhysical) {
    return false;
  }
  const uint8_t* source = memory_->TranslatePhysical(uint32_t(address));
  const size_t bytes_cut = size_t(blocks_x_host) * blocks_y_host * tf.bytes;
  for (uint32_t z = 0; z < background; ++z) {
    for (uint32_t y = 0; y < blocks_y; ++y) {
      for (uint32_t x = 0; x < blocks_x; ++x) {
        const uint64_t offset =
            tiling ? uint64_t(OffsetTiling3D(int32_t(x), int32_t(y), int32_t(z), pitch_blocks, blocks_y, log2))
                    : z * cut + y * row + uint64_t(x) * tf.bytes;
        CopyBlock(data + bytes_cut * z + (size_t(y) * blocks_x_host + x) * tf.bytes, source + offset, tf.bytes);
      }
    }
  }
  return true;
}

// ---- The texture of a fetch constant

uint32_t RenderDk::PrepareTexture(const uint32_t* f, uint16_t shader_type, uint32_t& out_width, uint32_t& out_height,
                                   bool& point, uint64_t& valid_until) {
  out_width = 0;  // 0 = unknown (1/size is not written)
  out_height = 0;
  point = false;
  valid_until = frame_;
  if ((f[0] & 0x3) != uint32_t(xenos::FetchConstantType::kTexture)) {
    return Empty(shader_type);
  }
  const uint32_t dimension = (f[5] >> 9) & 0x3;
  bool cube = dimension == uint32_t(xenos::DataDimension::kCube);
  const bool volume = dimension == uint32_t(xenos::DataDimension::k3D);
  // DAO_DK_VOLUMES_EMPTY=1: every 3D texture replaced by the empty one (a hardware experiment: the effects that
  // sample volumes show a dot grid on the console and the GPU faults there, not under Ryubing).
  static const bool volumes_empty = [] {
    const char* e = std::getenv("DAO_DK_VOLUMES_EMPTY");
    return e && e[0] == '1';
  }();
  if (volume && volumes_empty) {
    Warn(40, "DAO_DK_VOLUMES_EMPTY: 3D textures replaced by the empty one");
    return Empty(shader_type);
  }
  // A cube read by a 2D fetch: on the Xenos that reads the first face (it starts at the base address with a 2D
  // texture's layout). Dead Space 2 does it; an empty texture made what it draws invisible. Base level only (the
  // faces' mips are laid out differently), and its own cache key.
  bool face0 = false;
  if (cube && !CubeType(shader_type) && !VolumeType(shader_type)) {
    cube = false;
    face0 = true;
    Warn(39, "cube read as 2D: its first face is used");
  }
  // The cube read as 2D gets the empty texture here unless nfsmw_dk_cube_face0 (this check gave it the empty one even
  // when it was meant to read the face, with the "1D" warning beside the cube one). Off by default: Dead Space 2's
  // additive glows read cubes that way, and their first face is the suspect for the dark final fight.
  if (dimension != uint32_t(xenos::DataDimension::k2DOrStacked) && !cube && !volume &&
      !(face0 && REXCVAR_GET(nfsmw_dk_cube_face0))) {
    Warn(30, "1D textures not supported yet: an empty one is used");
    return Empty(shader_type);
  }
  if (VolumeType(shader_type) != volume || CubeType(shader_type) != cube) {
    Warn(29, "the texture's dimension isn't the one the shader declares: an empty one is used");
    // Which ones (the warning above is once): a few distinct ones with what the texture and the shader say.
    static uint32_t details = 0;
    if (details < 16) {
      ++details;
      REXLOG_WARN("[deko3d] cause 29: texture {:08X} dimension {} ({}x{}, format {}), the shader declares type {}",
                  (f[1] >> 12) << 12, dimension, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, f[1] & 0x3F,
                  shader_type);
    }
    return Empty(shader_type);
  }
  // TextureSign of each component (x, y, z, w at bits 2, 4, 6, 8): 0 unsigned, 1 signed, 2 unsigned biased (2x - 1),
  // 3 gamma. All signed, or all gamma, is done with a view in the matching host format (SignedViewFormat); other mixes
  // are read unsigned, as before.
  const uint32_t signs = (f[0] >> 2) & 0xFF;
  const uint32_t swizzle = (f[3] >> 1) & 0xFFF;
  const uint32_t base = (f[1] >> 12) << 12;
  if (!cube && !volume) {
    const uint32_t fetch_width = (f[2] & 0x1FFF) + 1, fetch_height = ((f[2] >> 13) & 0x1FFF) + 1;
    if (const ImageDk* resolved = ResolvedTexture(base & 0x1FFFFFFF, fetch_width, fetch_height)) {
      if (lazy_depth_.pending && resolved == lazy_depth_.depth) {
        valid_until = frame_ ? frame_ - 1 : 0;
      }
      // Read taller than it is, at its own width: depth resolves stacked in memory (Dead Space 3's shadow cascades).
      // Sampled alone, the first cascade was stretched over all of them: wrong sun shadows everywhere.
      if (resolved->depth && fetch_width == resolved->width && fetch_height > resolved->height &&
          fetch_height % resolved->height == 0 && fetch_height / resolved->height <= 4) {
        if (const ImageDk* stacked = StackedResolve(base & 0x1FFFFFFF, *resolved, fetch_height)) {
          resolved = stacked;
          valid_until = frame_ ? frame_ - 1 : 0;  // looked at again on every draw, as the corners below
        }
      }
      // Read smaller than it is: its corner of the fetch's size (Dead Space 2's 320x180 blur levels live in
      // 640-wide textures; sampled whole, the final image came out in stretched vertical strips). Depth too: Dead
      // Space 3's half-size depth is resolved 640 wide and read as 576x360; sampled whole, its ambient occlusion and
      // depth of field were squeezed to 0.9 of the screen (outlines of the characters beside them).
      if (fetch_width <= resolved->width && fetch_height <= resolved->height &&
          (fetch_width < resolved->width || fetch_height < resolved->height)) {
        if (const ImageDk* cropped = CroppedResolve(*resolved, fetch_width, fetch_height)) {
          resolved = cropped;
          // Looked at again on every draw: a resolve later in the frame must reach the copy.
          valid_until = frame_ ? frame_ - 1 : 0;
        }
      }
      // Resolved textures report their size like any other (without it the shadow PCF taps collapse).
      out_width = resolved->width;
      out_height = resolved->height;
      if (resolved->depth) {
        point = true;
        // Fetched as 8_8_8_8 color: the bytes of the guest's depth word (RenderDk::DepthBytes), made at the
        // resolves to this base from the next one on.
        if ((f[1] & 0x3F) == 6 && REXCVAR_GET(nfsmw_dk_depth_in_bytes)) {
          const uint32_t dir = base & 0x1FFFFFFF;
          bases_bytes_depth_.insert(dir);
          const auto it = bytes_depth_.find(dir);
          if (it != bytes_depth_.end() && it->second.image.alive && it->second.version == resolved->version &&
              it->second.image.width == resolved->width && it->second.image.height == resolved->height) {
            return View(it->second.image, swizzle, kSwizzleRGBA);
          }
        }
        // A depth copy (k_24_8): depth in R, which the fetch swizzle distributes; read unfiltered.
        return View(*resolved, swizzle, kSwizzleRRRR);
      }
      // The emulation's copy swaps channels in memory (copy_dest_swap) and the fetch swizzle undoes it; here the copy
      // is image to image, so the swap goes into the host channels.
      const uint16_t host = resolved->swap_rb ? kSwizzleBGRA : kSwizzleRGBA;
      if (signs) {
        // Signed or biased channels: a converted copy (Dead Space 2's normal buffer is written as n * 0.5 + 0.5 into an
        // 8_8_8_8 target and read back biased, so its lights had every normal positive). All gamma: an sRGB view.
        if (const ImageDk* converted = SignedResolve(*resolved, signs)) {
          return View(*converted, swizzle, host);
        }
        return View(*resolved, swizzle, host, SignedViewFormat(resolved->format, signs));
      }
      return View(*resolved, swizzle, host);
    }
  }
  const uint32_t format = f[1] & 0x3F;
  FormatDk tf;
  if (!Format(format, tf)) {
    Warn(400 + format, "texture format not supported yet: an empty one is used");
    return Empty(shader_type);
  }
  const DkImageFormat view_format = SignedViewFormat(tf.format, signs);
  if (signs && view_format == DkImageFormat_None) {
    Warn(31, "textures with mixed or biased sign or gamma: read unsigned");
  }
  // size_2d: 13 + 13 bits; size_3d: 11 + 11 + 10 bits (xenos.h).
  const uint32_t width = volume ? (f[2] & 0x7FF) + 1 : (f[2] & 0x1FFF) + 1;
  const uint32_t height = volume ? ((f[2] >> 11) & 0x7FF) + 1 : ((f[2] >> 13) & 0x1FFF) + 1;
  const uint32_t background = volume ? ((f[2] >> 22) & 0x3FF) + 1 : 0;
  if (volume && tf.block > 1) {
    Warn(38, "compressed 3D texture: an empty one is used");
    return Empty(shader_type);
  }
  const uint32_t layers = cube ? 6 : 1;
  const uint32_t blocks_x = (width + tf.block - 1) / tf.block;
  const uint32_t blocks_y = (height + tf.block - 1) / tf.block;
  const uint32_t pitch_blocks = std::max<uint32_t>((((f[0] >> 22) & 0x1FF) << 5) / tf.block, 1);
  // Cubemap faces are consecutive: each takes its base level with rows and columns aligned to 32 blocks and the
  // total to 4 KB (GetGuestTextureLayout).
  const uint64_t face_stride =
      (uint64_t((pitch_blocks + 31) & ~uint32_t(31)) * tf.bytes * ((blocks_y + 31) & ~uint32_t(31)) + 4095) &
      ~uint64_t(4095);
  const uint32_t keys[5] = {f[0] & 0xFFC003FC, f[1], f[2], (f[4] >> 2) & 0xFF, (f[5] >> 9) | (uint32_t(face0) << 31)};
  const uint64_t key = XXH3_64bits(keys, sizeof(keys));

  // Mip levels with the rules of GetSubresourcesFromFetchConstant: no mip address, no mips; the maximum clamped to the
  // size; without the base or with a minimum above 0, the base is not read. 3D textures: mips only with the base.
  static const bool mipmaps = REXCVAR_GET(nfsmw_native_mipmaps);
  const bool tiling = (f[0] >> 31) & 0x1;
  const uint64_t dir_base = uint64_t(base) & 0x1FFFFFFF;
  const uint64_t dir_mips = face0 ? 0 : uint64_t((f[5] >> 12) & 0x1FFFF) << 12;
  const uint32_t packed_level =
      mipmaps && !volume && ((f[5] >> 11) & 0x1) ? PackedLevel(width, height) : UINT32_MAX;
  uint32_t max_level = 0;
  bool read_base = true;
  if (mipmaps && dir_mips != 0) {
    const uint32_t size_max = Log2Floor(std::max(std::max(width, height), background));
    uint32_t min_level = std::min((f[4] >> 2) & 0xFu, size_max);
    max_level = std::max(std::min((f[4] >> 6) & 0xFu, size_max), min_level);
    if (max_level != 0) {
      if (dir_base == 0) {
        min_level = std::max(min_level, 1u);
      }
      read_base = min_level == 0;
    }
  }
  // Mip regions from dir_mips (GetGuestTextureLayout): rows of 32 blocks from the size rounded up to a power of 2
  // (and 256-byte rows if linear), layers aligned to 4 KB; the packed tail's levels share its first region.
  struct RegionMip {
    uint64_t offset = 0;
    uint64_t row_bytes = 0;
    uint64_t stride = 0;
    uint32_t pitch_blocks = 0;
  };
  std::array<RegionMip, 16> regions{};
  uint64_t extension_mips = 0;
  // Volume mip regions as GetGuestTextureLayout lays them out.
  const uint32_t packed_volume = volume && ((f[5] >> 11) & 0x1) ? PackedLevel(width, height) : UINT32_MAX;
  if (volume && max_level != 0 && (!read_base || packed_volume == 0)) {
    max_level = 0;  // base only, as before
    read_base = true;
  }
  if (volume && max_level != 0) {
    const uint32_t last = std::min(max_level, packed_volume);
    const uint32_t align_blocks = tiling ? 32u : std::max(256u / tf.bytes, 32u);
    for (uint32_t s = 1; s <= last; ++s) {
      RegionMip& region = regions[s];
      const uint32_t row_texels = std::max(std::bit_ceil(width) >> s, 1u);
      const uint32_t rows_texels = std::max(std::bit_ceil(height) >> s, 1u);
      const uint32_t slices = (std::max(std::bit_ceil(background) >> s, 1u) + 3) & ~3u;
      region.pitch_blocks = (row_texels + align_blocks - 1) / align_blocks * align_blocks;
      region.row_bytes = uint64_t(region.pitch_blocks) * tf.bytes;
      region.stride = region.row_bytes * ((rows_texels + 31) & ~31u);  // one slice (the linear layout's)
      region.offset = extension_mips;
      extension_mips += (region.stride * slices + 4095) & ~uint64_t(4095);
    }
    if (dir_mips + extension_mips > kMemoryPhysical) {
      max_level = 0;
      extension_mips = 0;
    }
  }
  if (max_level != 0 && !volume) {
    const uint32_t last = packed_level == 0 ? 0 : std::min(max_level, packed_level);
    for (uint32_t s = packed_level == 0 ? 0 : 1; s <= last; ++s) {
      RegionMip& region = regions[s];
      const uint32_t row_texels = std::max(std::bit_ceil(width) >> s, 1u);
      const uint32_t rows_texels = std::max(std::bit_ceil(height) >> s, 1u);
      region.pitch_blocks = ((row_texels + tf.block - 1) / tf.block + 31) & ~31u;
      region.row_bytes = uint64_t(region.pitch_blocks) * tf.bytes;
      if (!tiling) {
        region.row_bytes = (region.row_bytes + 255) & ~uint64_t(255);
      }
      const uint64_t rows_blocks = uint64_t(((rows_texels + tf.block - 1) / tf.block + 31) & ~31u);
      region.stride = (region.row_bytes * rows_blocks + 4095) & ~uint64_t(4095);
      region.offset = extension_mips;
      extension_mips += region.stride * layers;
    }
    if (dir_mips + extension_mips > kMemoryPhysical) {
      max_level = 0;  // the mips would go past memory: base only
      extension_mips = 0;
      read_base = true;
    }
  }
  // With the packed tail from level 0 (short side of 16 texels or less), the base does not start at its address
  // either.
  uint32_t base_ox = 0;
  uint32_t base_oy = 0;
  if (packed_level == 0) {
    PackedOffset(width, height, tf.block, 0, base_ox, base_oy);
  }

  // The game's dynamic cubemaps (the car's environment, the rear-view mirror's face): their faces are resolves to
  // consecutive addresses, so the guest memory never holds them. Each face is copied from its resolved texture into
  // the cube's layer once per frame, at the first draw that samples it (the Vulkan path does the same in its upload
  // command buffer, a frame later).
  if (cube) {
    std::array<const ImageDk*, 6> faces{};
    bool resolved = true;
    for (uint32_t c = 0; c < 6 && resolved; ++c) {
      faces[c] = ResolvedTexture(uint32_t((dir_base + c * face_stride) & 0x1FFFFFFF));
      resolved = faces[c] && !faces[c]->depth && faces[c]->format == DkImageFormat_RGBA8_Unorm &&
                  faces[c]->width >= width && faces[c]->height >= height;
    }
    if (resolved) {
      TextureDk& cube_resolved = textures_[key ^ 0x9E3779B97F4A7C15ull];
      if (!cube_resolved.image.alive) {
        if (!CreateImage(cube_resolved.image, DkImageType_Cubemap, DkImageFormat_RGBA8_Unorm, width, height, 1, 1, 0,
                         "cube of resolved faces")) {
          textures_.erase(key ^ 0x9E3779B97F4A7C15ull);
          Warn(32, "could not create a texture");
          return Empty(shader_type);
        }
        cube_resolved.bytes = uint64_t(width) * height * 4 * 6;
        bytes_textures_ += cube_resolved.bytes;
        ++textures_created_;
        REXLOG_INFO("[deko3d] cube {:08X} {}x{} with its resolved faces", base, width, height);
      }
      if (cube_resolved.frame != frame_) {
        cube_resolved.frame = frame_;
        // Only the faces resolved since the last refresh (the game redraws one face per frame or fewer). Transfers
        // on the copy engine: no 3D state changes, so the pass and a deferred sky stay as they are.
        bool some = false;
        DkImageView target;
        dkImageViewDefaults(&target, &cube_resolved.image.image);
        for (uint32_t c = 0; c < 6; ++c) {
          if (cube_resolved.faces_version[c] == faces[c]->version + 1) {
            continue;  // stored as version + 1, so a new cube (all 0) copies every face
          }
          cube_resolved.faces_version[c] = faces[c]->version + 1;
          if (!some) {
            some = true;
            GpuMark(kGpuCopies);
            BeforeTransfer();
          }
          DkImageView source;
          dkImageViewDefaults(&source, &faces[c]->image);
          const DkImageRect a = {0, 0, 0, width, height, 1};
          const DkImageRect b = {0, 0, c, width, height, 1};
          dkCmdBufCopyImage(core_.commands(), &source, &a, &target, &b, 0);
        }
        if (some) {
          ++cubes_refreshed_;
          if (g_.pass_valid) {
            GpuMark(pass_category_);
          }
        }
      }
      out_width = cube_resolved.image.width;
      out_height = cube_resolved.image.height;
      return View(cube_resolved.image, swizzle, faces[0]->swap_rb ? kSwizzleBGRA : kSwizzleRGBA);
    }
  }

  // A volume whose slices were resolved (Copy keeps slice z at base + z * width * height * 4): its 3D image is made
  // from them, each changed slice copied into its layer once per frame, as the cubemaps of resolved faces above.
  if (volume) {
    // What the 3D fetches look like, a few distinct ones: to see whether they are the volumes resolved by slices.
    static std::vector<uint64_t> seen;
    const uint64_t signature = dir_base ^ (uint64_t(width) << 32) ^ (uint64_t(height) << 44) ^ (uint64_t(background) << 54);
    if (seen.size() < 16 && std::find(seen.begin(), seen.end(), signature) == seen.end()) {
      seen.push_back(signature);
      uint32_t found = 0;
      for (uint32_t z = 0; z < background && z < 64; ++z) {
        found += ResolvedTexture(uint32_t((dir_base + uint64_t(z) * width * height * 4) & 0x1FFFFFFF)) != nullptr;
      }
      REXLOG_INFO("[deko3d] sampled volume {:08X} {}x{}x{} format {} {}, mips {:08X}; resolved layers at "
                  "base + z * {}: {} of {}",
                  base, width, height, background, format, tiling ? "tiled" : "linear", uint32_t(dir_mips),
                  width * height * 4, found, background);
    }
  }
  if (volume && background > 1 && background <= 64) {
    std::vector<const ImageDk*> layers(background);
    bool resolved = true;
    for (uint32_t z = 0; z < background && resolved; ++z) {
      layers[z] = ResolvedTexture(uint32_t((dir_base + uint64_t(z) * width * height * 4) & 0x1FFFFFFF));
      resolved = layers[z] && !layers[z]->depth && layers[z]->format == DkImageFormat_RGBA8_Unorm &&
                  layers[z]->width >= width && layers[z]->height >= height;
    }
    if (resolved) {
      ResolvedVolume& v = volumes_resolved_[key];
      if (!v.image.alive) {
        if (!CreateImage(v.image, DkImageType_3D, DkImageFormat_RGBA8_Unorm, width, height, background, 1, 0,
                         "volume of resolved layers")) {
          volumes_resolved_.erase(key);
          Warn(32, "could not create a texture");
          return Empty(shader_type);
        }
        v.versions.assign(background, 0);
        REXLOG_INFO("[deko3d] volume {:08X} {}x{}x{} with its resolved layers", base, width, height, background);
      }
      if (v.frame != frame_) {
        v.frame = frame_;
        bool some = false;
        DkImageView target;
        dkImageViewDefaults(&target, &v.image.image);
        for (uint32_t z = 0; z < background; ++z) {
          if (v.versions[z] == layers[z]->version + 1) {
            continue;  // stored as version + 1, so a new volume copies every slice
          }
          v.versions[z] = layers[z]->version + 1;
          if (!some) {
            some = true;
            GpuMark(kGpuCopies);
            BeforeTransfer();
          }
          DkImageView source;
          dkImageViewDefaults(&source, &layers[z]->image);
          const DkImageRect a = {0, 0, 0, width, height, 1};
          const DkImageRect b = {0, 0, z, width, height, 1};
          dkCmdBufCopyImage(core_.commands(), &source, &a, &target, &b, 0);
        }
        if (some && g_.pass_valid) {
          GpuMark(pass_category_);
        }
      }
      out_width = width;
      out_height = height;
      return View(v.image, swizzle, layers[0]->swap_rb ? kSwizzleBGRA : kSwizzleRGBA);
    }
  }

  TextureDk& texture = textures_[key];
  if (prepare_every_frame_ && !texture.every_frame) {
    texture.every_frame = true;
    REXLOG_INFO("[deko3d] glyph texture {:08X} {}x{} format {}", f[1] & 0xFFFFF000, width, height, f[1] & 0x3F);
  }
  if (!texture.image.alive) {
    // BC: the size in whole blocks, as the Vulkan backend (the shaders' 1/size is the host size).
    const uint32_t host_width = tf.block > 1 ? (width + 3) & ~uint32_t(3) : width;
    const uint32_t host_height = tf.block > 1 ? (height + 3) & ~uint32_t(3) : height;
    const uint32_t levels = std::min(max_level + 1, Log2Floor(std::max(host_width, host_height)) + 1);
    if (!CreateImage(texture.image, cube ? DkImageType_Cubemap : volume ? DkImageType_3D : DkImageType_2D,
                     tf.format, host_width, host_height, volume ? background : 1, levels, 0, "texture")) {
      textures_.erase(key);
      Warn(32, "could not create a texture");
      return Empty(shader_type);
    }
    for (uint32_t n = 0; n < levels; ++n) {
      texture.bytes += uint64_t((std::max(host_width >> n, 1u) + tf.block - 1) / tf.block) *
                       ((std::max(host_height >> n, 1u) + tf.block - 1) / tf.block) * tf.bytes * layers *
                       (background ? std::max(background >> n, 1u) : 1);
    }
    bytes_textures_ += texture.bytes;
    ++textures_created_;
    if (textures_created_ <= 48) {
      REXLOG_INFO("[deko3d] texture {:08X} {}x{} format {} {} order {} pitch {} swizzle {:03X}{}; levels {}", base,
                  width, height, format, tiling ? "tiled" : "linear", (f[1] >> 6) & 0x3,
                  ((f[0] >> 22) & 0x1FF) << 5, swizzle, cube ? " (cube)" : volume ? " (3D)" : "", levels);
    }
  }
  const uint32_t slot = View(texture.image, swizzle, tf.swizzle_host, view_format);
  // Until its next check nothing about it changes: the draws' per-fetch cache keeps the answer that long.
  auto ready = [&]() {
    valid_until = texture.next > frame_ ? texture.next - 1 : frame_;
    return slot;
  };
  out_width = texture.image.width;
  out_height = texture.image.height;
  if (texture.frame == frame_) {
    return ready();  // already checked this frame
  }
  if (texture.with_contents && frame_ < texture.next) {
    return ready();
  }
  texture.frame = frame_;
  const bool invalidated = texture.invalidated;
  texture.invalidated = false;
  // 2D and cubemaps: the guest bytes are fingerprinted before untiling; unchanged, nothing to do.
  if (!volume) {
    const uint32_t log2_block = Log2Bytes(tf.bytes);
    const uint32_t blocks_x_read = blocks_x + base_ox;
    const uint32_t blocks_y_read = blocks_y + base_oy;
    const uint64_t extension_layer =
        tiling ? uint64_t(std::max<int64_t>(OffsetTiling2D(int32_t((blocks_x_read - 1) & ~31u),
                                                                     int32_t((blocks_y_read - 1) & ~31u),
                                                                     pitch_blocks, log2_block),
                                             0)) +
                      (log2_block == 0 ? 0xA00u : log2_block == 1 ? 0xC00u : (0x400u << log2_block))
                : uint64_t(std::max(pitch_blocks, blocks_x_read)) * tf.bytes * (blocks_y_read - 1) +
                      uint64_t(blocks_x_read) * tf.bytes;
    const uint64_t extension = (layers - 1) * face_stride + extension_layer;
    if (dir_base + extension <= kMemoryPhysical) {
      texture.guest_lo = uint32_t(dir_base);
      texture.guest_hi = uint32_t(dir_base + extension);
      texture.mips_lo = uint32_t(dir_mips);
      texture.mips_hi = uint32_t(std::min<uint64_t>(dir_mips + extension_mips, kMemoryPhysical));
      // At the maximum interval, from 32 to 39 depending on the texture, so they do not coincide.
      auto without_changes = [&] {
        texture.interval = texture.every_frame ? 1 : std::min<uint32_t>(texture.interval * 2, 32);
        texture.next = frame_ + texture.interval + (texture.interval == 32 ? (key >> 7) & 7 : 0);
        return ready();
      };
      if (sampling_hashes_ < 0) {
        const int32_t each = REXCVAR_GET(nfsmw_native_hashes_sampling);
        sampling_hashes_ = each >= 2 ? std::min<int32_t>(each, 64) : 0;
        hashes_budget_ = uint64_t(std::max(REXCVAR_GET(nfsmw_native_hashes_kb_frame), 0)) * 1024;
        REXLOG_INFO("[deko3d] stable textures: recheck by sampling {}; budget {} KB per frame",
                    sampling_hashes_ ? fmt::format("YES, 1 of every {} full, the first {} with both hashes",
                                                    sampling_hashes_, kSamplesToCheck)
                                      : std::string("no"),
                    hashes_budget_ >> 10);
      }
      // The sampled recheck (the Vulkan path's C3, nfsmw_native_hashes_sampling): a stable texture (interval 8 or
      // more) whose sample matches is taken as unchanged; 1 in N of its rechecks is still whole, and the first
      // kSamplesToCheck compute both hashes (one disagreement switches sampling off). Not for textures whose
      // sample would read more than half of their bytes.
      const uint64_t bytes_full = extension + extension_mips;
      const uint64_t bytes_sample = SampleBytes(extension) + SampleBytes(extension_mips);
      const bool with_sample = sampling_hashes_ > 0 && texture.with_contents && texture.interval >= 4 &&
                               bytes_sample * 2 <= bytes_full &&
                               (bases_without_sample_.empty() || !bases_without_sample_.count(uint32_t(base)));
      const bool sample_useful = with_sample && texture.interval >= 8 && texture.sample_valid;
      const bool only_sample = sample_useful && samples_checked_ >= kSamplesToCheck &&
                                texture.samples_consecutive + 1u < uint32_t(sampling_hashes_);
      const uint64_t bytes_hash = only_sample ? bytes_sample : bytes_full + (with_sample ? bytes_sample : 0);
      // The per-frame budget: textures that doubled their interval together (one zone) are rechecked in the same
      // frame; a stable one that does not fit waits 1-2 frames (kDeferralMax times in a row at most). New and
      // changing textures never wait.
      if (frame_hashes_ != frame_) {
        frame_hashes_ = frame_;
        bytes_hash_frame_ = 0;
      }
      if (hashes_budget_ && texture.with_contents && texture.interval >= 8 && !invalidated &&
          texture.deferrals < kDeferralMax && bytes_hash_frame_ > 0 &&
          bytes_hash_frame_ + bytes_hash > hashes_budget_) {
        ++texture.deferrals;
        ++deferred_hashes_;
        texture.next = frame_ + 1 + (key & 1);
        return ready();
      }
      texture.deferrals = 0;
      bytes_hash_frame_ += bytes_hash;
      bytes_hash_ += bytes_hash;
      const uint8_t* const raw_base = memory_->TranslatePhysical(uint32_t(dir_base));
      const uint8_t* const raw_mips = extension_mips ? memory_->TranslatePhysical(uint32_t(dir_mips)) : nullptr;
      uint64_t sample = 0;
      if (with_sample) {
        sample = HashSample(raw_base, extension, 0);
        if (extension_mips) {
          sample = HashSample(raw_mips, extension_mips, sample);
        }
      }
      const bool sample_equal = sample_useful && sample == texture.sample_hash;
      if (only_sample && sample_equal) {
        ++texture.samples_consecutive;
        ++samples_hits_;
        bytes_saved_sample_ += bytes_full - bytes_sample;
        return without_changes();
      }
      if (only_sample) {
        ++samples_distinct_;  // the sample changed: now the whole hash
        bytes_hash_frame_ += bytes_full;
        bytes_hash_ += bytes_full;
      }
      uint64_t hash = XXH3_64bits(raw_base, size_t(extension));
      if (extension_mips) {
        hash = XXH3_64bits_withSeed(raw_mips, size_t(extension_mips), hash);
      }
      const bool full_equal = texture.with_contents && hash == texture.raw_hash;
      if (sample_useful && !only_sample) {
        // The guard: this stable recheck computed both hashes.
        ++samples_checked_;
        if (sample_equal && !full_equal) {
          // A texture the game changes where the sample does not look (runs 9 and 10: the same 1024x1024 DXT1 at
          // 0CB7D000). That address is rechecked whole from now on and the guard starts again for the rest; a
          // fifth such texture switches sampling off for all.
          const bool turn_off = bases_without_sample_.size() >= kBasesWithoutSampleMax;
          REXLOG_WARN("[deko3d] the SAMPLE of texture {:08X} {}x{} format {} ({} KB of base and {} KB of mips) didn't "
                      "see a change the full hash did (after {} rechecks with both): {}",
                      base, width, height, format, extension >> 10, extension_mips >> 10, samples_checked_,
                      turn_off ? "hash sampling is turned OFF"
                             : "that address is always checked whole and the guard starts over");
          if (turn_off) {
            sampling_hashes_ = 0;
          } else {
            bases_without_sample_.insert(uint32_t(base));
            samples_checked_ = 0;
          }
          texture.sample_valid = false;
        } else if (samples_checked_ == kSamplesToCheck) {
          REXLOG_INFO("[deko3d] hash sampling: {} rechecks with both hashes, no disagreement; continuing "
                      "with 1 of every {} full",
                      samples_checked_, sampling_hashes_);
        }
      }
      if (full_equal) {
        if (with_sample && sampling_hashes_ > 0) {
          texture.sample_hash = sample;
          texture.sample_valid = true;
        }
        texture.samples_consecutive = 0;
        return without_changes();
      }
      texture.sample_valid = false;  // new content: its sample is taken at the next whole check
      texture.samples_consecutive = 0;
      texture.raw_hash = hash;
    }
  }
  // Every level, layer after layer, untiled and in host byte order.
  const ImageDk& img = texture.image;
  std::array<size_t, 16> level_offset{};
  std::array<size_t, 16> bytes_layer_level{};
  size_t bytes_data = 0;
  for (uint32_t n = 0; n < img.levels; ++n) {
    const uint32_t bx_host = (std::max(img.width >> n, 1u) + tf.block - 1) / tf.block;
    const uint32_t by_host = (std::max(img.height >> n, 1u) + tf.block - 1) / tf.block;
    level_offset[n] = bytes_data;
    bytes_layer_level[n] = size_t(bx_host) * by_host * tf.bytes;
    bytes_data += bytes_layer_level[n] * layers * (background ? std::max(background >> n, 1u) : 1);
  }
  temporal_.assign(bytes_data, 0);
  const uint32_t blocks_x_host = (img.width + tf.block - 1) / tf.block;
  const uint32_t blocks_y_host = (img.height + tf.block - 1) / tf.block;
  if (volume) {
    const uint32_t log2 = Log2Bytes(tf.bytes);
    struct MipVolume {
      uint32_t ox, oy, oz, bx, by, bz, rows_blocks;
      uint64_t address, end;
    };
    auto mip_volume = [&](uint32_t n) {
      const RegionMip& region = regions[std::min(n, packed_volume)];
      MipVolume m{};
      if (n >= packed_volume) {
        PackedOffset(width, height, 1, n, m.ox, m.oy);
        m.oz = PackedOffsetZ(width, height, background, n);
      }
      m.bx = std::max(width >> n, 1u);
      m.by = std::max(height >> n, 1u);
      m.bz = std::max(background >> n, 1u);
      m.rows_blocks = uint32_t(region.stride / region.row_bytes);
      m.end = tiling ? uint64_t(std::max<int64_t>(
                           OffsetTiling3D(int32_t((m.ox + m.bx + 31) & ~31u), int32_t((m.oy + m.by + 31) & ~31u),
                                          int32_t((m.oz + m.bz + 3) & ~3u), region.pitch_blocks, m.rows_blocks, log2),
                           0))
                     : region.stride * (m.oz + m.bz);
      m.address = dir_mips + region.offset;
      return m;
    };
    // The stored bytes are fingerprinted first, as 2D textures: an unchanged volume is not untiled again.
    {
      const uint64_t base = uint64_t((f[1] >> 12) << 12) & 0x1FFFFFFF;
      const uint64_t end_base =
          tiling ? uint64_t(std::max<int64_t>(OffsetTiling3D(int32_t((blocks_x + 31) & ~31u),
                                                             int32_t((blocks_y + 31) & ~31u),
                                                             int32_t((background + 3) & ~3u), pitch_blocks, blocks_y, log2),
                                              0))
                 : uint64_t((pitch_blocks + 31) & ~uint32_t(31)) * tf.bytes * ((blocks_y + 31) & ~uint32_t(31)) *
                       background;
      uint64_t raw = base + end_base <= kMemoryPhysical ? XXH3_64bits(memory_->TranslatePhysical(uint32_t(base)), end_base) : 0;
      for (uint32_t n = 1; n < img.levels; ++n) {
        const MipVolume m = mip_volume(n);
        if (m.address + m.end > kMemoryPhysical) {
          break;
        }
        raw = XXH3_64bits_withSeed(memory_->TranslatePhysical(uint32_t(m.address)), m.end, raw);
      }
      if (texture.with_contents && raw == texture.raw_hash) {
        texture.interval = std::min<uint32_t>(texture.interval * 2, 32);
        texture.next = frame_ + texture.interval;
        return ready();
      }
      texture.raw_hash = raw;
    }
    if (!ReadVolume(f, tf, blocks_x, blocks_y, background, blocks_x_host, blocks_y_host, pitch_blocks, tiling,
                     temporal_.data())) {
      Warn(33, "texture outside memory");
      return texture.with_contents ? slot : Empty(shader_type);
    }
    // The mips, from the packed level on at the tail's offsets.
    for (uint32_t n = 1; n < img.levels; ++n) {
      const MipVolume mv = mip_volume(n);
      const RegionMip& region = regions[std::min(n, packed_volume)];
      const uint32_t ox = mv.ox, oy = mv.oy, oz = mv.oz, bx = mv.bx, by = mv.by, bz = mv.bz;
      const uint32_t rows_blocks = mv.rows_blocks;
      const uint64_t address = mv.address;
      if (address + mv.end > kMemoryPhysical) {
        Warn(39, "mip level outside memory: left at zero");
        break;
      }
      const uint8_t* source = memory_->TranslatePhysical(uint32_t(address));
      const uint32_t bx_host = std::max(img.width >> n, 1u);
      const uint32_t by_host = std::max(img.height >> n, 1u);
      uint8_t* target = temporal_.data() + level_offset[n];
      for (uint32_t z = 0; z < bz; ++z) {
        for (uint32_t y = 0; y < by && y < by_host; ++y) {
          for (uint32_t x = 0; x < bx && x < bx_host; ++x) {
            const uint64_t offset =
                tiling ? uint64_t(OffsetTiling3D(int32_t(x + ox), int32_t(y + oy), int32_t(z + oz),
                                                 region.pitch_blocks, rows_blocks, log2))
                       : (z + oz) * region.stride + (y + oy) * region.row_bytes + uint64_t(x + ox) * tf.bytes;
            CopyBlock(target + ((size_t(z) * by_host + y) * bx_host + x) * tf.bytes, source + offset, tf.bytes);
          }
        }
      }
    }
  } else {
    for (uint32_t c = 0; c < (read_base ? layers : 0u); ++c) {
      if (!ReadLevel(dir_base + c * face_stride, tiling, pitch_blocks,
                     uint64_t(std::max(pitch_blocks, blocks_x)) * tf.bytes, tf, base_ox, base_oy, blocks_x, blocks_y,
                     blocks_x_host, temporal_.data() + bytes_layer_level[0] * c)) {
        Warn(33, "texture outside memory");
        return texture.with_contents ? slot : Empty(shader_type);
      }
    }
    for (uint32_t n = 1; n < img.levels; ++n) {
      const uint32_t s = packed_level == 0 ? 0 : std::min(n, packed_level);
      uint32_t ox = 0;
      uint32_t oy = 0;
      if (n >= packed_level) {
        PackedOffset(width, height, tf.block, n, ox, oy);
      }
      const uint32_t bx_guest = (std::max(width >> n, 1u) + tf.block - 1) / tf.block;
      const uint32_t by_guest = (std::max(height >> n, 1u) + tf.block - 1) / tf.block;
      const uint32_t bx_host = (std::max(img.width >> n, 1u) + tf.block - 1) / tf.block;
      const uint32_t by_host = (std::max(img.height >> n, 1u) + tf.block - 1) / tf.block;
      bool outside = false;
      for (uint32_t c = 0; c < layers && !outside; ++c) {
        outside = !ReadLevel(dir_mips + regions[s].offset + c * regions[s].stride, tiling,
                           regions[s].pitch_blocks, regions[s].row_bytes, tf, ox, oy, std::min(bx_guest, bx_host),
                           std::min(by_guest, by_host), bx_host,
                           temporal_.data() + level_offset[n] + bytes_layer_level[n] * c);
      }
      if (outside) {
        Warn(39, "mip level outside memory: left at zero");
        break;
      }
    }
  }
  const uint32_t order = (f[1] >> 6) & 0x3;
  if (order && (tf.unit_order == 2 || tf.unit_order == 4)) {
    SwapByteOrder(temporal_.data(), temporal_.size(), tf.unit_order, order);
  }
  FormatDk th = tf;  // the host data's format (k_4_4_4_4 is uploaded as RGBA8)
  // k_4_4_4_4: the untiled 16-bit texels become RGBA8, level by level.
  if (tf.rgba4) {
    // Cube faces and 3D slices alike (a 3D level has its own number of slices).
    auto sheets = [&](uint32_t n) { return layers * (background ? std::max(background >> n, 1u) : 1); };
    std::vector<uint8_t> texels;
    size_t total = 0;
    std::array<size_t, 16> offset_rgba{};
    for (uint32_t n = 0; n < img.levels; ++n) {
      offset_rgba[n] = total;
      total += size_t(std::max(img.width >> n, 1u)) * std::max(img.height >> n, 1u) * 4 * sheets(n);
    }
    texels.assign(total, 0);
    for (uint32_t n = 0; n < img.levels; ++n) {
      const size_t per_layer = size_t(std::max(img.width >> n, 1u)) * std::max(img.height >> n, 1u);
      for (uint32_t c = 0; c < sheets(n); ++c) {
        ExpandRgba4(temporal_.data() + level_offset[n] + bytes_layer_level[n] * c, per_layer,
                      texels.data() + offset_rgba[n] + per_layer * 4 * c);
      }
    }
    temporal_.swap(texels);
    bytes_data = total;
    level_offset = offset_rgba;
    th.bytes = 4;
  }
  // To the upload ring (it may move on to the next slot: the copies and the descriptors go with the slot they were
  // recorded in, and this texture's draws come after).
  const deko::Upload upload = Reserve(uint32_t(bytes_data), 256);
  if (!upload) {
    Warn(13, "texture larger than the upload ring");
    return texture.with_contents ? slot : Empty(shader_type);
  }
  std::memcpy(upload.cpu, temporal_.data(), bytes_data);
  DkCmdBuf previous = core_.PreviousCommands();
  for (uint32_t n = 0; n < img.levels; ++n) {
    const uint32_t bx_host = (std::max(img.width >> n, 1u) + th.block - 1) / th.block;
    const uint32_t by_host = (std::max(img.height >> n, 1u) + th.block - 1) / th.block;
    DkImageView view;
    dkImageViewDefaults(&view, &img.image);
    view.mipLevelOffset = uint8_t(n);
    // Layers (cube faces, 3D slices) by the rectangle's z; rows and layers in bytes of the upload.
    const uint32_t row = bx_host * th.bytes;
    const DkCopyBuf source = {upload.gpu + level_offset[n], row, row * by_host};
    const DkImageRect rect = {0, 0, 0, std::max(img.width >> n, 1u), std::max(img.height >> n, 1u),
                              volume ? std::max(background >> n, 1u) : layers};
    dkCmdBufCopyBufferToImage(previous, &source, &view, &rect, 0);
  }
  texture.with_contents = true;
  texture.interval = 1;
  texture.next = frame_ + 1;
  ++textures_uploads_;
  bytes_uploaded_ += bytes_data;
  return ready();
}

// Above the limit, textures not checked for kFramesWithoutUsageForDrop frames are released until the cache is
// back under 75 % (a texture in use is checked at least every 39 frames). The game streams the city into new
// addresses: without a limit the cache grew ~20 MB every 40 s of racing (docs/native-renderer.md).
void RenderDk::DropTexturesIfNeeded() {
  const uint64_t limit = uint64_t(REXCVAR_GET(nfsmw_native_textures_mb_max)) << 20;
  if (bytes_textures_ <= limit) {
    return;
  }
  const uint64_t target = limit / 4 * 3;
  uint64_t dropped = 0, bytes = 0;
  for (auto it = textures_.begin(); it != textures_.end() && bytes_textures_ > target;) {
    TextureDk& t = it->second;
    if (t.frame != UINT64_MAX && t.frame + kFramesWithoutUsageForDrop < frame_) {
      bytes_textures_ -= t.bytes;
      bytes += t.bytes;
      ++dropped;
      DestroyImage(t.image);
      it = textures_.erase(it);
    } else {
      ++it;
    }
  }
  if (dropped) {
    ++textures_generation_;  // the per-fetch cache may name them
    REXLOG_INFO("[deko3d] textures: {} dropped ({} MB); {} left ({} MB)", dropped, bytes >> 20, textures_.size(),
                bytes_textures_ >> 20);
  }
}

void RenderDk::InvalidateTextureRange(uint32_t base, uint32_t size) {
  const uint32_t lo = base & 0x1FFFFFFF;
  const uint32_t hi = uint32_t(std::min<uint64_t>(uint64_t(lo) + size, kMemoryPhysical));
  bool any = false;
  for (auto& [key, texture] : textures_) {
    const bool hit = (texture.guest_lo < hi && lo < texture.guest_hi) ||
                     (texture.mips_hi > texture.mips_lo && texture.mips_lo < hi && lo < texture.mips_hi);
    if (hit && texture.with_contents) {
      texture.frame = UINT64_MAX;  // checked again even if it already was this frame
      texture.next = 0;
      texture.sample_valid = false;  // a whole fingerprint: the change may be outside the sample
      texture.invalidated = true;
      any = true;
    }
  }
  if (any) {
    ++textures_generation_;  // the draws' per-fetch answers ask again
    ++textures_invalidated_;
  }
}

}  // namespace rex::x360
