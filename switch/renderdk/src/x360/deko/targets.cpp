// nfsmw - deko3d renderer: frames and work slots, render targets, copies (resolve and clear), the output pass with
// the game's gamma ramp, the DKSH cache file and the statistics. See nfsmw_dk_render.h.

#include <rex/x360/deko/targets.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/thread.h>
#include <rex/memory/utils.h>
#include <rex/ui/presenter.h>

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <thread>

#include <rex/ui/deko3d/compiler.h>
#include <rex/ui/deko3d/presenter.h>
#include <rex/x360/deko/render.h>
#include <rex/x360/xenos.h>

// Settings of the renderer that the game hooks also read (nfsmw_native_hooks.cpp). The Vulkan build defines them
// in nfsmw_native_draws.cpp, which this build leaves out: same names, types and defaults.
REXCVAR_DEFINE_BOOL(nfsmw_native_ps_only_alpha, true, "NFSMW",
                    "Native renderer: in passes without a color target, the pixel shader without the color "
                    "writes (the alpha test stays)");
REXCVAR_DEFINE_INT32(nfsmw_native_ps_only_alpha_toggle_s, 0, "NFSMW",
                     "Native renderer (test): with N > 0, every N seconds toggles the pixel shader with and without the "
                     "color writes in passes without color");
REXCVAR_DEFINE_BOOL(nfsmw_shadows_without_vegetation, true, "NFSMW",
                    "Don't draw into the shadow map what has an alpha test: trees, bushes and wire "
                    "fences. The trees stop casting shadows");
// The same as the Vulkan build's (nfsmw_native_targets.cpp), read once.
REXCVAR_DEFINE_BOOL(nfsmw_native_ramp_gamma, true, "NFSMW",
                    "Native renderer: applies at the output the gamma ramp the game loads, like the "
                    "Xbox 360's display (without it, midtones and shadows come out darker). false: the image as "
                    "is, as before build 137")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// The same as the Vulkan build's (nfsmw_native_targets.cpp).
REXCVAR_DEFINE_INT32(nfsmw_native_read_resolved_texels, 4096, "NFSMW",
                     "Native renderer: resolved textures of up to this many texels are also copied "
                     "to guest memory, which the game reads for its exposure (0 = "
                     "none; 4096 = 64x64, the ones the exposure uses; 57600 = 320x180)");
REXCVAR_DEFINE_BOOL(nfsmw_native_skip_clears_repeated, true, "NFSMW",
                    "Native renderer (20/09 night): skip a clear when the target is already cleared "
                    "with that same value and nothing has been drawn since. Doesn't change a single pixel; "
                    "'clears skipped' in the C2 report says how many are saved");
REXCVAR_DEFINE_BOOL(nfsmw_native_resolver_without_copy, true, "NFSMW",
                    "Native renderer (17/09, build 154; default since 161, measured on console: -2.36 ms "
                    "of the 7.41 of copies): when resolving a whole target to a texture of the same "
                    "size and format, swaps the images instead of copying the pixels");
REXCVAR_DEFINE_BOOL(nfsmw_native_swap_without_clear, true, "NFSMW",
                    "Native renderer (20/09): swap the image also when the resolve command doesn't "
                    "clear the target. Takes out the 1600x1600 copy of the second shadow map "
                    "(2.4 ms real). If the game draws on top without clearing, it is restored");
REXCVAR_DEFINE_BOOL(nfsmw_native_shadow_min, true, "NFSMW",
                    "Native renderer (25/09, build 184): the world shadow map is no longer restored by copying "
                    "1600x1600; the cars are drawn on the cleared target and the world samples the minimum of both "
                    "textures. Same image. Needs the library with tfetch2DShadowMin. Checks itself. false = "
                    "copy as before");
REXCVAR_DECLARE(bool, nfsmw_native_pcf_cheap);  // nfsmw_dk_draws.cpp
REXCVAR_DEFINE_BOOL(nfsmw_native_front_buffer_lazy, true, "NFSMW",
                    "Native renderer (25/09, build 184): the Swap paints the front buffer from its render target instead "
                    "of copying it to the texture first. Same image; with FXAA it is copied as always. false = copy "
                    "always");
// deko3d only.
REXCVAR_DEFINE_BOOL(nfsmw_dk_erase_area_useful, true, "NFSMW",
                    "deko3d: clears only cover the rows the game uses of the target (the 1280x720 scene "
                    "lives in a 1280x1280 target); if something reaches further down, that band is cleared first. Same image. "
                    "false = clear the whole target");
REXCVAR_DEFINE_BOOL(nfsmw_dk_clear_color_deferred, true, "NFSMW",
                    "deko3d: a color target's clear is done when it is used again, like the depth one (and "
                    "lets the front buffer be painted from the target). false = cleared on the spot");
REXCVAR_DEFINE_BOOL(nfsmw_dk_clear_z_deferred, true, "NFSMW",
                    "deko3d: a depth clear is done when it is used again for drawing, right after "
                    "binding it, so that ZCULL (which deko3d drops when changing depth) starts the pass valid. "
                    "false = cleared on the spot");
REXCVAR_DEFINE_BOOL(nfsmw_dk_compression_depth, true, "NFSMW",
                    "deko3d: depth targets (and their resolved textures) with hardware compression: less "
                    "bandwidth in the scene and clears almost free. Their copies go through the 3D engine. false = un"
                    "compressed, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(nfsmw_dk_compression_color, true, "NFSMW",
                    "deko3d: color targets with hardware compression (DkImageFlags_HwCompression), like "
                    "SwitchWakerHD. false = uncompressed")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_dk_upload_mb, 32, "NFSMW",
                     "deko3d: MB of the upload ring per work slot (vertices, indices, constants and "
                     "textures). If a frame doesn't fit it is submitted and continues in the next slot")
    .range(8, 128)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_dk_profile_gpu_s, 0, "NFSMW",
                     "deko3d: every how many seconds a frame is measured draw by draw on the GPU (a timestamp "
                     "before and after each draw; that frame runs somewhat slower) for the report of passes and "
                     "costliest shaders. 0 = never (profiling runs: 20)");
REXCVAR_DEFINE_BOOL(nfsmw_dk_profile_barrier, true, "NFSMW",
                    "deko3d: in the measured frame, the first draw of each pass is measured after the GPU finishes "
                    "everything before it (a full barrier), so it isn't charged for others' work (copies, clears, waits)");
REXCVAR_DEFINE_BOOL(nfsmw_dk_profile_variants, true, "NFSMW",
                    "deko3d: in the measured frame, full-screen draws with textures that can be repeated "
                    "are also drawn with sampler 0, with empty 1x1 textures and writing only target 0, "
                    "before their real copy: which part of their cost is sampling, reading or output");
REXCVAR_DEFINE_INT32(nfsmw_dk_geometry_mb, 64, "NFSMW",
                     "deko3d: MB for the vertices and indices repeated between frames (nfsmw_dk_geometry.h): "
                     "a range seen twice with the same contents (XXH3) is kept and the following draws use it "
                     "without copying or converting it. 0 = off, everything to the ring as before")
    .range(0, 256)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(nfsmw_dk_geometry_sampling, true, "NFSMW",
                    "deko3d: the kept ranges are rechecked by reading 1 of every 8 lines of 64 bytes (rotating, "
                    "so each line is read at least every 8 frames) plus the first and the last, instead of everything. The "
                    "first 20000 checks also do the full hash: with a single disagreement it turns itself "
                    "off. false = full hash every frame")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern "C" void RexSwitchPerfCount(unsigned id);

// The 30 FPS guard (nfsmw_guard_30) lives in nfsmw_crop_shadows.cpp.
namespace rex::x360 {

// Guest waits handled by the ring thread (nfsmw_native_request.h). The Vulkan build defines it in
// nfsmw_native_draws.cpp; this build has no upload deduplication yet.
std::atomic<uint32_t> g_ring_syncs{0};

namespace {

// From rexglue-sdk-nx 678f3ff (BSD-3-Clause).
// The geometry shader of rectangle lists (as Xenia's): the three corners of each rectangle in, a strip of four out.
// The corner at the right angle (c) is the one off the longest edge; the fourth is a + b - c for the position and for
// every interpolator (the 25 locations the translators write: TEXCOORD0-15 at 0-15, then COLOR and the rest).
// Strip c, a, b, d keeps the winding of the game's triangle (c, a, b is it, rotated).
std::string GlslRects() {
  constexpr int kLocations = 25;
  std::string g = "#version 460\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n";
  for (int k = 0; k < kLocations; ++k) {
    g += "layout(location = " + std::to_string(k) + ") in vec4 e" + std::to_string(k) + "[];\n";
    g += "layout(location = " + std::to_string(k) + ") out vec4 s" + std::to_string(k) + ";\n";
  }
  std::string copy, quarter;
  for (int k = 0; k < kLocations; ++k) {
    const std::string n = std::to_string(k);
    copy += " s" + n + " = e" + n + "[i];";
    quarter += " s" + n + " = e" + n + "[a] + e" + n + "[b] - e" + n + "[c];";
  }
  g += "void Copy(int i) { gl_Position = gl_in[i].gl_Position;" + copy + " EmitVertex(); }\n";
  g += "void Fourth(int a, int b, int c) {\n"
       "  gl_Position = gl_in[a].gl_Position + gl_in[b].gl_Position - gl_in[c].gl_Position;" + quarter + "\n"
       "  EmitVertex();\n}\n";
  g += "vec2 Point(int i) { return gl_in[i].gl_Position.xy / gl_in[i].gl_Position.w; }\n"
       "void main() {\n"
       "  vec2 p0 = Point(0), p1 = Point(1), p2 = Point(2);\n"
       "  float d01 = dot(p1 - p0, p1 - p0), d12 = dot(p2 - p1, p2 - p1), d20 = dot(p0 - p2, p0 - p2);\n"
       "  int c = d01 >= d12 && d01 >= d20 ? 2 : (d12 >= d20 ? 0 : 1);\n"
       "  int a = c == 2 ? 0 : c + 1, b = c == 0 ? 2 : (c == 1 ? 0 : 1);\n"
       "  Copy(c);\n  Copy(a);\n  Copy(b);\n  Fourth(a, b, c);\n  EndPrimitive();\n}\n";
  return g;
}


namespace gr = rex::graphics;
namespace xenos = rex::graphics::xenos;
using deko::Deko3dOutputContext;

constexpr uint32_t kHeightMaxTarget = 2048;
constexpr uint32_t kSlots = 3;
// Read-backs per work slot: a frame has two of 64x64 (32 KB); room for 16 of them.
constexpr uint32_t kBytesReadSlot = 256u << 10;
// The shadow map (nfsmw_native_shadow_min): its side, and the clean cycles watched before applying (~10 s of race).
constexpr uint32_t kSideShadows = 1600;
constexpr uint64_t kShadowMinCycles = 300;
// GPU timestamps per work slot (16 bytes each in the core's report block) and the end-of-work category.
constexpr uint32_t kMarksPerSlot = 128;
constexpr uint8_t kGpuEnd = 0xFF;

// With 4-byte texels, OffsetTiling2D(x, y, pitch, 2) is
// (((x >> 5) + (y >> 5) * (pitch aligned to 32 >> 5)) << 12) + table[(y & 31) * 32 + (x & 31)]:
// the part inside the 32x32 tile does not depend on the pitch (the Vulkan path's Tiling2DTableTexel4).
const std::array<uint16_t, 1024>& Tiling2DTableTexel4() {
  static const std::array<uint16_t, 1024> table = [] {
    std::array<uint16_t, 1024> t{};
    for (int32_t y = 0; y < 32; ++y) {
      for (int32_t x = 0; x < 32; ++x) {
        t[size_t(y) * 32 + size_t(x)] = uint16_t(OffsetTiling2D(x, y, 32, 2));
      }
    }
    return t;
  }();
  return table;
}

// Direct3D 11 16.8 fixed point with rounding, like ui::FloatToD3D11Fixed16p8.
int32_t Fixed16p8(float value) {
  if (!(std::abs(value) >= 1.0f / 512.0f)) {
    return 0;
  }
  const double scaled = std::clamp(double(value) * 256.0, -2147483392.0, 2147483392.0);
  return int32_t(std::lround(scaled));
}

int32_t SignExtend15(uint32_t value) { return int32_t(value << 17) >> 17; }

DkImageView FullView(const DkImage& image) {
  DkImageView v;
  dkImageViewDefaults(&v, &image);
  return v;
}

std::filesystem::path CachePath() { return rex::filesystem::GetExecutableFolder() / "cache" / "dao_dksh.bin"; }

// ---- The output pass's shaders (GLSL for uam). The same work as the Vulkan path's nfsmw_output_ramp_gamma.frag
// (see it for the reasons): a full-screen triangle, the source's texel, and the game's ramp.
constexpr const char* kVsOutput = R"(#version 460
void main() {
  vec2 p = vec2(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0);
  gl_Position = vec4(p, 0.0, 1.0);
}
)";

// The ramp is a 256x1 texture, not a uniform array: each pixel indexes it with its own color, and a uniform array
// indexed by a different value in every lane of a warp is read one lane at a time (the constant cache serializes
// divergent addresses). It cost 2.3-2.5 ms per frame at 307.2 MHz.
constexpr const char* kFsRamp = R"(
layout(binding = 0) uniform sampler2D source;
layout(binding = 1) uniform sampler2D table;
layout(std140, binding = 0) uniform Ramp {
  vec4 blend;   // saturation, vibration, 1 / gamma (GRADING)
  vec4 effects;  // vignette, lines (GRADING)
  ivec4 offset;
  vec4 inverse;
} ramp;
layout(location = 0) out vec4 color;

const vec3 kLumaWeights = vec3(0.299, 0.587, 0.114);

float Luma(vec2 uv) { return dot(textureLod(source, uv, 0.0).rgb, kLumaWeights); }

vec3 Fxaa(vec2 uv) {
  vec2 step = ramp.inverse.xy;
  vec3 rgb_center = textureLod(source, uv, 0.0).rgb;
  float luma_center = dot(rgb_center, kLumaWeights);
  float luma_nw = Luma(uv + vec2(-step.x, -step.y));
  float luma_ne = Luma(uv + vec2(step.x, -step.y));
  float luma_sw = Luma(uv + vec2(-step.x, step.y));
  float luma_se = Luma(uv + vec2(step.x, step.y));
  float luma_min = min(luma_center, min(min(luma_nw, luma_ne), min(luma_sw, luma_se)));
  float luma_max = max(luma_center, max(max(luma_nw, luma_ne), max(luma_sw, luma_se)));
  if (luma_max - luma_min < max(0.0833, luma_max * 0.166)) {
    return rgb_center;
  }
  vec2 dir = vec2(-((luma_nw + luma_ne) - (luma_sw + luma_se)), (luma_nw + luma_sw) - (luma_ne + luma_se));
  float reduction = max((luma_nw + luma_ne + luma_sw + luma_se) * (0.25 * 0.125), 1.0 / 128.0);
  float inverse_min = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduction);
  dir = clamp(dir * inverse_min, vec2(-8.0), vec2(8.0)) * step;
  vec3 rgb_a = 0.5 * (textureLod(source, uv + dir * (1.0 / 3.0 - 0.5), 0.0).rgb +
                      textureLod(source, uv + dir * (2.0 / 3.0 - 0.5), 0.0).rgb);
  vec3 rgb_b = rgb_a * 0.5 + 0.25 * (textureLod(source, uv + dir * -0.5, 0.0).rgb +
                                     textureLod(source, uv + dir * 0.5, 0.0).rgb);
  float luma_b = dot(rgb_b, kLumaWeights);
  return (luma_b < luma_min || luma_b > luma_max) ? rgb_a : rgb_b;
}

void main() {
  ivec2 pixel = ivec2(gl_FragCoord.xy) - ramp.offset.xy;
  vec3 texel;
#if FXAA
  texel = Fxaa((vec2(uvec2(pixel)) + 0.5) * ramp.inverse.xy);
#elif EXACT
  texel = texelFetch(source, pixel, 0).rgb;
#else
  texel = textureLod(source, (vec2(uvec2(pixel)) + 0.5) * ramp.inverse.xy, 0.0).rgb;
#endif
#if RAMP
  ivec3 i = ivec3(texel * 255.0 + 0.5);
  vec3 c = vec3(texelFetch(table, ivec2(i.r, 0), 0).r, texelFetch(table, ivec2(i.g, 0), 0).g,
                texelFetch(table, ivec2(i.b, 0), 0).b);
#else
  vec3 c = texel;
#endif
#if GRADING
  float luma = dot(max(c, 0.0), vec3(0.2126, 0.7152, 0.0722));
  c = mix(vec3(luma), c, ramp.blend.x);
  float saturation = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
  c = mix(vec3(luma), c, 1.0 + ramp.blend.y * (1.0 - clamp(saturation, 0.0, 1.0)));
  c = pow(max(c, vec3(0.0001)), vec3(ramp.blend.z));
  vec2 uv = (vec2(uvec2(pixel)) + 0.5) * ramp.inverse.xy;
  float v = ramp.effects.x;
  c *= (1.0 - v * max(0.0, 1.0 - uv.y / 0.42)) * (1.0 - v * max(0.0, 1.0 - (1.0 - uv.y) / 0.42)) *
       (1.0 - v * max(0.0, 1.0 - uv.x / 0.42)) * (1.0 - v * max(0.0, 1.0 - (1.0 - uv.x) / 0.42));
  if ((uint(pixel.y) % 3u) == 0u) {
    c *= 1.0 - ramp.effects.y * 0.7;
  }
  c = clamp(c, 0.0, 1.0);
#endif
  color = vec4(c, 1.0);
}
)";

// The 3D engine's copies (Copy3D): the source's texel at this pixel plus the offset, as color or as depth.
constexpr const char* kFsCopyColor = R"(#version 460
layout(binding = 0) uniform sampler2D source;
layout(std140, binding = 0) uniform Copy {
  ivec4 offset;
} copy;
layout(location = 0) out vec4 color;
void main() {
  color = texelFetch(source, ivec2(gl_FragCoord.xy) + copy.offset.xy, 0);
}
)";
// The same copy with each channel's TextureSign applied: 1 reads the 8-bit value as signed, 2 as biased (2x - 1).
constexpr const char* kFsCopySign = R"(#version 460
layout(binding = 0) uniform sampler2D source;
layout(std140, binding = 0) uniform Copy {
  ivec4 offset;
  ivec4 modes;
} copy;
layout(location = 0) out vec4 color;
void main() {
  vec4 t = texelFetch(source, ivec2(gl_FragCoord.xy) + copy.offset.xy, 0);
  vec4 b = floor(t * 255.0 + 0.5);
  vec4 as_signed = max(mix(b, b - 256.0, greaterThanEqual(b, vec4(128.0))) / 127.0, vec4(-1.0));
  color = mix(t, as_signed, equal(copy.modes, ivec4(1)));
  color = mix(color, t * 2.0 - 1.0, equal(copy.modes, ivec4(2)));
}
)";
constexpr const char* kFsCopyDepth = R"(#version 460
layout(binding = 0) uniform sampler2D source;
layout(std140, binding = 0) uniform Copy {
  ivec4 offset;
} copy;
void main() {
  gl_FragDepth = texelFetch(source, ivec2(gl_FragCoord.xy) + copy.offset.xy, 0).r;
}
)";

// A depth target as the guest's 32-bit depth word in bytes (RenderDk::DepthBytes): the stencil in R, the 24-bit
// depth's bytes from the lowest in G, B, A.
constexpr const char* kFsBytesDepth = R"(#version 460
layout(binding = 0) uniform sampler2D source;
layout(binding = 1) uniform usampler2D stencil;
layout(std140, binding = 0) uniform Copy {
  ivec4 offset;
} copy;
layout(location = 0) out vec4 color;
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy) + copy.offset.xy;
  uint z = uint(clamp(texelFetch(source, p, 0).r, 0.0, 1.0) * 16777215.0 + 0.5);
  uint s = texelFetch(stencil, p, 0).r & 0xFFu;
  color = vec4(float(s), float(z & 0xFFu), float((z >> 8) & 0xFFu), float(z >> 16)) / 255.0;
}
)";

constexpr uint32_t kRampExact = 1, kRampGrading = 2, kRampFxaa = 4;
constexpr uint32_t kBytesUboRamp = 4 * 16;  // blend, effects, offset, inverse (the ramp is a texture)

constexpr uint32_t kBytesDump = 48u << 20;  // the frame dump's read-back block (RequestDump)

float HalfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
  if (exponent == 0) {
    const float v = std::ldexp(float(mantissa), -24);
    return sign ? -v : v;
  }
  const uint32_t f = exponent == 31 ? (sign | 0x7F800000u | (mantissa << 13))
                                     : (sign | ((exponent + 112) << 23) | (mantissa << 13));
  float v;
  std::memcpy(&v, &f, 4);
  return v;
}

// A 24-bit BMP of `bgr` (width * height * 3, top row first).
void WriteBmp(const std::filesystem::path& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& bgr) {
  const uint32_t row = (width * 3 + 3) & ~3u;
  uint8_t header[54] = {'B', 'M'};
  auto u32 = [&](size_t at, uint32_t v) { std::memcpy(header + at, &v, 4); };
  u32(2, 54 + row * height);
  u32(10, 54);
  u32(14, 40);
  u32(18, width);
  u32(22, height);
  header[26] = 1;
  header[28] = 24;
  u32(34, row * height);
  // The whole file in memory and one write: small writes to the SD card take 10-50 ms each (720 rows: seconds).
  std::vector<uint8_t> file(sizeof(header) + size_t(row) * height, 0);
  std::memcpy(file.data(), header, sizeof(header));
  for (uint32_t y = 0; y < height; ++y) {
    std::memcpy(file.data() + sizeof(header) + size_t(y) * row, bgr.data() + size_t(height - 1 - y) * width * 3,
                size_t(width) * 3);
  }
  if (FILE* f = std::fopen(path.string().c_str(), "wb")) {
    std::fwrite(file.data(), 1, file.size(), f);
    std::fclose(f);
  }
}

}  // namespace

// ---- Construction

RenderDk::RenderDk(deko::Deko3dProvider& provider, rex::memory::Memory* memory, rex::x360::RenderHooks& hooks)
    : provider_(provider), compiler_(provider.compiler()), memory_(memory), hooks_(hooks) {
  deko::CoreConfig config;
  config.slots = kSlots;
  config.mb_upload = uint32_t(REXCVAR_GET(nfsmw_dk_upload_mb));
  config.kb_commands = 2048;
  config.kb_previous = 512;
  config.mb_code = 16;
  config.mb_chunk_images = 32;
  config.descriptors_image = 8192;
  config.descriptors_sampler = 1024;
  core_.Create(provider_.device(), config);
  geometry_.Create(core_, uint32_t(REXCVAR_GET(nfsmw_dk_geometry_mb)), REXCVAR_GET(nfsmw_dk_geometry_sampling));
  descriptors_per_release_.resize(kSlots);
  reads_.resize(kSlots);
  marks_.resize(kSlots);
  read_block_ = core_.CreateReadBlock(kSlots * kBytesReadSlot, "readbacks (per slot)");
  read_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(read_block_));
  read_gpu_ = dkMemBlockGetGpuAddr(read_block_);
  occlusion_block_ = core_.CreateReadBlock(kPairsOcclusion * 32, "occlusion queries");
  occlusion_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(occlusion_block_));
  occlusion_gpu_ = dkMemBlockGetGpuAddr(occlusion_block_);
  if (REXCVAR_GET(nfsmw_dk_profile_gpu_s) > 0) {
    profile_block_ = core_.CreateReadBlock(kMarksProfile * 32, "GPU profile per draw");
    profile_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(profile_block_));
    profile_gpu_ = dkMemBlockGetGpuAddr(profile_block_);
    profile_marks_.reserve(kMarksProfile);
    profile_ns_ = deko::NowNs();
  }
  ramp_gamma_ = REXCVAR_GET(nfsmw_native_ramp_gamma);
  for (uint32_t i = 0; i < 256; ++i) {
    const uint16_t v = uint16_t((i * 1023 + 127) / 255);
    ramp_game_[i] = {v, v, v};
  }
  RecomputeRamp();

  // The DKSH cache: the console's own (cache/, what it compiled while playing) and the one the PC tool made next to the
  // NRO (shaders/build_library.sh), merged. Loading only the first, a library rebuilt on the PC had none of its new or
  // changed shaders: each one was compiled on the console when first drawn, 4-9 s each for Dead Space 2's particles.
  std::string reason;
  for (const std::filesystem::path& path :
       {CachePath(), rex::filesystem::GetExecutableFolder() / "shadercache_dksh.bin"}) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
      continue;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    deko::CacheDksh read;
    if (!read.Load(data, reason)) {
      REXLOG_WARN("[deko3d] DKSH cache {} not used: {}", path.string(), reason);
      continue;
    }
    size_t fresh = 0;
    for (const auto& [key, dksh] : read.entries()) {
      if (!cache_.Find(key)) {
        cache_.Add(key, dksh);
        ++fresh;
      }
    }
    REXLOG_INFO("[deko3d] DKSH cache: {} entries of {} ({} new)", read.size(), path.string(), fresh);
  }
  if (!cache_.size()) {
    REXLOG_WARN("[deko3d] no DKSH cache: each shader is compiled on the console the first time it is used");
  }
  cache_saved_ns_ = deko::NowNs();

  const deko::Compiler::Result empty = compiler_.Compile(false, "#version 460\nvoid main() {}\n");
  if (empty.ok) {
    fs_empty_valid_ = core_.LoadShader(fs_empty_, empty.dksh, "empty fragments");
  }
  if (!fs_empty_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the empty pixel shader: {}", empty.log);
  }
  const deko::Compiler::Result rect = compiler_.Compile(deko::Compiler::Stage::kGeometry, GlslRects());
  if (rect.ok) {
    gs_rects_valid_ = core_.LoadShader(gs_rects_, rect.dksh, "rects");
  }
  if (!gs_rects_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the rect geometry shader: {}", rect.log);
  }
  CreateOutputShaders();
  EnsureWork();
  CreateEmpty();
  REXLOG_INFO("[deko3d] targets: stage P2 (videos, menus and title): {} MB of upload per slot, color compression "
              "{}, gamma ramp {}",
              config.mb_upload, REXCVAR_GET(nfsmw_dk_compression_color) ? "YES" : "no", ramp_gamma_ ? "YES" : "no");
}

RenderDk::~RenderDk() {
  if (core_.OpenWork()) {
    CloseWork();
  }
  core_.WaitGpu();
  SaveCacheIfNeeded(true);
  if (saving_.joinable()) {
    saving_.join();
  }
  geometry_.Destroy();
  core_.Destroy();
}

// ---- Frames and work slots

void RenderDk::EnsureWork() {
  if (core_.OpenWork()) {
    return;
  }
  core_.BeginWork(++work_);
  // The descriptors freed the last time this slot was recorded: its fence has just been waited for. The same for
  // the read-backs recorded then, if Present has not written them yet.
  auto& free = descriptors_per_release_[work_ % kSlots];
  descriptors_free_.insert(descriptors_free_.end(), free.begin(), free.end());
  free.clear();
  WriteReads(uint32_t(work_ % kSlots));
  reads_[work_ % kSlots].work = work_;
  ReadGpuMarks(uint32_t(work_ % kSlots));
  dedupe_.NewFrame(work_);  // a new upload ring: the copies of the previous works are not here
  geometry_.NewWork(work_);
  StartWork();
}

void RenderDk::StartWork() {
  DkCmdBuf cmd = core_.commands();
  marks_[work_ % kSlots].clear();
  GpuMark(kGpuOther);  // the work's start
  // Another command list: what the previous one drew may still be in flight when a transfer of this one starts.
  work_3d_without_barrier_ = true;
  transfer_without_barrier_ = false;
  rop_without_barrier_ = false;  // the Fragments barrier above made it visible
  copy3d_pending_ = false;
  // What an earlier submission sampled or wrote (the previous output pass, the presenter's paint of the same image)
  // is done before this one's draws; the caches forget what the CPU rewrote in this slot's memory.
  dkCmdBufBarrier(cmd, DkBarrier_Fragments,
                  DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors);
  dkCmdBufTiledCacheOp(cmd, DkTiledCacheOp_Disable);
  core_.BindDescriptors();
  ForgetState();
}

void RenderDk::CloseWork() {
  if (!core_.OpenWork()) {
    return;
  }
  EmitPendingSky();  // the deferred sky belongs to this work's pass
  // The fence is released by the 3D engine: a transfer still running on the copy engine is waited for first (the
  // read-backs are read when the fence has passed).
  if (transfer_without_barrier_) {
    TransferBarrier();
    transfer_without_barrier_ = false;
  }
  GpuMark(kGpuEnd);
  core_.FinishWork();
}

void RenderDk::GpuMark(uint32_t category) {
  if (!core_.OpenWork()) {
    return;
  }
  std::vector<uint8_t>& m = marks_[work_ % kSlots];
  // The same category goes on; past the limit the last segment absorbs the rest (the end always fits).
  if (category != kGpuEnd && ((!m.empty() && m.back() == category) || m.size() + 2 > kMarksPerSlot)) {
    return;
  }
  dkCmdBufReportCounter(core_.commands(), DkCounter_Timestamp,
                        core_.GpuQueries() + ((work_ % kSlots) * kMarksPerSlot + m.size()) * 16);
  m.push_back(uint8_t(category));
}

void RenderDk::ReadGpuMarks(uint32_t slot) {
  std::vector<uint8_t>& m = marks_[slot];
  if (m.size() < 2 || m.back() != kGpuEnd) {
    m.clear();
    return;
  }
  const uint8_t* const base = core_.CpuQueries() + size_t(slot) * kMarksPerSlot * 16;
  auto mark = [&](size_t i) {
    uint64_t t = 0;
    std::memcpy(&t, base + i * 16 + 8, sizeof(t));
    return t;
  };
  uint64_t previous = mark(0);
  const uint64_t start = previous;
  for (size_t i = 1; i < m.size(); ++i) {
    const uint64_t t = mark(i);
    if (t >= previous && m[i - 1] < kGpuCategories) {
      gpu_categories_ns_[m[i - 1]] += uint64_t(double(t - previous) * deko::kNsPerUnitGpu);
    }
    previous = t;
  }
  if (previous > start) {
    gpu_ns_ += uint64_t(double(previous - start) * deko::kNsPerUnitGpu);
    ++gpu_jobs_;
  }
  // The GPU idle between the previous work's end and this one's start; longer than 100 ms is a pause, not a gap.
  if (mark_end_previous_ && start > mark_end_previous_) {
    const double gap = double(start - mark_end_previous_) * deko::kNsPerUnitGpu;
    if (gap < 100e6) {
      gpu_categories_ns_[kGpuGapBetweenJobs] += uint64_t(gap);
    }
  }
  mark_end_previous_ = previous;
  m.clear();
}

bool RenderDk::ChangeSlot() {
  ++changes_slot_;
  CloseWork();
  EnsureWork();
  return true;
}

void RenderDk::ForgetState() {
  g_ = Recorded{};
  constants_work_ = UINT64_MAX;
  shared_work_ = UINT64_MAX;
}

void RenderDk::TransferBarrier() {
  dkCmdBufBarrier(core_.commands(), DkBarrier_Full, DkInvalidateFlags_Image);
  ++barriers_;
}

void RenderDk::BeforeTransfer() {
  if (work_3d_without_barrier_) {
    TransferBarrier();  // the draws that wrote the source, and the ones that sampled the destination
    work_3d_without_barrier_ = false;
  }
  transfer_without_barrier_ = true;
}

void RenderDk::Before3D() {
  if (transfer_without_barrier_) {
    // The transfer is done and the texture caches forget the old texels (and ZCULL, if a depth changed).
    dkCmdBufBarrier(core_.commands(), DkBarrier_Full,
                    DkInvalidateFlags_Image | (invalidate_zcull_ ? DkInvalidateFlags_Zcull : 0u));
    ++barriers_;
    transfer_without_barrier_ = false;
    invalidate_zcull_ = false;
    copy3d_pending_ = false;
  } else if (copy3d_pending_) {
    // A 3D copy: what it wrote is sampled from now on, and its source may be written (cleared, drawn on) next.
    dkCmdBufBarrier(core_.commands(), DkBarrier_Fragments,
                    DkInvalidateFlags_Image | (invalidate_zcull_ ? DkInvalidateFlags_Zcull : 0u));
    ++barriers_fragments_;
    copy3d_pending_ = false;
    invalidate_zcull_ = false;
  } else if (invalidate_zcull_) {
    dkCmdBufBarrier(core_.commands(), DkBarrier_None, DkInvalidateFlags_Zcull);
    invalidate_zcull_ = false;
  }
  work_3d_without_barrier_ = true;
  rop_without_barrier_ = true;
}

bool RenderDk::Copy3D(const ImageDk& source, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height,
                        ImageDk& target, uint32_t dx, uint32_t dy, const int32_t* modes_sign,
                        bool bytes_depth) {
  const bool z = target.depth;
  if (!vs_output_valid_ || !(z ? fs_copy_depth_valid_ : fs_copy_color_valid_) ||
      (modes_sign && (z || !fs_copy_sign_valid_)) ||
      (bytes_depth && (z || !source.depth || !fs_bytes_depth_valid_))) {
    return false;
  }
  EnsureWork();
  EmitPendingSky();  // the copy binds other targets
  const deko::Upload ubo = Reserve(256, DK_UNIFORM_BUF_ALIGNMENT);
  if (!ubo) {
    return false;
  }
  const int32_t offset[4] = {int32_t(x0) - int32_t(dx), int32_t(y0) - int32_t(dy), 0, 0};
  std::memcpy(ubo.cpu, offset, sizeof(offset));
  if (modes_sign) {
    std::memcpy(ubo.cpu + sizeof(offset), modes_sign, 4 * sizeof(int32_t));
  }
  const uint32_t slot = View(source, 0x688, z || bytes_depth ? 0 /* RRRR */ : 0x688);
  const uint32_t stencil_slot = bytes_depth ? View(source, 0x688, 0, DkImageFormat_None, true) : 0;
  if (bytes_depth && !stencil_slot) {
    return false;
  }
  DkCmdBuf cmd = core_.commands();
  GpuMark(kGpuCopies);
  if (transfer_without_barrier_) {
    TransferBarrier();  // a copy engine transfer wrote what this reads (or reads what this writes)
    transfer_without_barrier_ = false;
    copy3d_pending_ = false;
    rop_without_barrier_ = false;
  }
  if (rop_without_barrier_ || copy3d_pending_) {
    // The source was drawn (or copied into) since the last barrier: its writes must reach the texture units.
    dkCmdBufBarrier(cmd, DkBarrier_Fragments,
                    DkInvalidateFlags_Image | (invalidate_zcull_ ? DkInvalidateFlags_Zcull : 0u));
    ++barriers_fragments_;
    rop_without_barrier_ = false;
    copy3d_pending_ = false;
    invalidate_zcull_ = false;
  }
  DkImageView view;
  dkImageViewDefaults(&view, &target.image);
  if (z) {
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, &view);
  } else {
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
  }
  const DkViewport vp = {float(dx), float(dy), float(width), float(height), 0.0f, 1.0f};
  const DkScissor scissor = {dx, dy, width, height};
  dkCmdBufSetViewports(cmd, 0, &vp, 1);
  static const DkViewportSwizzle kIdentity = {DkSwizzle_PositiveX, DkSwizzle_PositiveY, DkSwizzle_PositiveZ,
                                                DkSwizzle_PositiveW};
  dkCmdBufSetViewportSwizzles(cmd, 0, &kIdentity, 1);
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  DkRasterizerState rs;
  dkRasterizerStateDefaults(&rs);
  rs.cullMode = DkFace_None;
  DkColorState cs;
  dkColorStateDefaults(&cs);
  DkColorWriteState cws;
  dkColorWriteStateDefaults(&cws);
  if (z) {
    cws.masks = 0;
  }
  DkDepthStencilState ds;
  dkDepthStencilStateDefaults(&ds);
  ds.depthTestEnable = z;
  ds.depthWriteEnable = z;
  ds.depthCompareOp = DkCompareOp_Always;
  ds.stencilTestEnable = false;
  dkCmdBufBindRasterizerState(cmd, &rs);
  dkCmdBufBindColorState(cmd, &cs);
  dkCmdBufBindColorWriteState(cmd, &cws);
  dkCmdBufBindDepthStencilState(cmd, &ds);
  dkCmdBufBindVtxAttribState(cmd, nullptr, 0);
  dkCmdBufBindVtxBufferState(cmd, nullptr, 0);
  const DkShader* shaders[2] = {&vs_output_, z                   ? &fs_copy_depth_
                                             : bytes_depth ? &fs_bytes_depth_
                                             : modes_sign       ? &fs_copy_sign_
                                                                 : &fs_copy_color_};
  dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo.gpu, 256);
  dkCmdBufBindTexture(cmd, DkStage_Fragment, 0, dkMakeTextureHandle(slot, 0));
  if (bytes_depth) {
    dkCmdBufBindTexture(cmd, DkStage_Fragment, 1, dkMakeTextureHandle(stencil_slot, 0));
  }
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  ++copies_3d_;
  copy3d_pending_ = true;
  work_3d_without_barrier_ = true;  // for a copy engine transfer that comes next
  ForgetState();
  return true;
}

deko::Upload RenderDk::Reserve(uint32_t bytes, uint32_t alignment) {
  EnsureWork();
  deko::Upload s = core_.Reserve(bytes, alignment);
  if (!s && bytes + alignment <= (core_.config().mb_upload << 20)) {
    ChangeSlot();
    s = core_.Reserve(bytes, alignment);
  }
  return s;
}

// ---- Images

bool RenderDk::CreateImage(ImageDk& image, DkImageType type, DkImageFormat format, uint32_t width, uint32_t height,
                           uint32_t layers, uint32_t levels, uint32_t flags, const char* what) {
  if (!width || !height || width > 16384 || height > 16384) {
    REXLOG_WARN("[deko3d] {} of {}x{}: impossible size", what, width, height);
    return false;
  }
  DkImageLayoutMaker m;
  dkImageLayoutMakerDefaults(&m, core_.device());
  m.type = type;
  m.flags = flags;
  m.format = format;
  m.dimensions[0] = width;
  m.dimensions[1] = height;
  m.dimensions[2] = type == DkImageType_Cubemap ? 6 : (type == DkImageType_3D ? layers : 1);
  m.mipLevels = std::max(levels, 1u);
  const bool compressed = format >= DkImageFormat_RGB_BC1 && format <= DkImageFormat_RG_BC5_Snorm;
  deko::FixTileSize(m, compressed ? (height + 3) / 4 : height);
  DkImageLayout arrangement;
  dkImageLayoutInitialize(&arrangement, &m);
  const uint64_t bytes = dkImageLayoutGetSize(&arrangement);
  if (bytes >= (1ull << 31)) {
    return false;
  }
  image.memory = core_.ReserveImage(uint32_t(bytes), dkImageLayoutGetAlignment(&arrangement));
  dkImageInitialize(&image.image, &arrangement, image.memory.block, image.memory.offset);
  image.type = type;
  image.format = format;
  image.width = width;
  image.height = height;
  image.layers = type == DkImageType_Cubemap ? 6 : layers;
  image.levels = m.mipLevels;
  image.depth = format == DkImageFormat_Z24S8 || format == DkImageFormat_ZF32_X24S8;
  image.alive = true;
  image.series = ++series_images_;
  return true;
}

void RenderDk::DestroyImage(ImageDk& image) {
  if (!image.alive) {
    return;
  }
  ReleaseDescriptors(image.series);
  core_.ReleaseImageLater(image.memory);
  image = ImageDk{};
}

void RenderDk::PrepareTarget(ImageDk& image) {
  EnsureWork();
  GpuMark(kGpuClears);
  // The values as the game's clears write them: color 0, and depth 1.0 with stencil 0 as RB_DEPTH_CLEAR.
  clear_previous_[image.series] = {image.depth ? uint64_t(0xFFFFFF00u) : 0, drawn_};
  EmitPendingSky();
  Before3D();
  DkCmdBuf cmd = core_.commands();
  const DkImageView view = FullView(image.image);
  const DkScissor scissor = {0, 0, image.width, image.height};
  image.clear_height = image.height;
  image.band_dirty = false;
  image.clear_z = 1.0f;
  image.clear_stencil = 0;
  std::fill(std::begin(image.clear_color), std::end(image.clear_color), 0.0f);
  if (image.depth) {
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, &view);
    dkCmdBufSetScissors(cmd, 0, &scissor, 1);
    dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0xFF, 0);
  } else {
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
    dkCmdBufSetScissors(cmd, 0, &scissor, 1);
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
  }
  ForgetState();
}

// Render target formats: 8_8_8_8 (and its gamma form) as before; Dead Space 2 also draws into 32_FLOAT (its 64x8
// exposure target) and the float and 10-bit formats are mapped the same way. 2_10_10_10_FLOAT has no host
// equivalent with alpha: 16-bit float keeps its range.
bool ColorTargetFormatDk(uint32_t target_format, DkImageFormat& host) {
  switch (target_format) {
    case 0:   // k_8_8_8_8
    case 1:   // k_8_8_8_8_GAMMA
      host = DkImageFormat_RGBA8_Unorm;
      return true;
    case 2:   // k_2_10_10_10
    case 10:  // k_2_10_10_10_AS_10_10_10_10
      host = DkImageFormat_RGB10A2_Unorm;
      return true;
    case 3:   // k_2_10_10_10_FLOAT
    case 12:  // k_2_10_10_10_FLOAT_AS_16_16_16_16
    case 7:   // k_16_16_16_16_FLOAT
      host = DkImageFormat_RGBA16_Float;
      return true;
    case 6:   // k_16_16_FLOAT
      host = DkImageFormat_RG16_Float;
      return true;
    case 14:  // k_32_FLOAT
      host = DkImageFormat_R32_Float;
      return true;
    case 15:  // k_32_32_FLOAT
      host = DkImageFormat_RG32_Float;
      return true;
    default:
      return false;
  }
}

// Resolve (copy destination) formats. 5_6_5 is kept as RGBA8: a resolved texture is sampled from its host image, not
// from guest memory, so only the values matter (Dead Space 2 resolves into 5_6_5 and samples it back).
bool ResolvedFormatDk(uint32_t copy_format, DkImageFormat& host) {
  switch (copy_format) {
    case 6:   // k_8_8_8_8
    case 8:   // k_8_8_8_8_A
    case 50:  // k_8_8_8_8_AS_16_16_16_16
    case 4:   // k_5_6_5
      host = DkImageFormat_RGBA8_Unorm;
      return true;
    case 7:   // k_2_10_10_10
    case 54:  // k_2_10_10_10_AS_16_16_16_16
      host = DkImageFormat_RGB10A2_Unorm;
      return true;
    case 31:  // k_16_16_FLOAT
      host = DkImageFormat_RG16_Float;
      return true;
    case 32:  // k_16_16_16_16_FLOAT
      host = DkImageFormat_RGBA16_Float;
      return true;
    case 36:  // k_32_FLOAT
      host = DkImageFormat_R32_Float;
      return true;
    case 37:  // k_32_32_FLOAT
      host = DkImageFormat_RG32_Float;
      return true;
    default:
      return false;
  }
}

ImageDk* RenderDk::ColorTarget(uint32_t base, uint32_t format, uint32_t pitch) {
  if (!pitch) {
    Reject(7, "render target with pitch 0");
    return nullptr;
  }
  const uint64_t key = (uint64_t(base) << 20) | (uint64_t(format) << 16) | pitch;
  if (auto it = targets_.find(key); it != targets_.end()) {
    return &it->second;
  }
  // DAO_SWAP_COLOR=0: keep oversized square target heights (disables zero-copy color target swaps).
  static const bool swap_color = [] {
    const char* e = std::getenv("DAO_SWAP_COLOR");
    return !(e && e[0] == '0');
  }();
  // Match 1280x720 and 640x360 resolved sizes so whole-target resolves can swap images in 0.00 ms.
  const uint32_t height = (swap_color && pitch == 1280) ? 720u
                        : (swap_color && pitch == 640)  ? 360u
                        : std::min(kHeightMaxTarget, std::max<uint32_t>(720, (pitch + 15) & ~15u));
  ImageDk image;
  DkImageFormat host_format = DkImageFormat_RGBA8_Unorm;
  if (!ColorTargetFormatDk(format, host_format)) {
    Reject(100 + format, "render target format not supported yet");
    return nullptr;
  }
  uint32_t flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
  if (REXCVAR_GET(nfsmw_dk_compression_color) && host_format == DkImageFormat_RGBA8_Unorm) {
    flags |= DkImageFlags_HwCompression;
  }
  if (!CreateImage(image, DkImageType_2D, host_format, pitch, height, 1, 1, flags, "color target")) {
    Reject(8, "could not create a render target");
    return nullptr;
  }
  REXLOG_INFO("[deko3d] render target base {:03X}, format {}, {}x{}", base, format, pitch, height);
  ImageDk& fresh = targets_.emplace(key, image).first->second;
  PrepareTarget(fresh);
  return &fresh;
}

ImageDk* RenderDk::DepthTarget(uint32_t base, uint32_t format, uint32_t pitch) {
  if (!pitch) {
    Reject(11, "no depth target (pitch 0)");
    return nullptr;
  }
  const uint64_t key = (uint64_t(base) << 20) | (uint64_t(format) << 16) | pitch;
  if (auto it = depths_.find(key); it != depths_.end()) {
    return &it->second;
  }
  static const bool lazy_depth = [] {
    const char* e = std::getenv("DAO_LAZY_DEPTH");
    return !(e && e[0] == '0');
  }();
  const uint32_t height = (lazy_depth && pitch == 1280)
                              ? 720u
                              : std::min(kHeightMaxTarget, std::max<uint32_t>(720, (pitch + 15) & ~15u));
  ImageDk image;
  // Both guest depth formats (24-bit fixed and float) as D24S8, as the Vulkan path does on the console. No
  // compression: untested on deko3d, and copies broke it on nouveau (HowToDeko3d.md, section 5.10).
  static const uint32_t flags_z =
      DkImageFlags_UsageRender | (REXCVAR_GET(nfsmw_dk_compression_depth) ? DkImageFlags_HwCompression : 0u);
  if (!CreateImage(image, DkImageType_2D, DkImageFormat_Z24S8, pitch, height, 1, 1, flags_z, "depth target")) {
    Reject(12, "could not create a depth target");
    return nullptr;
  }
  REXLOG_INFO("[deko3d] depth target base {:03X}, format {}, {}x{}", base, format, pitch, height);
  ImageDk& fresh = depths_.emplace(key, image).first->second;
  PrepareTarget(fresh);
  return &fresh;
}

RenderDk::Resolved* RenderDk::GetResolved(uint32_t base, uint32_t width, uint32_t height, uint32_t format,
                                              bool swap_rb, bool depth) {
  if (!width || !height) {
    Reject(9, "copy to a texture of size 0");
    return nullptr;
  }
  DkImageFormat host_format = DkImageFormat_Z24S8;
  if (!depth && !ResolvedFormatDk(format, host_format)) {
    host_format = DkImageFormat_RGBA8_Unorm;  // a depth copy's or an unknown guest format: as before
  }
  ++usage_resolved_;
  if (auto it = resolved_.find(base); it != resolved_.end()) {
    Resolved& r = it->second;
    if (r.image.width == width && r.image.height == height && r.image.format == host_format) {
      if (r.guest_format != format || r.image.swap_rb != swap_rb) {
        ++textures_generation_;  // changes the swizzle it is sampled with
      }
      r.guest_format = format;
      r.image.swap_rb = swap_rb;
      r.usage = usage_resolved_;
      return &r;
    }
    // Another size or format at the same address: this one is kept for its own size (resolved_other_), and the
    // one of the new size, if it was kept, comes back without being created again.
    if (front_buffer_.pending && front_buffer_.resolved == &r) {
      front_buffer_.pending = false;  // it moves: nothing to copy into
    }
    if (lazy_depth_.pending && lazy_depth_.resolved == &r) {
      lazy_depth_.pending = false;
    }
    const auto old = std::make_tuple(base, r.image.width, r.image.height, uint32_t(r.image.format));
    if (auto o = resolved_other_.find(old); o != resolved_other_.end()) {
      DestroyImage(o->second.image);
      resolved_other_.erase(o);
    }
    const auto fresh = std::make_tuple(base, width, height, uint32_t(host_format));
    for (;;) {
      // Room for the old one: the least recently used other size goes (never the one about to come back).
      uint32_t from_base = 0;
      auto minus_used = resolved_other_.end();
      for (auto o = resolved_other_.lower_bound(std::make_tuple(base, 0u, 0u, 0u));
           o != resolved_other_.end() && std::get<0>(o->first) == base; ++o) {
        ++from_base;
        if (o->first != fresh && (minus_used == resolved_other_.end() || o->second.usage < minus_used->second.usage)) {
          minus_used = o;
        }
      }
      if (from_base < kOtherPerBase || minus_used == resolved_other_.end()) {
        break;
      }
      DestroyImage(minus_used->second.image);
      resolved_other_.erase(minus_used);
    }
    resolved_other_.emplace(old, std::move(r));
    resolved_.erase(it);
    ShadowMinResolvedWritten(base);
    if (auto o = resolved_other_.find(fresh); o != resolved_other_.end()) {
      Resolved back = std::move(o->second);
      resolved_other_.erase(o);
      back.guest_format = format;
      back.image.swap_rb = swap_rb;
      back.usage = usage_resolved_;
      ++textures_generation_;  // that address is sampled from this image again
      return &resolved_.emplace(base, std::move(back)).first->second;
    }
  }
  Resolved r;
  // Match render targets' flags (including HwCompression) so resolves without copy can swap images cleanly.
  uint32_t flags =
      depth ? DkImageFlags_UsageRender |
                        (REXCVAR_GET(nfsmw_dk_compression_depth) ? DkImageFlags_HwCompression : 0u)
                  : DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
  if (!depth && REXCVAR_GET(nfsmw_dk_compression_color) && host_format == DkImageFormat_RGBA8_Unorm) {
    flags |= DkImageFlags_HwCompression;
  }
  if (!CreateImage(r.image, DkImageType_2D, host_format, width, height, 1, 1, flags, "resolved texture")) {
    Reject(10, "could not create a resolved texture");
    return nullptr;
  }
  r.guest_format = format;
  r.usage = usage_resolved_;
  r.image.swap_rb = swap_rb;
  // Cleared once: a resolve that covers only part of it (a sub-rectangle, a narrower one) left the rest as whatever
  // the memory held, sampled as colored noise.
  r.image.clear_z = 1.0f;
  r.image.clear_stencil = 0;
  std::fill(std::begin(r.image.clear_color), std::end(r.image.clear_color), 0.0f);
  r.image.clear_pending = true;
  DoPendingClear(r.image);
  REXLOG_INFO("[deko3d] resolved texture at {:08X}, {}x{}, format {}{}", base, width, height, format,
              depth ? " (depth)" : "");
  ++textures_generation_;  // that address is now sampled from the resolved texture
  return &resolved_.emplace(base, std::move(r)).first->second;
}

uint32_t RenderDk::ResolvedWidth(uint32_t base, int32_t x0, uint32_t resolve_width, uint32_t pitch,
                                 uint32_t height) const {
  if (!(x0 == 0 && resolve_width < pitch && resolve_width + 32 > pitch)) {
    return pitch;
  }
  if (const auto it = resolved_.find(base);
      it != resolved_.end() && it->second.image.width == pitch && it->second.image.height == height) {
    return pitch;
  }
  const auto o = resolved_other_.lower_bound(std::make_tuple(base, pitch, height, 0u));
  if (o != resolved_other_.end() && std::get<0>(o->first) == base && std::get<1>(o->first) == pitch &&
      std::get<2>(o->first) == height) {
    return pitch;
  }
  return resolve_width;
}

const ImageDk* RenderDk::ResolvedTexture(uint32_t address, uint32_t width, uint32_t height) {
  NoteSampled(address);
  if (lazy_depth_.pending && address == lazy_depth_.base && lazy_depth_.depth &&
      (!width || width == lazy_depth_.depth->width) && (!height || height == lazy_depth_.depth->height)) {
    return lazy_depth_.depth;
  } else if (lazy_depth_stale_ && address == lazy_depth_stale_) {
    lazy_depth_stale_ = 0;
    if (!lazy_depth_must_copy_) {
      lazy_depth_must_copy_ = true;
      REXLOG_WARN("[deko3d] lazy depth: {:08X} sampled after depth write; materializing before writes from now on",
                  address);
    }
  }
  if (front_buffer_.pending && address == front_buffer_.base) {
    MaterializeFrontBuffer();  // a draw samples the front buffer: it gets the copy now
  } else if (front_buffer_stale_ && address == front_buffer_stale_) {
    // Painted from its target and sampled afterwards: the texture holds an older frame. Copies from now on.
    front_buffer_stale_ = 0;
    if (!front_buffer_off_) {
      front_buffer_off_ = true;
      REXLOG_WARN("[deko3d] lazy front buffer: a draw samples the front buffer {:08X} after the Swap; it is always copied "
                  "from now on",
                  address);
    }
  }
  const auto it = resolved_.find(address);
  const bool current = it != resolved_.end() && it->second.written;
  // A fetch of another size than the address's last resolve: the image of its size, if one was kept.
  if (width && height && (!current || it->second.image.width != width || it->second.image.height != height)) {
    for (auto o = resolved_other_.lower_bound(std::make_tuple(address, width, height, 0u));
         o != resolved_other_.end() && std::get<0>(o->first) == address && std::get<1>(o->first) == width &&
         std::get<2>(o->first) == height;
         ++o) {
      if (o->second.written) {
        o->second.usage = ++usage_resolved_;
        return &o->second.image;
      }
    }
  }
  return current ? &it->second.image : nullptr;
}

// ---- Copies (resolve and clear)

bool RenderDk::Reject(uint32_t cause, const char* text) {
  ++rejected_;
  ++causes_[cause];
  Warn(cause, text);
  return false;
}

void RenderDk::Warn(uint32_t cause, const char* text) {
  if (warned_.emplace(cause, true).second) {
    REXLOG_WARN("[deko3d] {} (cause {})", text, cause);
  }
}

// The copy rectangle, as the Vulkan path computes it (nfsmw_native_targets.cpp, Rect).
bool RenderDk::Rect(const CopyRegs& reg, uint32_t pitch, int32_t& x0, int32_t& y0, int32_t& x1,
                          int32_t& y1) {
  const uint32_t type = reg.fetch_vertices[0] & 0x3;
  const uint32_t address = reg.fetch_vertices[0] >> 2;
  const auto order = static_cast<xenos::Endian>(reg.fetch_vertices[1] & 0x3);
  const uint32_t size = (reg.fetch_vertices[1] >> 2) & 0xFFFFFF;
  if (type != uint32_t(xenos::FetchConstantType::kVertex) || size != 3 * 2) {
    return Reject(5, "copy vertices in an unsupported format");
  }
  const uint8_t* vertices = memory_->TranslatePhysical(address * 4);
  const float half_pixel = (reg.pa_its_vtx_cntl & 0x1) == uint32_t(xenos::PixelCenter::kD3DZero) ? 0.5f : 0.0f;
  int32_t fixed[6];
  for (int i = 0; i < 6; ++i) {
    float value;
    std::memcpy(&value, vertices + i * 4, sizeof(value));
    fixed[i] = Fixed16p8(xenos::GpuSwap(value, order) + half_pixel);
  }
  x0 = (std::min({fixed[0], fixed[2], fixed[4]}) + 127) >> 8;
  y0 = (std::min({fixed[1], fixed[3], fixed[5]}) + 127) >> 8;
  x1 = (std::max({fixed[0], fixed[2], fixed[4]}) + 127) >> 8;
  y1 = (std::max({fixed[1], fixed[3], fixed[5]}) + 127) >> 8;
  const int32_t x_offset = SignExtend15(reg.pa_sc_window_offset & 0x7FFF);
  const int32_t y_offset = SignExtend15((reg.pa_sc_window_offset >> 16) & 0x7FFF);
  if ((reg.pa_its_sc_mode_cntl >> 16) & 0x1) {  // vtx_window_offset_enable
    x0 += x_offset;
    y0 += y_offset;
    x1 += x_offset;
    y1 += y_offset;
  }
  int32_t left = int32_t(reg.pa_sc_window_scissor_tl & 0x3FFF);
  int32_t up = int32_t((reg.pa_sc_window_scissor_tl >> 16) & 0x3FFF);
  int32_t right = int32_t(reg.pa_sc_window_scissor_br & 0x3FFF);
  int32_t down = int32_t((reg.pa_sc_window_scissor_br >> 16) & 0x3FFF);
  if (!((reg.pa_sc_window_scissor_tl >> 31) & 0x1)) {  // window_offset_disable
    left += x_offset;
    up += y_offset;
    right += x_offset;
    down += y_offset;
  }
  left = std::max(left, 0);
  up = std::max(up, 0);
  right = std::max(right, left);
  down = std::max(down, up);
  x0 = std::clamp(x0, left, right);
  y0 = std::clamp(y0, up, down);
  x1 = std::clamp(x1, left, right);
  y1 = std::clamp(y1, up, down);
  x0 &= ~int32_t(7);  // D3D9 aligns to 8 (kResolveAlignmentPixels)
  y0 &= ~int32_t(7);
  x1 = (x1 + 7) & ~int32_t(7);
  y1 = (y1 + 7) & ~int32_t(7);
  const int32_t pitch_aligned = int32_t(pitch & ~uint32_t(7));
  x0 = std::min(x0, pitch_aligned);
  x1 = std::min(x1, pitch_aligned);
  if (x0 >= x1 || y0 >= y1) {
    return Reject(6, "empty copy rect");
  }
  return true;
}

bool RenderDk::CopyIsDead(uint32_t base, uint32_t texels, uint64_t* out_key) {
  static constexpr uint32_t kFramesDead = 120;  // never sampled for this many frames running
  if (out_key) {
    *out_key = 0;
  }
  if (texels < 256 * 256) {
    return false;
  }
  DeadWatch* w = nullptr;
  for (DeadWatch& d : dead_watch_) {
    w = d.base == base ? &d : w;
  }
  if (!w) {
    if (dead_watch_.size() >= 8) {
      return false;
    }
    w = &dead_watch_.emplace_back();
    w->base = base;
  }
  if (w->frame != frame_) {
    w->count_previous = w->frame + 1 == frame_ ? w->ordinal : 0;  // the frame's shape: its copies here
    w->frame = frame_;
    w->ordinal = 0;
  }
  // The previous copy here is judged now: was it sampled before this one overwrites it?
  if (w->has_last) {
    DeadCopy& last = dead_copies_[w->last_key];
    if (!w->sampled) {
      ++last.streak;
    } else {
      last.streak = 0;
      if (w->last_skipped && !last.banned) {
        last.banned = true;
        REXLOG_WARN("[deko3d] copy {} of the frame to {:08X} was skipped but is sampled: always done from now on",
                    w->last_key & 0xFFFF, base);
      }
    }
  }
  const uint64_t key = (uint64_t(base) << 32) | (uint64_t(std::min(w->count_previous, 0xFFFFu)) << 16) |
                       std::min(w->ordinal++, 0xFFFFu);
  if (out_key) {
    *out_key = key;
  }
  if (dead_copies_.size() > 4096) {
    dead_copies_.clear();  // shapes come and go with scenes
  }
  const DeadCopy& now = dead_copies_[key];
  const bool dead = !now.banned && now.streak >= kFramesDead;
  w->has_last = true;
  w->last_key = key;
  w->last_skipped = dead;
  w->sampled = false;
  return dead;
}

uint64_t RenderDk::CopyCounters() const {
  return clears_ + bands_completed_ + restores_;  // depth copies, clears and swaps leave color targets alone
}

bool RenderDk::TargetHoldsResolved(const ImageDk& target, uint32_t base) {
  const auto it = resolved_.find(base);
  if (it == resolved_.end() || !it->second.written || target.clear_pending || target.band_dirty ||
      target.contents_invalid) {
    return false;
  }
  const Resolved& r = it->second;
  const uint64_t whole = (uint64_t(r.image.width) << 16) | r.image.height;
  return r.last_copy[0] == target.series && r.last_copy[1] == target.drawn_at && r.last_copy[2] == whole &&
         r.last_copy[3] == 0 && r.last_copy[4] == r.image.version && r.last_copy[5] == CopyCounters();
}

bool RenderDk::TargetHoldsResolvedDepth(const ImageDk& depth, uint32_t base) {
  if (lazy_depth_.pending && lazy_depth_.depth == &depth && lazy_depth_.base == base && !depth.clear_pending &&
      !depth.band_dirty && !depth.contents_invalid) {
    return true;
  }
  const auto it = resolved_.find(base);
  if (it == resolved_.end() || !it->second.written || !it->second.image.depth || depth.clear_pending ||
      depth.band_dirty || depth.contents_invalid) {
    return false;
  }
  const Resolved& r = it->second;
  const uint64_t whole = (uint64_t(r.image.width) << 16) | r.image.height;
  return r.last_copy[0] == depth.series && r.last_copy[1] == depth.drawn_at && r.last_copy[2] == whole &&
         r.last_copy[3] == 0 && r.last_copy[4] == r.image.version &&
         r.last_copy[5] == (clears_depth_ + bands_completed_ + restores_);
}

bool RenderDk::Copy(const CopyRegs& reg) {
  EnsureWork();
  EmitPendingSky();  // a resolve reads the pass's target: the deferred sky goes in first
  const uint32_t control = reg.rb_copy_control;
  const uint32_t source = control & 0x7;
  bool erase_color = (control >> 8) & 0x1;
  const uint32_t command = (control >> 20) & 0x3;
  const bool copy =
      command == uint32_t(xenos::CopyCommand::kRaw) || command == uint32_t(xenos::CopyCommand::kConvert);
  const uint32_t pitch = reg.rb_surface_info & 0x3FFF;
  if (source >= xenos::kMaxColorRenderTargets) {
    // From depth (IsClearingColor: a depth source clears no color).
    if (copy) {
      DepthCopy(reg, pitch, (control >> 9) & 0x1);
    }
    if ((control >> 9) & 0x1) {
      ClearDepth(reg, pitch);
    }
    return true;
  }
  const uint32_t info_color = reg.rb_color_info[source];
  const uint32_t format_color = (info_color >> 16) & 0xF;
  DkImageFormat color_host_format;
  if (!ColorTargetFormatDk(format_color, color_host_format)) {
    return Reject(100 + format_color, "render target format not supported yet");
  }
  int32_t x0, y0, x1, y1;
  if (!Rect(reg, pitch, x0, y0, x1, y1)) {
    return false;
  }
  ImageDk* render_target = ColorTarget(info_color & 0xFFF, format_color, pitch);
  if (!render_target) {
    return false;
  }
  if (dumping_) {
    REXLOG_INFO("[deko3d] dump copy: target {:03X} pitch {} rect {},{}-{},{} window offset {:08X} to {:08X} "
                "pitch {:08X} info {:08X} control {:08X}",
                info_color & 0xFFF, pitch, x0, y0, x1, y1, reg.pa_sc_window_offset, reg.rb_copy_dest_base,
                reg.rb_copy_dest_pitch, reg.rb_copy_dest_info, control);
  }
  DkCmdBuf cmd = core_.commands();
  if (copy) {
    const uint32_t info_target = reg.rb_copy_dest_info;
    const uint32_t target_format = (info_target >> 7) & 0x3F;
    Resolved* resolved = nullptr;
    uint32_t dx = 0, dy = 0;
    uint32_t base_resolved = 0;
    // A copy into one slice of a 3D or array texture (copy_dest_array, the slice in bits 4-6): Dead Space 2 builds its
    // 32x32x32 color grading LUT that way every frame, 8 slices per destination base. Each slice is kept as a
    // resolved texture at base + slice * slice size, so the volume's slices have consecutive keys (textures.cpp puts
    // them together as a 3D image). Only whole slices from the origin.
    const bool layer = (info_target >> 3) & 0x1;
    if (layer && ((x0 & 31) || (y0 & 31))) {
      Reject(3, "copy to a layer of a 3D or array texture from an offset rect: not yet");
    } else if (DkImageFormat copy_format; !ResolvedFormatDk(target_format, copy_format)) {
      Reject(200 + target_format, "copy format not supported yet");
    } else {
      const uint32_t pitch_target = reg.rb_copy_dest_pitch & 0x3FFF;
      const uint32_t target_height = (reg.rb_copy_dest_pitch >> 16) & 0x3FFF;
      // The rectangle lands at its own position in the texture at the copy's base. The emulation (GetResolveInfo)
      // moves the base to the 32-texel tile that holds the rectangle, which in guest memory is the same bytes; here
      // textures are images keyed by base, so that made another texture the game never samples (Dead Space 2 resolves
      // a sub-rectangle of its 640x360 blur target in the boss fight: the real texture kept garbage).
      uint32_t base = reg.rb_copy_dest_base;
      if (layer) {
        base += ((info_target >> 4) & 0x7) * pitch_target * target_height * 4;
      }
      dx = uint32_t(x0);
      dy = uint32_t(y0);
      base_resolved = base & 0x1FFFFFFF;
      // The copy destination gives the texture's pitch (a multiple of 32 texels) and its real height, not its width.
      // A resolve from the left edge that is narrower than the pitch by less than 32 texels is the whole texture and
      // the rest is padding: the texture is created at that width, or it is sampled across the padding too (with
      // nfsmw_resolucion_interna = scene_960x540 the 240-wide bloom lived in a 256-wide texture and the bloom,
      // shadows and reflections came out shifted to the left). At 1280x720 every resolved width is a multiple of 32.
      // Dead Space 2's final fight resolves boxes around its ghosts from the left edge (0 to 1264) into its full-size
      // textures: made 1264 wide, they went into an image of their own while the shaders, fetching 1280x720, read the
      // older full one (the scene, the ghost and its mask from another box). ResolvedWidth keeps those in the full one.
      const uint32_t resolve_width = uint32_t(x1 - x0);
      uint32_t texture_width = ResolvedWidth(base & 0x1FFFFFFF, x0, resolve_width, pitch_target, target_height);
      uint32_t texture_height = target_height;
      if (!layer) {
        TileBase(reg, target_format, texture_width, pitch_target, base, dy, texture_height);
      }
      base_resolved = base & 0x1FFFFFFF;
      resolved = GetResolved(base & 0x1FFFFFFF, texture_width, texture_height, target_format,
                                 (info_target >> 24) & 0x1, false);
    }
    if (resolved) {
      const uint32_t requested_width = std::min(uint32_t(x1 - x0), render_target->width - uint32_t(x0));
      const uint32_t requested_height = std::min(uint32_t(y1 - y0), render_target->height - uint32_t(y0));
      const uint32_t fits_width = resolved->image.width > dx ? resolved->image.width - dx : 0;
      const uint32_t fits_height = resolved->image.height > dy ? resolved->image.height - dy : 0;
      const uint32_t width = std::min(requested_width, fits_width);
      const uint32_t height = std::min(requested_height, fits_height);
      // A scene larger than its resolved texture (an internal resolution above the front buffer's) is shrunk with
      // a linear blit, as the Vulkan path does; otherwise it is copied texel for texel.
      const bool shrink = fits_width && fits_height &&
                           (requested_width * 4 >= fits_width * 5 || requested_height * 4 >= fits_height * 5);
      // nfsmw_native_front_buffer_lazy: the whole scene to the front buffer of the last Swap, not read back.
      const int32_t max_read = REXCVAR_GET(nfsmw_native_read_resolved_texels);
      const bool reads = max_read > 0 && uint64_t(width) * height <= uint64_t(max_read);
      const bool front_buffer_lazy = REXCVAR_GET(nfsmw_native_front_buffer_lazy);  // read each time: the game can switch it (ds2 safe mode)
      const bool front_buffer = front_buffer_lazy && !front_buffer_off_ && base_resolved == last_front_buffer_ && !shrink &&
                           !reads && x0 == 0 && y0 == 0 && dx == 0 && dy == 0 && width == resolved->image.width &&
                           height == resolved->image.height;
      // What the resolve reads must be there: restore if swapped away, grow useful area, flush pending clear/band.
      RestoreContents(*render_target, true);
      if (y1 > 0) {
        render_target->used_height =
            std::max(render_target->used_height, std::min(uint32_t(y1), render_target->height));
      }
      // Same source, rect and destination, with no draw into the target and no clear or restore since.
      const std::array<uint64_t, 6> copy_key = {
          render_target->series, render_target->drawn_at,
          (uint64_t(uint32_t(x0)) << 48) | (uint64_t(uint32_t(y0)) << 32) | (uint64_t(width) << 16) | height,
          (uint64_t(dx) << 32) | dy, resolved->image.version,
          CopyCounters()};
      const bool repeated = !front_buffer && !reads && !shrink && !render_target->clear_pending &&
                            !render_target->band_dirty && resolved->written && !resolved->last_copy_skipped &&
                            copy_key == resolved->last_copy;
      note_skip_base_ = 0;
      uint64_t swap_key = 0;
      const bool dead = !front_buffer && !reads && !shrink && CopyIsDead(base_resolved, width * height, &swap_key);
      DoPendingClear(*render_target);
      FullBand(*render_target, uint32_t(std::max(y1, 0)), false, 0);
      static const bool swap_color = [] {
        const char* e = std::getenv("DAO_SWAP_COLOR");
        return !(e && e[0] == '0');
      }();
      const bool swap_eligible =
          (render_target->width == 640 && render_target->height == 360) ||
          (render_target->width == 1280 && render_target->height == 720 && (swap_key & 0xFFFFu) >= 1u);
      const bool can_swap_color = swap_color && swap_key && swap_eligible && !swap_banned_.count(swap_key) &&
                                  REXCVAR_GET(nfsmw_native_resolver_without_copy) && !front_buffer &&
                                  !reads && !shrink && !dumping_ && x0 == 0 && y0 == 0 && dx == 0 && dy == 0 &&
                                  width == render_target->width && height == render_target->height &&
                                  resolved->image.width == render_target->width &&
                                  resolved->image.height == render_target->height &&
                                  resolved->image.format == render_target->format &&
                                  !(front_buffer_.pending && front_buffer_.target == render_target);
      if (repeated) {
        ++copies_repeated_;
      } else if (dead) {
        // Not copied; as far as reloads go the texture holds the target (TargetHoldsResolved),
        // but last_copy_skipped prevents a later real (non-dead) copy from being skipped as repeated.
        ++copies_dead_;
        resolved->written = true;
        resolved->last_copy_skipped = true;
        resolved->last_copy = copy_key;
      } else if (front_buffer && uint32_t(x0) < render_target->width && width && height) {
        if (front_buffer_.pending && front_buffer_.base != base_resolved) {
          MaterializeFrontBuffer();
        }
        front_buffer_ = {true, base_resolved, render_target, resolved, width, height};
        front_buffer_stale_ = 0;
        resolved->written = true;
        resolved->last_copy_skipped = false;
        ++resolved->image.version;
        ShadowMinResolvedWritten(base_resolved);
        ++front_saved_;
      } else if (can_swap_color) {
        SwapImages(*render_target, resolved->image);
        render_target->contents_invalid = !erase_color;
        render_target->resolved_base = base_resolved;
        render_target->swap_key = swap_key;
        copy3d_pending_ = true;  // invalidate texture cache before the swapped image is sampled
        resolved->written = true;
        resolved->last_copy_skipped = false;
        ++resolved->image.version;
        resolved->last_copy = copy_key;
        resolved->last_copy[4] = resolved->image.version;
        ShadowMinResolvedWritten(base_resolved);
      } else if (uint32_t(x0) < render_target->width && uint32_t(y0) < render_target->height && width && height) {
        const DkImageView source_view = FullView(render_target->image);
        const DkImageView view_target = FullView(resolved->image.image);
        // On the 3D engine, except the shrink (a linear blit) and the small resolves the game reads back (their
        // read-back is a copy engine transfer: both go there, one after the other, with no barrier between).
        if (shrink || reads ||
            !Copy3D(*render_target, uint32_t(x0), uint32_t(y0), width, height, resolved->image, dx, dy)) {
          GpuMark(kGpuCopies);
          BeforeTransfer();
          if (shrink) {
            const DkImageRect a = {uint32_t(x0), uint32_t(y0), 0, requested_width, requested_height, 1};
            const DkImageRect b = {dx, dy, 0, fits_width, fits_height, 1};
            dkCmdBufBlitImage(cmd, &source_view, &a, &view_target, &b, DkBlitFlag_FilterLinear, 0);
          } else {
            const DkImageRect a = {uint32_t(x0), uint32_t(y0), 0, width, height, 1};
            const DkImageRect b = {dx, dy, 0, width, height, 1};
            dkCmdBufCopyImage(cmd, &source_view, &a, &view_target, &b, 0);
          }
        }
        resolved->written = true;
        resolved->last_copy_skipped = false;
        ++resolved->image.version;
        resolved->last_copy = copy_key;
        resolved->last_copy[4] = resolved->image.version;
        ShadowMinResolvedWritten(base_resolved);
        ++copies_;
        if (dumping_) {
          DumpResolved(resolved->image, base_resolved, resolved->guest_format);
        }
        if (shrink) {
          ReadResolved(reg, resolved->image, x0, y0, dx, dy, fits_width, fits_height);
        } else {
          ReadResolved(reg, resolved->image, x0, y0, dx, dy, width, height);
        }
        ForgetState();
      }
    }
  }
  // nfsmw_native_skip_clears_repeated: the target already holds that value and nothing has been drawn since.
  const bool skip_repeated = REXCVAR_GET(nfsmw_native_skip_clears_repeated);  // read each time: the game can switch it (ds2 safe mode)
  if (erase_color && skip_repeated) {
    const uint64_t value = uint64_t(reg.rb_color_clear) | (uint64_t(reg.rb_color_clear_lo) << 32);
    const auto it = clear_previous_.find(render_target->series);
    if (it != clear_previous_.end() && it->second.draws == drawn_ && it->second.value == value) {
      ++clears_skipped_;
      erase_color = false;
    }
  }
  if (erase_color && render_target->contents_invalid && render_target->width == 640 && render_target->height == 360 &&
      x0 == 0 && y0 == 0 && x1 == 640 && y1 >= 352) {
    // 640x352 is 11 EDRAM tiles on a 640x360 bloom target: clear all 360 rows instead of restoring 360 rows first.
    y1 = 360;
  }
  if (erase_color && PartialRect(*render_target, x0, y0, x1, y1)) {
    RestoreContents(*render_target, false);
    // Only the copy's rectangle (Direct3D's clear with its own box): the rest of the target keeps what it has.
    const uint64_t value = uint64_t(reg.rb_color_clear) | (uint64_t(reg.rb_color_clear_lo) << 32);
    float color[4];
    for (uint32_t j = 0; j < 4; ++j) {
      color[j] = float((value >> (j * 8)) & 0xFF) * (1.0f / 255.0f);
    }
    ClearRect(*render_target, x0, y0, x1, y1, color, 0.0f, 0);
    ++clears_;
    erase_color = false;
  }
  if (erase_color) {
    render_target->contents_invalid = false;
    const uint64_t value = uint64_t(reg.rb_color_clear) | (uint64_t(reg.rb_color_clear_lo) << 32);
    clear_previous_[render_target->series] = {value, drawn_};
    for (uint32_t j = 0; j < 4; ++j) {
      render_target->clear_color[j] = float((value >> (j * 8)) & 0xFF) * (1.0f / 255.0f);
    }
    // Done when the target is next bound (BeginPass), resolved or painted, not now: the front buffer may still be
    // painted from it, and a later clear makes this one unnecessary.
    render_target->clear_pending = true;
    ++clears_;
    const bool defer = REXCVAR_GET(nfsmw_dk_clear_color_deferred);  // read each time: the game can switch it (ds2 safe mode)
    if (defer) {
      ++clears_deferred_;
      // The target may be bound in the current pass, and a draw with the same targets does not bind them again: the
      // pass ends here so the next draw goes through BeginPass, which does the clear. Without it the clear waited for
      // the resolve and wiped what had been drawn since (Dead Space 2's decompression scene: some particles bind the
      // G-buffer before its clear, then the whole G-buffer pass was cleared away at its resolve).
      g_.pass_valid = false;
    } else {
      DoPendingClear(*render_target);
    }
  }
  if ((control >> 9) & 0x1) {
    ClearDepth(reg, pitch);
  }
  return true;
}

void RenderDk::ClearDepth(const CopyRegs& reg, uint32_t pitch) {
  const uint32_t info = reg.rb_depth_info;
  ImageDk* depth = DepthTarget(info & 0xFFF, (info >> 16) & 0x1, pitch);
  if (!depth) {
    return;
  }
  if (lazy_depth_.pending && lazy_depth_.depth == depth) {
    lazy_depth_.pending = false;
    ++textures_generation_;
  }
  lazy_depth_stale_ = 0;
  ShadowMinBeforeErase(*depth);
  const bool only_stencil = (reg.rb_copy_control & kCopyOnlyStencil) != 0;
  if (int32_t x0, y0, x1, y1; Rect(reg, pitch, x0, y0, x1, y1) &&
                              (only_stencil || PartialRect(*depth, x0, y0, x1, y1))) {
    // Only the copy's rectangle, as for color (Copy); a stencil-only clear that way too, whatever its size.
    ClearRect(*depth, x0, y0, x1, y1, nullptr, float(reg.rb_depth_clear >> 8) / 16777215.0f,
                     uint8_t(reg.rb_depth_clear & 0xFF), only_stencil);
    ++clears_depth_;
    return;
  }
  depth->contents_invalid = false;  // cleared: what a swap took away is no longer needed
  const bool skip_repeated = REXCVAR_GET(nfsmw_native_skip_clears_repeated);  // read each time: the game can switch it (ds2 safe mode)
  ClearState& previous = clear_previous_[depth->series];
  if (skip_repeated && previous.draws == drawn_ && previous.value == reg.rb_depth_clear) {
    ++clears_skipped_;
    return;
  }
  previous = {reg.rb_depth_clear, drawn_};
  ++clears_depth_;
  depth->clear_z = float(reg.rb_depth_clear >> 8) / 16777215.0f;
  depth->clear_stencil = uint8_t(reg.rb_depth_clear & 0xFF);
  depth->clear_pending = true;
  const bool defer = REXCVAR_GET(nfsmw_dk_clear_z_deferred);  // read each time: the game can switch it (ds2 safe mode)
  if (defer) {
    ++clears_deferred_;  // done when the target is next bound (BeginPass), copied or swapped
    g_.pass_valid = false;  // even if it is bound now (see Copy)
    return;
  }
  DoPendingClear(*depth);
}

void RenderDk::DoPendingClear(ImageDk& target) {
  if (!target.clear_pending) {
    return;
  }
  BeforeTargetChange(&target);
  target.clear_pending = false;
  EnsureWork();
  EmitPendingSky();
  Before3D();
  GpuMark(kGpuClears);
  const DkImageView view = FullView(target.image);
  if (target.depth) {
    dkCmdBufBindRenderTargets(core_.commands(), nullptr, 0, &view);
  } else {
    dkCmdBufBindRenderTarget(core_.commands(), &view, nullptr);
  }
  ClearRows(target, 0, 0, ClearHeight(target));
  ForgetState();
}

void RenderDk::MakeDepthBytes(const ImageDk& depth, uint32_t base, const ImageDk& resolved, int32_t x0,
                                     int32_t y0, uint32_t width, uint32_t height, uint32_t dx, uint32_t dy) {
  DepthBytes& b = bytes_depth_[base];
  b.version = UINT64_MAX;
  const bool fresh = !b.image.alive || b.image.width != resolved.width || b.image.height != resolved.height;
  if (fresh) {
    if (b.image.alive) {
      DestroyImage(b.image);
    }
    if (!CreateImage(b.image, DkImageType_2D, DkImageFormat_RGBA8_Unorm, resolved.width, resolved.height, 1, 1,
                     DkImageFlags_UsageRender, "depth in bytes")) {
      return;
    }
    REXLOG_INFO("[deko3d] depth resolve at {:08X} ({}x{}) read as color: its bytes (stencil in X) in "
                "a separate image",
                base, resolved.width, resolved.height);
  }
  bool ok;
  if (fresh && int32_t(dx) == x0 && int32_t(dy) == y0) {
    // New: all the target holds, at the same place (a partial resolve leaves the rest as an earlier one had it).
    ok = Copy3D(depth, 0, 0, std::min(depth.width, b.image.width),
                  std::min(depth.height, b.image.height), b.image, 0, 0, nullptr, true);
  } else {
    ok = Copy3D(depth, uint32_t(x0), uint32_t(y0), width, height, b.image, dx, dy, nullptr, true);
  }
  if (ok) {
    b.version = resolved.version + 1;  // DepthCopy counts this resolve right after
  }
}

void RenderDk::ClearRect(ImageDk& target, int32_t x0, int32_t y0, int32_t x1, int32_t y1, const float* color,
                                float z, uint8_t stencil, bool only_stencil, bool only_depth) {
  x0 = std::max(x0, 0);
  y0 = std::max(y0, 0);
  x1 = std::min(x1, int32_t(target.width));
  y1 = std::min(y1, int32_t(target.height));
  if (x1 <= x0 || y1 <= y0) {
    return;
  }
  if (lazy_depth_.pending && lazy_depth_.depth == &target) {
    MaterializeLazyDepth();
  }
  BeforeTargetChange(&target);
  EnsureWork();
  EmitPendingSky();
  DoPendingClear(target);         // a whole clear still pending goes first
  RestoreContents(target, false);     // the rest of the target must hold its content
  FullBand(target, target.height, false, 0);
  Before3D();
  GpuMark(kGpuClears);
  DkCmdBuf cmd = core_.commands();
  const DkImageView view = FullView(target.image);
  if (target.depth) {
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, &view);
  } else {
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
  }
  const DkScissor scissor = {uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0)};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  if (target.depth) {
    dkCmdBufClearDepthStencil(cmd, !only_stencil, z, only_depth ? 0x00 : 0xFF, stencil);
  } else {
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, color[0], color[1], color[2], color[3]);
  }
  clear_previous_.erase(target.series);
  ForgetState();
  g_.pass_valid = false;
  g_.valid = false;  // the scissor is the clear's
  const uint64_t key = (uint64_t(target.depth) << 63) | (uint64_t(uint32_t(x0)) << 42) |
                         (uint64_t(uint32_t(y0)) << 28) | (uint64_t(uint32_t(x1)) << 14) | uint32_t(y1);
  if (clears_rect_seen_.size() < 512 && clears_rect_seen_.insert(key).second) {
    REXLOG_INFO("[deko3d] clear of a rectangle only: {} {}x{} ({},{})-({},{})",
                target.depth ? (only_stencil ? "stencil" : "depth") : "color", target.width, target.height, x0,
                y0, x1, y1);
  }
}

uint32_t RenderDk::ClearHeight(const ImageDk& target) const {
  const bool area_useful = REXCVAR_GET(nfsmw_dk_erase_area_useful);  // read each time: the game can switch it (ds2 safe mode)
  if (!area_useful || !target.used_height) {
    return target.height;
  }
  return std::min(target.height, (target.used_height + 7) & ~7u);
}

void RenderDk::ClearRows(ImageDk& target, uint32_t i, uint32_t from, uint32_t until) {
  if (until <= from) {
    return;
  }
  DkCmdBuf cmd = core_.commands();
  const DkScissor scissor = {0, from, target.width, until - from};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);  // clears respect the scissor (HowToDeko3d.md, section 6, item 9)
  if (target.depth) {
    // The clear also sets the ZCULL data of the bound depth (deko3d).
    dkCmdBufClearDepthStencil(cmd, true, target.clear_z, 0xFF, target.clear_stencil);
  } else {
    const float* c = target.clear_color;
    dkCmdBufClearColorFloat(cmd, i, DkColorMask_RGBA, c[0], c[1], c[2], c[3]);
  }
  target.clear_height = from == 0 ? until : std::max(target.clear_height, until);
  target.band_dirty = target.clear_height < target.height;
}

void RenderDk::FullBand(ImageDk& target, uint32_t until, bool bound, uint32_t i) {
  until = std::min(until, target.height);
  if (until > target.used_height) {
    target.used_height = until;
  }
  // A pending clear will cover the useful area as it is when it is done.
  if (!target.band_dirty || until <= target.clear_height || target.clear_pending) {
    return;
  }
  const uint32_t from = target.clear_height;
  const uint32_t until_band = std::max(ClearHeight(target), std::min(target.height, (until + 7) & ~7u));
  ++bands_completed_;
  if (bound) {
    ClearRows(target, i, from, until_band);  // the target is bound in the current pass
    g_.valid = false;  // the scissor is the clear's
    return;
  }
  BeforeTargetChange(&target);
  EnsureWork();
  EmitPendingSky();
  Before3D();
  GpuMark(kGpuClears);
  const DkImageView view = FullView(target.image);
  if (target.depth) {
    dkCmdBufBindRenderTargets(core_.commands(), nullptr, 0, &view);
  } else {
    dkCmdBufBindRenderTarget(core_.commands(), &view, nullptr);
  }
  ClearRows(target, 0, from, until_band);
  ForgetState();
}

void RenderDk::MaterializeFrontBuffer() {
  if (!front_buffer_.pending) {
    return;
  }
  front_buffer_.pending = false;
  ++front_copied_;
  ImageDk& target = front_buffer_.resolved->image;
  if (!Copy3D(*front_buffer_.target, 0, 0, front_buffer_.width, front_buffer_.height, target, 0, 0)) {
    EnsureWork();
    GpuMark(kGpuCopies);
    BeforeTransfer();
    const DkImageView source_view = FullView(front_buffer_.target->image);
    const DkImageView view_target = FullView(target.image);
    const DkImageRect rect = {0, 0, 0, front_buffer_.width, front_buffer_.height, 1};
    dkCmdBufCopyImage(core_.commands(), &source_view, &rect, &view_target, &rect, 0);
  }
}

void RenderDk::MaterializeLazyDepth() {
  if (!lazy_depth_.pending) {
    return;
  }
  ImageDk* depth = lazy_depth_.depth;
  Resolved* resolved = lazy_depth_.resolved;
  const uint32_t base = lazy_depth_.base;
  lazy_depth_.pending = false;
  ++textures_generation_;
  if (!depth || !resolved) {
    return;
  }
  EnsureWork();
  EmitPendingSky();
  if (!Copy3D(*depth, 0, 0, depth->width, depth->height, resolved->image, 0, 0)) {
    GpuMark(kGpuCopies);
    BeforeTransfer();
    const DkImageView source_view = FullView(depth->image);
    const DkImageView view_target = FullView(resolved->image.image);
    const DkImageRect rect = {0, 0, 0, depth->width, depth->height, 1};
    dkCmdBufCopyImage(core_.commands(), &source_view, &rect, &view_target, &rect, 0);
  }
  resolved->written = true;
  resolved->last_copy_skipped = false;
  ++resolved->image.version;
  ShadowMinResolvedWritten(base);
  ++copies_;
  ForgetState();
}

void RenderDk::SwapImages(ImageDk& target, ImageDk& resolved) {
  std::swap(target.image, resolved.image);
  std::swap(target.memory, resolved.memory);
  std::swap(target.series, resolved.series);  // the descriptors go with their image
  ++textures_generation_;  // the address now samples another image: the per-fetch cache looks again
  clear_previous_.erase(target.series);  // the target holds another image: its last clear no longer holds
  ForgetState();  // the bound target, if it was this one, is another image now
  invalidate_zcull_ |= target.depth;
  ++swaps_;
}

void RenderDk::RestoreContents(ImageDk& target, bool for_resolver) {
  if (!target.contents_invalid) {
    return;
  }
  target.contents_invalid = false;
  if (target.depth) {
    NoteSampled(target.resolved_base);
  } else if (target.swap_key) {
    if (swap_banned_.size() > 4096) {
      swap_banned_.clear();
    }
    swap_banned_.insert(target.swap_key);
    target.swap_key = 0;
  }
  const auto it = resolved_.find(target.resolved_base);
  if (it == resolved_.end() || it->second.image.width != target.width || it->second.image.height != target.height ||
      it->second.image.format != target.format) {
    return;  // unknown where it went: the target keeps what it has, as the Vulkan path
  }
  // nfsmw_native_shadow_min: the car pass of the shadow map, drawn over a cleared target instead.
  if (!for_resolver && ShadowMinInTimeRestore(target)) {
    return;
  }
  EnsureWork();
  EmitPendingSky();
  if (!Copy3D(it->second.image, 0, 0, target.width, target.height, target, 0, 0)) {
    GpuMark(kGpuCopies);
    BeforeTransfer();
    const DkImageView source_view = FullView(it->second.image.image);
    const DkImageView view_target = FullView(target.image);
    const DkImageRect rect = {0, 0, 0, target.width, target.height, 1};
    dkCmdBufCopyImage(core_.commands(), &source_view, &rect, &view_target, &rect, 0);
  }
  clear_previous_.erase(target.series);
  invalidate_zcull_ |= target.depth;
  target.clear_height = target.height;  // all of it holds the texture's content now: no band left
  target.band_dirty = false;
  ++restores_;
  ForgetState();
}

// Depth to a resolved texture of the host depth format, which the draws sample as k_24_8: the Vulkan path's
// DepthCopy without the scaled shadow map. A whole target resolved to a texture of its size and format (the
// 1600x1600 shadow maps) swaps images instead of copying (nfsmw_native_resolver_without_copy), with or without the clear
// (nfsmw_native_swap_without_clear); the target gets its content back if the game draws on it again first.
// Predicated tiling (DAO draws its 1280x720 scene in two EDRAM tiles, 1280x512 and 1280x208, color and depth): the
// second tile's resolve has a window offset and D3D moves its base down to the tile's first row, which in guest memory
// is the same texture (rows in multiples of 32 are whole tiles, so the offset is rows * pitch * 4, tiled or not). Here
// textures are keyed by base, so it goes into the texture above at that row; on its own it was another texture and
// the scene's bottom rows were never written.
void RenderDk::TileBase(const CopyRegs& reg, uint32_t format, uint32_t width, uint32_t pitch_target, uint32_t& base,
                        uint32_t& dy, uint32_t& height) const {
  if (!(reg.pa_sc_window_offset & 0x7FFF7FFF) || !pitch_target) {
    return;
  }
  const uint32_t at = base & 0x1FFFFFFF;
  const uint32_t row_bytes = pitch_target * 4;
  for (const auto& [other_base, other] : resolved_) {
    if (other_base >= at || other.guest_format != format || other.image.width != width) {
      continue;
    }
    const uint32_t delta = at - other_base;
    const uint32_t rows = delta / row_bytes;
    if (delta % row_bytes == 0 && rows % 32 == 0 && rows < other.image.height) {
      base = other_base;
      dy += rows;
      height = other.image.height;
      return;
    }
  }
}

void RenderDk::DepthCopy(const CopyRegs& reg, uint32_t pitch, bool would_clear) {
  const uint32_t info_target = reg.rb_copy_dest_info;
  if ((info_target >> 3) & 0x1) {
    Reject(3, "copy to a 3D or array texture: not yet");
    return;
  }
  int32_t x0, y0, x1, y1;
  if (!Rect(reg, pitch, x0, y0, x1, y1)) {
    return;
  }
  const uint32_t info = reg.rb_depth_info;
  ++copies_depth_;
  ImageDk* depth = DepthTarget(info & 0xFFF, (info >> 16) & 0x1, pitch);
  if (!depth) {
    return;
  }
  const uint32_t pitch_target = reg.rb_copy_dest_pitch & 0x3FFF;
  const uint32_t target_height = (reg.rb_copy_dest_pitch >> 16) & 0x3FFF;
  // At its own position in the texture at the copy's base, as for color (Copy).
  uint32_t base = reg.rb_copy_dest_base & 0x1FFFFFFF;
  const uint32_t dx = uint32_t(x0);
  uint32_t dy = uint32_t(y0);
  const uint32_t texture_format = ((info >> 16) & 0x1) ? 23 : 22;  // k_24_8_FLOAT : k_24_8
  // Its width as for color (the pitch is padded to 32 texels; see Copy).
  const uint32_t resolve_width = uint32_t(x1 - x0);
  const uint32_t texture_width = ResolvedWidth(base, x0, resolve_width, pitch_target, target_height);
  uint32_t texture_height = target_height;
  TileBase(reg, texture_format, texture_width, pitch_target, base, dy, texture_height);
  Resolved* resolved = GetResolved(base, texture_width, texture_height, texture_format, false, true);
  if (!resolved) {
    return;
  }
  const uint32_t width = std::min({uint32_t(x1 - x0), depth->width - uint32_t(x0), resolved->image.width - dx});
  const uint32_t height = std::min({uint32_t(y1 - y0), depth->height - uint32_t(y0), resolved->image.height - dy});
  if (!width || !height || uint32_t(x0) >= depth->width || uint32_t(y0) >= depth->height ||
      dx >= resolved->image.width || dy >= resolved->image.height) {
    return;
  }
  EnsureWork();
  EmitPendingSky();
  // What is resolved must be the target's real content: a swap may have taken it away, a clear may be pending, the
  // useful area grows to what is read.
  RestoreContents(*depth, true);
  if (y1 > 0) {
    depth->used_height = std::max(depth->used_height, std::min(uint32_t(y1), depth->height));
  }
  DoPendingClear(*depth);
  FullBand(*depth, uint32_t(std::max(y1, 0)), false, 0);
  // Read as color bytes somewhere (DepthBytes): made now, from the target, with the version this resolve gets.
  if (bases_bytes_depth_.count(base)) {
    MakeDepthBytes(*depth, base, resolved->image, x0, y0, width, height, dx, dy);
  }
  note_skip_base_ = 0;
  const bool dead = !bases_bytes_depth_.count(base) && CopyIsDead(base, width * height);
  if (dead) {
    ++copies_dead_;
    resolved->written = true;
    resolved->last_copy_skipped = true;
    resolved->last_copy = {
        depth->series, depth->drawn_at,
        (uint64_t(uint32_t(x0)) << 48) | (uint64_t(uint32_t(y0)) << 32) | (uint64_t(width) << 16) | height,
        (uint64_t(dx) << 32) | dy, resolved->image.version,
        clears_depth_ + bands_completed_ + restores_};
    return;
  }
  if (lazy_depth_.pending && (lazy_depth_.depth == depth || lazy_depth_.base == base)) {
    lazy_depth_.pending = false;
    ++textures_generation_;
  }
  if (lazy_depth_stale_ == base) {
    lazy_depth_stale_ = 0;
  }
  const bool without_copy = REXCVAR_GET(nfsmw_native_resolver_without_copy);  // read each time: the game can switch it (ds2 safe mode)
  const bool integer = x0 == 0 && y0 == 0 && dx == 0 && dy == 0 && width == depth->width &&
                      height == depth->height && resolved->image.width == depth->width &&
                      resolved->image.height == depth->height && resolved->image.format == depth->format;
  static const bool lazy_depth_enabled = [] {
    const char* e = std::getenv("DAO_LAZY_DEPTH");
    return !(e && e[0] == '0');
  }();
  if (lazy_depth_enabled && without_copy && integer && !would_clear && !bases_bytes_depth_.count(base) &&
      depth->width == 1280 && depth->height == 720) {
    lazy_depth_ = {true, base, depth, resolved};
    copy3d_pending_ = true;  // flush depth writes to texture cache before sampling depth directly
    ++textures_generation_;
    resolved->written = true;
    resolved->last_copy_skipped = false;
    ++resolved->image.version;
    ShadowMinResolvedWritten(base);
    ++swaps_;
    return;
  }
  if (without_copy && integer && (would_clear || REXCVAR_GET(nfsmw_native_swap_without_clear))) {
    SwapImages(*depth, resolved->image);
    depth->contents_invalid = true;  // its content is in the texture now
    depth->resolved_base = base;
    resolved->written = true;
    ++resolved->image.version;
    ShadowMinResolvedWritten(base);
    ShadowMinAfterSwap(*depth, base, would_clear);
    return;
  }
  ShadowMinCopyFrom(*depth);
  // On the 3D engine (gl_FragDepth): compressed depth must not go through the copy engine.
  if (!Copy3D(*depth, uint32_t(x0), uint32_t(y0), width, height, resolved->image, dx, dy)) {
    GpuMark(kGpuCopies);
    BeforeTransfer();
    const DkImageView source_view = FullView(depth->image);
    const DkImageView view_target = FullView(resolved->image.image);
    const DkImageRect a = {uint32_t(x0), uint32_t(y0), 0, width, height, 1};
    const DkImageRect b = {dx, dy, 0, width, height, 1};
    dkCmdBufCopyImage(core_.commands(), &source_view, &a, &view_target, &b, 0);
  }
  resolved->written = true;
  resolved->last_copy_skipped = false;
  ++resolved->image.version;
  resolved->last_copy = {
      depth->series, depth->drawn_at,
      (uint64_t(uint32_t(x0)) << 48) | (uint64_t(uint32_t(y0)) << 32) | (uint64_t(width) << 16) | height,
      (uint64_t(dx) << 32) | dy, resolved->image.version,
      clears_depth_ + bands_completed_ + restores_};
  ShadowMinResolvedWritten(base);
  ++copies_;
  if (dumping_) {
    DumpResolved(resolved->image, base, resolved->guest_format);
  }
  ForgetState();
}

// ---- nfsmw_native_shadow_min (the Vulkan backend's, nfsmw_native_targets.cpp, with the same guards)

void RenderDk::ShadowMinDifference(const char* reason, uint32_t datum) {
  ++sm_differences_;
  if (sm_phase_ != kSmOff) {
    sm_phase_ = kSmOff;
    REXLOG_ERROR("[deko3d] shadow by minimum: DIFFERENCE ({}; datum {:08X}). Off for the session: the shadow "
                 "map is restored by copying again",
                 reason, datum);
  }
}

void RenderDk::ShadowMinNotSuitable(const char* reason, uint32_t datum) {
  if (sm_phase_ != kSmOff) {
    sm_phase_ = kSmOff;
    REXLOG_WARN("[deko3d] shadow by minimum: not applied this session ({}; datum {:08X})", reason, datum);
  }
}

void RenderDk::ShadowMinCycleFailure(const char* reason, uint32_t datum, bool permanent) {
  sm_cycle_clean_ = false;
  if (sm_cycle_clear_) {
    ShadowMinDifference(reason, datum);
  } else if (permanent) {
    ShadowMinNotSuitable(reason, datum);
  }
}

bool RenderDk::ShadowMinOn() const {
  return REXCVAR_GET(nfsmw_native_shadow_min) && REXCVAR_GET(nfsmw_native_pcf_cheap);
}

// After a whole depth target was resolved by swapping: without a clear it starts a cycle (the texture got the world),
// with a clear after the car pass it ends it (the texture got the cars).
void RenderDk::ShadowMinAfterSwap(const ImageDk& target, uint32_t base, bool would_clear) {
  if (target.width != kSideShadows || target.height != kSideShadows) {
    return;
  }
  if (!would_clear) {
    if (sm_state_ == kSmCars && sm_cycle_clear_) {
      ShadowMinDifference("the target with only the cars is resolved without clearing", base);
    }
    if (sm_state_ != kSmFree) {
      sm_clean_consecutive_ = 0;
    }
    sm_state_ = kSmAfterWorld;
    sm_target_cycle_ = &target;
    sm_world_cycle_ = base;
    sm_cycle_clean_ = true;
    sm_cycle_clear_ = false;
    sm_world_rewritten_ = false;
    sm_on_ = ShadowMinOn();
    return;
  }
  if (sm_state_ != kSmCars || &target != sm_target_cycle_) {
    if (sm_state_ != kSmFree) {
      sm_clean_consecutive_ = 0;
    }
    sm_state_ = kSmFree;
    return;
  }
  sm_state_ = kSmFree;
  ++sm_cycles_;
  if (sm_cycle_clear_) {
    if (base != sm_cars_) {
      ShadowMinDifference("the cars' resolve goes to another texture", base);
      sm_cars_ = base;
    }
    sm_virtual_ = true;
    sm_virtual_valid_ = !sm_world_rewritten_;
    if (sm_world_rewritten_) {
      ShadowMinDifference("the world texture was written again inside the cycle", sm_world_);
    }
    ++sm_cycles_applied_;
    return;
  }
  if (base != sm_cars_ || sm_world_cycle_ != sm_world_ || sm_target_cycle_ != sm_target_) {
    if (sm_phase_ == kSmApplying) {
      ShadowMinNotSuitable("a shadow map cycle different from the learned one shows up (the datum is its texture)", base);
      return;
    }
    sm_cars_ = base;
    sm_world_ = sm_world_cycle_;
    sm_target_ = sm_target_cycle_;
    sm_clean_consecutive_ = 0;
  }
  sm_clean_consecutive_ = (sm_cycle_clean_ && !sm_world_rewritten_) ? sm_clean_consecutive_ + 1 : 0;
  if (sm_phase_ == kSmWatching && sm_on_ && sm_clean_consecutive_ >= kShadowMinCycles) {
    sm_phase_ = kSmApplying;
    REXLOG_INFO("[deko3d] shadow by minimum: APPLYING after {} consecutive clean cycles (world at {:08X}, cars at "
                "{:08X}): the cars' pass is drawn on the cleared target and not copied",
                sm_clean_consecutive_, sm_world_, sm_cars_);
  }
}

// From RestoreContents: the target lost its content in a swap and is about to be drawn on. While applying, the car
// pass gets a clear to 1.0 (done when the pass binds it) instead of the world copied back.
bool RenderDk::ShadowMinInTimeRestore(ImageDk& target) {
  if (&target != sm_target_cycle_ || sm_state_ != kSmAfterWorld) {
    if (&target == sm_target_cycle_ && sm_state_ == kSmCars) {
      ShadowMinCycleFailure("the cars' target is restored again", target.resolved_base, false);
    }
    return false;
  }
  if (target.resolved_base != sm_world_cycle_) {
    ShadowMinCycleFailure("the target is restored from another texture", target.resolved_base, false);
    return false;
  }
  sm_state_ = kSmCars;
  if (sm_phase_ != kSmApplying || !sm_on_ || &target != sm_target_ || sm_world_cycle_ != sm_world_ ||
      !sm_cars_) {
    return false;
  }
  target.clear_z = 1.0f;
  target.clear_stencil = 0;
  target.clear_pending = true;  // BeginPass clears it right after binding it
  clear_previous_.erase(target.series);  // not the game's clear: its next one cannot be skipped
  sm_cycle_clear_ = true;
  return true;
}

void RenderDk::ShadowMinCopyFrom(const ImageDk& source) {
  if (&source == sm_target_cycle_ && sm_state_ != kSmFree) {
    ShadowMinCycleFailure("the shadow map target is copied in the middle of the cycle", 0, false);
  }
}

void RenderDk::ShadowMinBeforeErase(const ImageDk& target) {
  if (&target == sm_target_cycle_ && sm_state_ != kSmFree) {
    sm_clean_consecutive_ = 0;
    sm_state_ = kSmFree;
  }
}

void RenderDk::ShadowMinResolvedWritten(uint32_t base) {
  if (sm_virtual_) {
    if (base == sm_cars_) {
      sm_virtual_ = false;
    } else if (base == sm_world_) {
      sm_virtual_valid_ = false;
    }
  }
  if (sm_state_ != kSmFree && base == sm_world_cycle_) {
    sm_world_rewritten_ = true;
  }
}

bool RenderDk::CarsShadowPass(const ImageDk* depth, bool only_depth) {
  if (!depth || depth != sm_target_cycle_ || sm_state_ != kSmCars) {
    return false;
  }
  if (!only_depth) {
    ShadowMinCycleFailure("the cars' pass has a color target", 0, true);
  }
  return true;
}

void RenderDk::CarsShadowDraw(bool exact, uint32_t control_z) {
  ++sm_draws_cars_;
  if (!exact) {
    ++sm_draws_not_exact_;
    ShadowMinCycleFailure("a car draw doesn't keep the minimum (the datum is its Z control)", control_z, true);
  }
}

uint32_t RenderDk::CarsShadowAddress() const {
  return (sm_virtual_ || (sm_on_ && sm_phase_ != kSmOff)) ? sm_cars_ : 0;
}

const ImageDk* RenderDk::CarsShadowPartner(bool able, uint32_t ps) {
  if (sm_virtual_) {
    const auto it = resolved_.find(sm_world_);
    const bool world = it != resolved_.end() && it->second.written;
    if (!sm_virtual_valid_ || !able || !world) {
      ++sm_reads_unable_;
      ShadowMinDifference(!sm_virtual_valid_ ? "the texture with only the cars is sampled and the world's is already from "
                                                   "another cycle (the datum is the pixel shader)"
                             : !able ? "a pixel shader without tfetch2DShadowMin samples the texture with only the cars "
                                        "(the datum is its number)"
                                      : "the world texture is missing (the datum is the pixel shader)",
                             ps);
      return nullptr;
    }
    ++sm_reads_min_;
    return &it->second.image;
  }
  if (sm_state_ != kSmFree) {
    ++sm_late_reads_;
    ShadowMinNotSuitable("the cars' texture is sampled between the two resolves (the datum is the pixel shader)",
                       ps);
  }
  if (!able) {
    ++sm_reads_unable_;
    ShadowMinNotSuitable("a pixel shader without tfetch2DShadowMin samples the cars' texture (the datum is its number)",
                       ps);
    return nullptr;
  }
  const auto it = resolved_.find(sm_cars_);
  if (!sm_on_ || sm_phase_ == kSmOff || it == resolved_.end() || !it->second.written) {
    ++sm_reads_normals_;
    return nullptr;
  }
  ++sm_reads_if_same_;  // the minimum with itself: the variants with the bit already exist when applying starts
  return &it->second.image;
}

// ---- Read-back of small resolved textures (the game's exposure)

void RenderDk::ReadResolved(const CopyRegs& reg, const ImageDk& image, int32_t x0, int32_t y0, uint32_t dx,
                            uint32_t dy, uint32_t width, uint32_t height) {
  const int32_t max = REXCVAR_GET(nfsmw_native_read_resolved_texels);
  // Any 4-byte texel: written back as whole words (GpuSwap), the R/B swap only for 8_8_8_8 (WriteReads). Dead
  // Space 2's exposure reads a 64x8 32_FLOAT resolve; without it the game computed its exposure from stale memory and
  // dark scenes came out white.
  if (max <= 0 || uint64_t(width) * height > uint64_t(max) ||
      (image.format != DkImageFormat_RGBA8_Unorm && image.format != DkImageFormat_R32_Float &&
       image.format != DkImageFormat_RGB10A2_Unorm && image.format != DkImageFormat_RG16_Float)) {
    return;
  }
  SlotReads& l = reads_[work_ % kSlots];
  const uint32_t bytes = width * height * 4;
  if (l.used + bytes > kBytesReadSlot) {
    if (reads_without_room_++ == 0) {
      REXLOG_WARN("[deko3d] readbacks: no more fit in the slot ({} KB); the game will see the previous one",
                  kBytesReadSlot >> 10);
    }
    return;
  }
  const uint32_t offset = uint32_t(work_ % kSlots) * kBytesReadSlot + l.used;
  l.used += (bytes + 255) & ~255u;
  dkMemBlockFlushCpuCache(read_block_, offset, bytes);  // nothing of it stays in the CPU's cache
  const DkImageView view = FullView(image.image);
  const DkImageRect rect = {dx, dy, 0, width, height, 1};
  const DkCopyBuf target = {read_gpu_ + offset, width * 4, width * 4 * height};
  // A transfer like the resolve: the copy engine runs them in order, and CloseWork waits for it before the fence.
  BeforeTransfer();
  dkCmdBufCopyImageToBuffer(core_.commands(), &view, &rect, &target, 0);
  l.pending.push_back({offset, reg.rb_copy_dest_base, x0, y0, width, height, reg.rb_copy_dest_pitch & 0x3FFF,
                          (reg.rb_copy_dest_pitch >> 16) & 0x3FFF, reg.rb_copy_dest_info});
  if (reads_done_++ == 0) {
    REXLOG_INFO("[deko3d] readback of resolved textures of up to {} texels (the first: {:08X}, {}x{})",
                max, reg.rb_copy_dest_base, width, height);
  }
}

// Loaded with its fetch constant (GpuSwap per word and R8G8B8A8), each texel must give the same channels as the
// resolved texture on the GPU: (B, G, R, A) with copy_dest_swap and (R, G, B, A) without it. As the Vulkan path.
void RenderDk::WriteReads(uint32_t slot) {
  SlotReads& l = reads_[slot];
  if (l.pending.empty()) {
    l.used = 0;
    return;
  }
  uint8_t* const physical = memory_->TranslatePhysical(0);
  const auto& table = Tiling2DTableTexel4();
  for (const ReadDk& p : l.pending) {
    dkMemBlockFlushCpuCache(read_block_, p.offset, p.width * p.height * 4);  // what the GPU wrote, not the cache
    const uint8_t* const data = read_cpu_ + p.offset;
    // copy_dest_swap exchanges red and blue of 8-bit channels; a 32-bit float (or 10-bit) texel is one word.
    const uint32_t copy_format = (p.info >> 7) & 0x3F;
    const bool eight_bits = copy_format == 6 || copy_format == 8 || copy_format == 50 || copy_format == 4;
    const bool swap = eight_bits && ((p.info >> 24) & 0x1);
    const uint32_t order_copy = p.info & 0x7;  // Endian128: 0-3 as xenos::Endian
    const auto order = order_copy <= 3 ? static_cast<xenos::Endian>(order_copy) : xenos::Endian::k8in32;
    // Each texel is a permutation of its 4 bytes (R/B swap plus GpuSwap), computed once with marked bytes.
    const uint32_t permutation = xenos::GpuSwap(swap ? uint32_t(0x03000102) : uint32_t(0x03020100), order);
    const uint8_t b0 = uint8_t(permutation), b1 = uint8_t(permutation >> 8), b2 = uint8_t(permutation >> 16),
                  b3 = uint8_t(permutation >> 24);
    const uint64_t base = uint64_t(p.base & 0x1FFFFFFF);
    const uint64_t tiles_per_row = ((p.pitch + 31) & ~uint32_t(31)) >> 5;
    for (uint32_t j = 0; j < p.height; ++j) {
      const uint32_t ty = uint32_t(p.y0) + j;
      if (p.target_height && ty >= p.target_height) {
        break;
      }
      const uint64_t row = base + ((uint64_t(ty >> 5) * tiles_per_row) << 12);
      const uint16_t* const local = table.data() + size_t(ty & 31) * 32;
      const uint8_t* s = data + size_t(j) * p.width * 4;
      for (uint32_t i = 0; i < p.width; ++i, s += 4) {
        const uint32_t tx = uint32_t(p.x0) + i;
        if (tx >= p.pitch) {
          break;
        }
        const uint64_t address = row + (uint64_t(tx >> 5) << 12) + local[tx & 31];
        if (address + 4 > 0x20000000) {
          continue;
        }
        const uint8_t t0 = s[b0], t1 = s[b1], t2 = s[b2], t3 = s[b3];
        uint8_t* const d = physical + address;
        d[0] = t0;
        d[1] = t1;
        d[2] = t2;
        d[3] = t3;
      }
    }
    ++reads_written_;
  }
  l.pending.clear();
  l.used = 0;
}

void RenderDk::WriteFinishedReads() {
  // Oldest work first: a later copy to the same address must be the one that stays.
  std::array<uint32_t, kSlots> order;
  for (uint32_t slot = 0; slot < kSlots; ++slot) {
    order[slot] = slot;
  }
  std::sort(order.begin(), order.end(),
            [this](uint32_t a, uint32_t b) { return reads_[a].work < reads_[b].work; });
  for (const uint32_t slot : order) {
    SlotReads& l = reads_[slot];
    if (l.pending.empty()) {
      continue;
    }
    // The open work's are not submitted yet: its slot's fence is still the previous use's.
    if ((core_.OpenWork() && l.work == work_) || !core_.FinishedWork(l.work)) {
      break;  // a newer one must not be written before this one
    }
    WriteReads(slot);
  }
}

// ---- Output

void RenderDk::GammaRamp(const std::array<std::array<uint16_t, 3>, 256>& ramp) {
  ramp_game_ = ramp;
  RecomputeRamp();
}

// The output table: the game's ramp followed by the menu's post-processing, exactly as the Vulkan path computes it
// (nfsmw_native_targets.cpp, RecomputeRamp, where the order is explained).
void RenderDk::RecomputeRamp() {
  const rex::x360::PostProcess p =
      postprocess_version_ == UINT64_MAX ? rex::x360::PostProcess{} : hooks_.Postprocess();
  grading_ = p.active && (p.saturation != 1.0f || p.vibration != 0.0f || p.vignette > 0.0f || p.lines > 0.0f);
  const float tint[3] = {p.tint_r, p.tint_g, p.tint_b};
  const float inverse_gamma = p.gamma > 0.0f ? 1.0f / p.gamma : 1.0f;
  for (uint32_t i = 0; i < 256; ++i) {
    for (uint32_t c = 0; c < 3; ++c) {
      float x = float(ramp_game_[i][c] & 0x3FF) / 1023.0f;
      if (p.active) {
        x += c == 0 ? p.temperature * 0.10f : c == 2 ? -p.temperature * 0.10f : 0.0f;
        x += p.brightness;
        x = (x - 0.5f) * p.contrast + 0.5f;
        x = x + (x * tint[c] - x) * p.tint;
        if (!grading_) {
          x = std::clamp(std::pow(std::max(x, 0.0001f), inverse_gamma), 0.0f, 1.0f);
        }
      }
      ramp_values_[i * 4 + c] = x;
    }
    ramp_values_[i * 4 + 3] = 1.0f;
  }
  const size_t extra = 256 * 4;
  ramp_values_[extra] = p.saturation;
  ramp_values_[extra + 1] = p.vibration;
  ramp_values_[extra + 2] = inverse_gamma;
  ramp_values_[extra + 3] = 0.0f;
  ramp_values_[extra + 4] = p.vignette;
  ramp_values_[extra + 5] = p.lines;
  ramp_values_[extra + 6] = 0.0f;
  ramp_values_[extra + 7] = 0.0f;
  bool identity = !grading_;
  for (uint32_t i = 0; i < 256 && identity; ++i) {
    const float expected = float(i) * (1.0f / 255.0f);
    for (uint32_t c = 0; c < 3; ++c) {
      if (std::fabs(ramp_values_[i * 4 + c] - expected) > (1.0f / 1023.0f)) {
        identity = false;
        break;
      }
    }
  }
  ramp_identity_ = identity;
  ramp_upload_ = true;
}

bool RenderDk::CreateOutputShaders() {
  const deko::Compiler::Result vs = compiler_.Compile(true, kVsOutput);
  vs_output_valid_ = vs.ok && core_.LoadShader(vs_output_, vs.dksh, "output (vertices)");
  if (!vs_output_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the output vertex shader: {}", vs.log);
  }
  const deko::Compiler::Result color = compiler_.Compile(false, kFsCopyColor);
  fs_copy_color_valid_ = color.ok && core_.LoadShader(fs_copy_color_, color.dksh, "color copy");
  const deko::Compiler::Result sign = compiler_.Compile(false, kFsCopySign);
  fs_copy_sign_valid_ = sign.ok && core_.LoadShader(fs_copy_sign_, sign.dksh, "signed copy");
  if (!fs_copy_sign_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the signed copy: {}", sign.log);
  }
  const deko::Compiler::Result bytes = compiler_.Compile(false, kFsBytesDepth);
  fs_bytes_depth_valid_ =
      bytes.ok && core_.LoadShader(fs_bytes_depth_, bytes.dksh, "depth in bytes");
  if (!fs_bytes_depth_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the depth in bytes: {}", bytes.log);
  }
  const deko::Compiler::Result z = compiler_.Compile(false, kFsCopyDepth);
  fs_copy_depth_valid_ = z.ok && core_.LoadShader(fs_copy_depth_, z.dksh, "depth copy");
  if (!fs_copy_color_valid_ || !fs_copy_depth_valid_) {
    REXLOG_ERROR("[deko3d] could not compile the copies on the 3D engine ({} / {}): copying with the copy engine",
                 color.log, z.log);
  }
  return vs_output_valid_ && RampShader(kRampExact) != nullptr;
}

const DkShader* RenderDk::RampShader(uint32_t variant) {
  variant &= 7;
  if (ramps_[variant]) {
    return ramps_[variant].get();
  }
  if (ramps_attempted_[variant]) {
    return nullptr;
  }
  ramps_attempted_[variant] = true;
  std::string glsl = "#version 460\n";
  glsl += (variant & kRampExact) ? "#define EXACT 1\n" : "#define EXACT 0\n";
  glsl += (variant & kRampGrading) ? "#define GRADING 1\n" : "#define GRADING 0\n";
  glsl += (variant & kRampFxaa) ? "#define FXAA 1\n" : "#define FXAA 0\n";
  glsl += ramp_gamma_ ? "#define RAMP 1\n" : "#define RAMP 0\n";
  glsl += kFsRamp;
  const uint64_t start = deko::NowNs();
  const deko::Compiler::Result r = compiler_.Compile(false, glsl);
  auto shader = std::make_unique<DkShader>();
  if (!r.ok || !core_.LoadShader(*shader, r.dksh, "output (ramp)")) {
    REXLOG_ERROR("[deko3d] could not compile variant {} of the output pixel shader: {}", variant, r.log);
    return nullptr;
  }
  REXLOG_INFO("[deko3d] output: variant {} (exact {}, grading {}, FXAA {}) compiled in {:.1f} ms", variant,
              (variant & kRampExact) != 0, (variant & kRampGrading) != 0, (variant & kRampFxaa) != 0,
              double(deko::NowNs() - start) / 1e6);
  ramps_[variant] = std::move(shader);
  return ramps_[variant].get();
}

bool RenderDk::PaintOutput(DkImage& output, uint32_t output_width, uint32_t output_height, const ImageDk& source,
                            uint32_t width, uint32_t height) {
  EnsureWork();
  EmitPendingSky();
  Before3D();
  GpuMark(kGpuOther);  // the output pass
  // The menu's post-processing, if it changed (an atomic counter; the cvars are only read then).
  const uint64_t version = hooks_.PostprocessVersion();
  if (version != postprocess_version_) {
    postprocess_version_ = version;
    RecomputeRamp();
  }
  const bool exact = output_width == width && output_height == height;
  const bool fxaa = hooks_.Fxaa();
  if (fxaa != fxaa_noted_) {
    fxaa_noted_ = fxaa;
    REXLOG_INFO("[deko3d] antialiasing at the output: {}", fxaa ? "FXAA" : "none");
  }
  const bool fast_copy = exact && ramp_identity_ && !grading_ && !fxaa && fs_copy_color_valid_;
  const DkShader* fs = fast_copy ? &fs_copy_color_
                                 : RampShader((exact ? kRampExact : 0) | (grading_ ? kRampGrading : 0) |
                                              (fxaa ? kRampFxaa : 0));
  if (!fs) {
    fs = RampShader(kRampExact);
  }
  if (!fs || !vs_output_valid_) {
    return false;
  }
  // The ramp's texture, created once and uploaded in the pre-list when it changes (the game's ramp, the menu).
  if (!fast_copy) {
    if (!ramp_table_.alive &&
        !CreateImage(ramp_table_, DkImageType_2D, DkImageFormat_RGBA32_Float, 256, 1, 1, 1, 0, "ramp table")) {
      return false;
    }
    if (ramp_upload_) {
      const deko::Upload data = Reserve(256 * 16, 256);
      if (!data) {
        return false;
      }
      std::memcpy(data.cpu, ramp_values_.data(), 256 * 16);
      DkImageView view_table;
      dkImageViewDefaults(&view_table, &ramp_table_.image);
      const DkCopyBuf from = {data.gpu, 256 * 16, 256 * 16};
      const DkImageRect rect = {0, 0, 0, 256, 1, 1};
      dkCmdBufCopyBufferToImage(core_.PreviousCommands(), &from, &view_table, &rect, 0);
      ramp_upload_ = false;
    }
  }
  const uint32_t ubo_bytes = fast_copy ? 16u : kBytesUboRamp;
  const deko::Upload ubo = Reserve(ubo_bytes, DK_UNIFORM_BUF_ALIGNMENT);
  if (!ubo) {
    return false;
  }
  const int32_t offset[4] = {0, 0, 0, 0};
  if (fast_copy) {
    std::memcpy(ubo.cpu, offset, sizeof(offset));
  } else {
    const float inverse[4] = {1.0f / float(std::max(width, 1u)), 1.0f / float(std::max(height, 1u)), 0.0f, 0.0f};
    std::memcpy(ubo.cpu, ramp_values_.data() + 256 * 4, 8 * sizeof(float));  // blend, effects
    std::memcpy(ubo.cpu + 32, offset, sizeof(offset));
    std::memcpy(ubo.cpu + 48, inverse, sizeof(inverse));
  }
  const uint32_t slot = View(source, 0x688 /* RGBA */, 0x688);
  const uint32_t slot_table = fast_copy ? 0u : View(ramp_table_, 0x688, 0x688);
  DkCmdBuf cmd = core_.commands();
  // The presenter may still be sampling this image from its previous paint (rex/ui/deko3d/presenter.h).
  dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
  const DkImageView view = FullView(output);
  dkCmdBufBindRenderTarget(cmd, &view, nullptr);
  const DkViewport vp = {0.0f, 0.0f, float(output_width), float(output_height), 0.0f, 1.0f};
  const DkScissor scissor = {0, 0, output_width, output_height};
  dkCmdBufSetViewports(cmd, 0, &vp, 1);
  static const DkViewportSwizzle kIdentity = {DkSwizzle_PositiveX, DkSwizzle_PositiveY, DkSwizzle_PositiveZ,
                                                DkSwizzle_PositiveW};
  dkCmdBufSetViewportSwizzles(cmd, 0, &kIdentity, 1);
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  DkRasterizerState rs;
  dkRasterizerStateDefaults(&rs);
  rs.cullMode = DkFace_None;
  DkColorState cs;
  dkColorStateDefaults(&cs);
  DkColorWriteState cws;
  dkColorWriteStateDefaults(&cws);
  DkDepthStencilState ds;
  dkDepthStencilStateDefaults(&ds);
  ds.depthTestEnable = false;
  ds.depthWriteEnable = false;
  dkCmdBufBindRasterizerState(cmd, &rs);
  dkCmdBufBindColorState(cmd, &cs);
  dkCmdBufBindColorWriteState(cmd, &cws);
  dkCmdBufBindDepthStencilState(cmd, &ds);
  dkCmdBufBindVtxAttribState(cmd, nullptr, 0);
  dkCmdBufBindVtxBufferState(cmd, nullptr, 0);
  const DkShader* shaders[2] = {&vs_output_, fs};
  dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo.gpu, ubo_bytes);
  dkCmdBufBindTexture(cmd, DkStage_Fragment, 0, dkMakeTextureHandle(slot, 0));
  if (!fast_copy) {
    dkCmdBufBindTexture(cmd, DkStage_Fragment, 1, dkMakeTextureHandle(slot_table, 0));
  }
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  ForgetState();
  return true;
}

bool RenderDk::Present(rex::ui::Presenter* presenter, const SwapTexture& swap, uint32_t width, uint32_t height) {
  if (dumping_) {
    FinishDump();
  }
  if (dump_requested_) {
    dump_requested_ = false;
    if (!dump_block_) {
      dump_block_ = core_.CreateReadBlock(kBytesDump, "frame dump");
      dump_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(dump_block_));
      dump_gpu_ = dkMemBlockGetGpuAddr(dump_block_);
    }
    if (dump_block_) {
      dkMemBlockFlushCpuCache(dump_block_, 0, kBytesDump);  // nothing of it stays in the CPU's cache
      dumping_ = true;
      dump_used_ = 0;
      dump_.clear();
      REXLOG_INFO("[deko3d] dump: the next frame, every resolved texture to the SD");
    }
  }
  RexSwitchPerfCount(0);  // the profiler's "game N fps"
  const uint64_t now = deko::NowNs();
  if (last_swap_ns_) {
    const double ms = double(now - last_swap_ns_) / 1e6;
    const uint32_t bucket = ms < 15.0    ? 0
                            : ms < 18.0  ? 1
                            : ms < 25.0  ? 2
                            : ms < 30.0  ? 3
                            : ms < 36.0  ? 4
                            : ms < 50.0  ? 5
                            : ms < 60.0  ? 6
                            : ms < 75.0  ? 7
                            : ms < 100.0 ? 8
                            : ms < 150.0 ? 9
                                         : 10;
    ++buckets_swap_[bucket];
    worst_swap_ms_ = std::max(worst_swap_ms_, ms);
    hooks_.Heartbeat(ms);
  }
  last_swap_ns_ = now;
  CollectCompilations();
  EnsureWork();
  bool painted = false;
  bool call = false;
  const uint32_t base = (swap.dword[1] & 0xFFFFF000) & 0x1FFFFFFF;
  note_skip_base_ = 0;
  last_front_buffer_ = base;  // nfsmw_native_front_buffer_lazy: the next resolve here may go to the Swap directly
  // The front buffer is still in its render target (and the texture was not written): painted from there.
  const bool from_target = front_buffer_.pending && front_buffer_.base == base;
  const ImageDk* source = from_target ? front_buffer_.target : ResolvedTexture(base);
  if (!source && !from_target) {
    // Fallback: the Swap's frontbuffer address matched no resolved texture. Some titles (e.g. Halo 3) present
    // from an address the Swap's fetch constant does not point at, so the exact lookup finds nothing and the
    // screen stays black even though a frame was resolved. Show the most-recently written resolved frame
    // instead. Titles whose frontbuffer base matches a resolve (NFS) find source above and never reach this.
    uint32_t better_version = 0;
    for (auto& pair : resolved_) {
      if (pair.second.written && pair.second.image.version >= better_version) {
        better_version = pair.second.image.version;
        source = &pair.second.image;
      }
    }
  }
  const uint32_t source_width = from_target ? front_buffer_.width : (source ? source->width : 0);
  const uint32_t source_height = from_target ? front_buffer_.height : (source ? source->height : 0);
  if (!source) {
    Reject(4, "Swap without a resolved texture");
  } else if (presenter) {
    const uint32_t w = std::min(width ? width : source_width, source_width);
    const uint32_t h = std::min(height ? height : source_height, source_height);
    presenter->RefreshGuestOutput(w, h, 1280, 720, [&](rex::ui::Presenter::GuestOutputRefreshContext& c) {
      call = true;
      auto& context = static_cast<Deko3dOutputContext&>(c);
      context.SetIs8bpc(true);
      const ImageDk* src = source;
      if (from_target) {
        // From the target only texel for texel at the same size (it is taller than the front buffer); otherwise, or
        // with FXAA, the copy is made now and painted as always.
        if (hooks_.Fxaa() || context.width() != w || context.height() != h) {
          MaterializeFrontBuffer();
          src = ResolvedTexture(base);
        } else {
          front_buffer_.pending = false;
          front_buffer_stale_ = base;
        }
      }
      painted = src && PaintOutput(context.image(), context.width(), context.height(), *src, w, h);
      CloseWork();  // submitted before returning, as RefreshGuestOutput requires
      return painted;
    });
  }
  if (!call) {
    CloseWork();
  }
  // DAO_FRAMES_IN_FLIGHT (default 1): how far recording may run ahead of the GPU (rexglue-sdk-nx).
  static const uint64_t in_flight = [] {
    const char* env = std::getenv("DAO_FRAMES_IN_FLIGHT");
    return env ? uint64_t(std::clamp(std::atoi(env), 0, 3)) : uint64_t(1);
  }();
  if (in_flight) {
    frame_last_work_[frame_ % 4] = work_;
    if (frame_ > in_flight) {
      core_.WaitWork(frame_last_work_[(frame_ - in_flight) % 4], work_);
    }
  }
  ++frame_;
  geometry_.NewFrame(frame_);
  ProfileOnFrameChange();
  if (painted) {
    ++presented_;
  }
  WriteFinishedReads();
  CloseSkyGuardFrame();
  DropTexturesIfNeeded();
  SaveCacheIfNeeded(false);
  PeriodicReport();
  return painted;
}

// ---- The DKSH cache file and the report

void RenderDk::SaveCacheIfNeeded(bool already) {
  const uint64_t now = deko::NowNs();
  if (!cache_dirty_ || (!already && now - cache_saved_ns_ < 20'000'000'000ull)) {
    return;
  }
  cache_dirty_ = false;
  cache_saved_ns_ = now;
  // Serialized here (the ring thread owns the cache), written on another thread: ~2 MB to the SD card would be a
  // stutter.
  auto data = std::make_shared<std::vector<uint8_t>>(cache_.Serialize());
  const size_t entries = cache_.size();
  auto write = [data, entries] {
    std::error_code error;
    const std::filesystem::path path = CachePath();
    std::filesystem::create_directories(path.parent_path(), error);
    const std::filesystem::path temporal = path.string() + ".tmp";
    {
      std::ofstream f(temporal, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char*>(data->data()), std::streamsize(data->size()));
      if (!f) {
        REXLOG_WARN("[deko3d] could not write {}", temporal.string());
        return;
      }
    }
    std::filesystem::rename(temporal, path, error);
    if (error) {
      std::filesystem::remove(path, error);
      std::filesystem::rename(temporal, path, error);
    }
    REXLOG_INFO("[deko3d] DKSH cache saved: {} entries, {} KB", entries, data->size() >> 10);
  };
  // One write at a time, on a thread that is joined, never detached: libnx has no pthread_detach, and
  // std::thread::detach() throws (std::system_error, "Function not implemented") and ends the process.
  if (saving_.joinable()) {
    saving_.join();  // the previous one, 20 s or more ago
  }
  if (already) {
    write();
  } else {
    saving_ = std::thread(write);
  }
}

void RenderDk::PeriodicReport() {
  const uint64_t now = deko::NowNs();
  auto take = [&] {
    report_ns_ = now;
    report_draws_ = drawn_;
    report_frames_ = frame_;
    report_copies_ = copies_;
    report_clears_ = clears_ + clears_depth_;
    report_barriers_ = barriers_;
    report_created_ = textures_created_;
    report_uploads_ = textures_uploads_;
    report_bytes_uploaded_ = bytes_uploaded_;
    report_ns_recording_ = ns_recording_;
    report_reads_ = reads_written_;
    report_gpu_ns_ = gpu_ns_;
    report_gpu_jobs_ = gpu_jobs_;
    report_wait_ns_ = core_.NsWaitingForFence();
    report_skipped_ = clears_skipped_;
    report_z_early_ = draws_z_early_;
    report_categories_ = gpu_categories_ns_;
    report_stages_ = ns_stages_;
    report_dedupe_bytes_ = dedupe_.bytes_saved();
    report_swaps_ = swaps_;
    report_restores_ = restores_;
    report_cubes_ = cubes_refreshed_;
    report_skies_ = sky_deferred_;
    report_copies_3d_ = copies_3d_;
    report_barriers_fragments_ = barriers_fragments_;
    report_front_ = front_saved_;
    report_bands_ = bands_completed_;
    report_repeated_ = copies_repeated_;
    report_reloads_ = reloads_skipped_;
    report_dead_ = copies_dead_;
    report_regs_pushed_ = regs_pushed_;
    report_pushes_ = pushes_;
    report_geometry_ = geometry_.stats();
    report_bytes_hash_ = bytes_hash_;
    report_bytes_saved_sample_ = bytes_saved_sample_;
    report_samples_hits_ = samples_hits_;
    report_hashes_deferred_ = deferred_hashes_;
    report_textures_invalidated_ = textures_invalidated_;
    report_textures_reused_ = textures_reused_;
  };
  if (!report_ns_) {
    take();
    return;
  }
  if (now - report_ns_ < 10'000'000'000ull) {
    return;
  }
  // Everything per frame or per interval, except the totals marked as such.
  const double seconds = double(now - report_ns_) / 1e9;
  const double frames = std::max(1.0, double(frame_ - report_frames_));
  const uint64_t draws = drawn_ - report_draws_;
  const deko::CoreStats n = core_.TakeStats();
  X360_REPORT(
      "[deko3d] last {:.0f} s: {:.1f} frames/s, {:.0f} draws per frame ({} rejected in total); GPU "
      "{:.2f} ms per frame ({} jobs measured); per frame: {:.1f} copies, {:.1f} clears, {:.1f} transfer barriers, {:.2f} MB of upload (vertices, "
      "indices, constants, textures); recording a draw {:.2f} us in RenderDk (no GPU waits); textures: {} alive ({} MB), {} created "
      "and {} uploaded ({} MB) in the interval; readbacks to the guest {}; {} jobs, {} slot changes for a "
      "full upload in total, commands max {} KB; images {} MB in {} chunks; shaders: {} from the cache, {} compiled "
      "on the spot, {} in the background (in total)",
      seconds, frames / seconds, double(draws) / frames, rejected_,
      double(gpu_ns_ - report_gpu_ns_) / 1e6 / frames, gpu_jobs_ - report_gpu_jobs_,
      double(copies_ - report_copies_) / frames,
      double(clears_ + clears_depth_ - report_clears_) / frames,
      double(barriers_ - report_barriers_) / frames,
      n.jobs ? double(n.bytes_upload) / frames / 1048576.0 : 0.0,
      draws ? double(ns_recording_ - report_ns_recording_) / double(draws) / 1000.0 : 0.0, textures_.size(),
      bytes_textures_ >> 20, textures_created_ - report_created_, textures_uploads_ - report_uploads_,
      (bytes_uploaded_ - report_bytes_uploaded_) >> 20, reads_written_ - report_reads_, n.jobs,
      changes_slot_, n.bytes_commands_max >> 10, n.bytes_images >> 20, n.chunks_images, hits_cache_,
      compiled_in_act_, compiled_in_background_);
  const auto ms = [&](uint32_t c) { return double(gpu_categories_ns_[c] - report_categories_[c]) / 1e6 / frames; };
  X360_REPORT(
      "[deko3d] per frame: GPU shadows {:.2f} ms, scene {:.2f}, reflection {:.2f}, 320 {:.2f}, smaller {:.2f}, copies "
      "{:.2f}, clears {:.2f}, rest {:.2f}, scene without depth {:.2f}, GPU idle between jobs {:.2f}; the ring "
      "waited for the GPU {:.2f} ms; clears skipped {:.1f}; draws with early Z {:.0f}",
      ms(kGpuShadows), ms(kGpuScene), ms(kGpuReflection), ms(kGpu320), ms(kGpuSmaller), ms(kGpuCopies), ms(kGpuClears),
      ms(kGpuOther), ms(kGpuSceneWithoutDepth), ms(kGpuGapBetweenJobs),
      double(core_.NsWaitingForFence() - report_wait_ns_) / 1e6 / frames,
      double(clears_skipped_ - report_skipped_) / frames,
      double(draws_z_early_ - report_z_early_) / frames);
  const auto us = [&](uint32_t e) { return draws ? double(ns_stages_[e] - report_stages_[e]) / double(draws) / 1e3 : 0.0; };
  static constexpr const char* kPhasesSm[3] = {"watching", "APPLYING", "off"};
  X360_REPORT(
      "[deko3d] per frame: {:.2f} swaps instead of copies, {:.2f} restores, {:.2f} cubes with resolved "
      "faces, {:.2f} skies deferred (guard {}), {:.2f} MB of vertices not copied (repeated in the job); "
      "shadow by minimum: phase {}, {} cycles ({} consecutive clean, {} applied), {} differences; per draw on the "
      "ring: prepare {:.2f} us, textures {:.2f}, state {:.2f}, vertices {:.2f}, indices {:.2f}, constants and draw "
      "{:.2f}",
      double(swaps_ - report_swaps_) / frames,
      double(restores_ - report_restores_) / frames,
      double(cubes_refreshed_ - report_cubes_) / frames, double(sky_deferred_ - report_skies_) / frames,
      sky_guard_ == kSkyDeferring ? "passed" : sky_guard_ == kSkyDiscarded ? "discarded" : "watching",
      double(dedupe_.bytes_saved() - report_dedupe_bytes_) / 1048576.0 / frames, kPhasesSm[sm_phase_ % 3],
      sm_cycles_, sm_clean_consecutive_, sm_cycles_applied_, sm_differences_, us(0), us(1), us(2), us(3), us(4), us(5));
  X360_REPORT(
      "[deko3d] per frame: {:.1f} copies on the 3D engine, {:.1f} fragment barriers, {:.2f} front buffers painted "
      "from their target without copying ({} copied in total, {}), {:.2f} bands cleared, {:.2f} repeated copies skipped, {:.2f} reloads into their own target, {:.2f} copies never sampled skipped; constants as differences: "
      "{:.1f} registers and {:.1f} pushes per draw",
      double(copies_3d_ - report_copies_3d_) / frames,
      double(barriers_fragments_ - report_barriers_fragments_) / frames,
      double(front_saved_ - report_front_) / frames, front_copied_,
      front_buffer_off_ ? "OFF because of a late read" : "active", double(bands_completed_ - report_bands_) / frames,
      double(copies_repeated_ - report_repeated_) / frames,
      double(reloads_skipped_ - report_reloads_) / frames,
      double(copies_dead_ - report_dead_) / frames,
      draws ? double(regs_pushed_ - report_regs_pushed_) / double(draws) : 0.0,
      draws ? double(pushes_ - report_pushes_) / double(draws) : 0.0);
  X360_REPORT(
      "[deko3d] texture check: per frame {:.2f} MB read for their hashes, {:.2f} MB saved by "
      "sampling ({:.1f} rechecks with the sample only), {:.1f} deferred by the budget; sampling {} ({} "
      "with both hashes, {} distinct samples in total); {:.0f} % of the draws reuse the previous one's textures; "
      "{:.1f} coherency invalidations",
      double(bytes_hash_ - report_bytes_hash_) / 1048576.0 / frames,
      double(bytes_saved_sample_ - report_bytes_saved_sample_) / 1048576.0 / frames,
      double(samples_hits_ - report_samples_hits_) / frames,
      double(deferred_hashes_ - report_hashes_deferred_) / frames,
      sampling_hashes_ > 0 ? "active" : sampling_hashes_ == 0 ? "OFF" : "not started", samples_checked_,
      samples_distinct_, draws ? 100.0 * double(textures_reused_ - report_textures_reused_) / double(draws) : 0.0,
      double(textures_invalidated_ - report_textures_invalidated_) / frames);
  if (geometry_.active()) {
    const deko::GeometryStore::Stats& g = geometry_.stats();
    const deko::GeometryStore::Stats& a = report_geometry_;
    const auto mb = [&](uint64_t now_b, uint64_t before_b) { return double(now_b - before_b) / 1048576.0 / frames; };
    X360_REPORT(
        "[deko3d] geometry between frames: per frame {:.2f} MB not copied ({:.0f} of {:.0f} lookups), {:.2f} MB "
        "hashed, {:.3f} MB saved ({:.1f} ranges), {:.1f} changes, {:.1f} to the ring without a hash (changing); "
        "{} MB of {} used, {} known ranges; {} evictions, {} without room, {} collisions (in the interval); "
        "sampling {}: {:.0f} checks per sample per frame, {} disagreements in total",
        mb(g.bytes_hits, a.bytes_hits), double(g.hits - a.hits) / frames,
        double(g.queries - a.queries) / frames, mb(g.bytes_hash, a.bytes_hash),
        mb(g.bytes_supported, a.bytes_supported), double(g.supported - a.supported) / frames,
        double(g.changes - a.changes) / frames, double(g.volatiles - a.volatiles) / frames,
        geometry_.bytes_used() >> 20, geometry_.bytes_total() >> 20, geometry_.entries(),
        g.evictions - a.evictions, g.without_room - a.without_room, g.collisions - a.collisions,
        geometry_.sampling() ? (g.samplings > 20000 ? "active" : "with the guard") : "OFF",
        double(g.samplings - a.samplings) / frames, g.disagreements);
  }
  take();
}

// ---- The GPU profile by draw (nfsmw_dk_profile_gpu_s)

void RenderDk::ProfileOnFrameChange() {
  if (!profile_block_) {
    return;
  }
  if (profiling_) {
    // The profiled frame ended: its works are read once the GPU has done them.
    profiling_ = false;
    profile_pending_ = !profile_marks_.empty();
  }
  if (profile_pending_) {
    // Its last work is submitted (the frame closed it); its fence then is its own. Not while it is still the one
    // being recorded.
    if ((core_.OpenWork() && profile_work_ == work_) || !core_.FinishedWork(profile_work_)) {
      return;
    }
    ProfileReport();
    profile_pending_ = false;
    profile_marks_.clear();
  }
  const uint64_t now = deko::NowNs();
  if (now - profile_ns_ >= uint64_t(REXCVAR_GET(nfsmw_dk_profile_gpu_s)) * 1'000'000'000ull) {
    profile_ns_ = now;
    profiling_ = true;
    profile_frame_ = frame_;
    profile_marks_.clear();
  }
}

void RenderDk::ProfileReport() {
  dkMemBlockFlushCpuCache(profile_block_, 0, uint32_t(profile_marks_.size()) * 32);
  static constexpr const char* kCategories[kGpuCategories] = {"other",   "shadows", "scene",  "reflection",
                                                              "320",     "smaller", "copies",  "clears",
                                                              "scene without Z", "gap"};
  struct Sum {
    double ns = 0;
    uint32_t draws = 0;
    uint64_t vertices = 0;
  };
  struct Pass {
    Sum sum;
    uint32_t category = 0, width = 0, height = 0, order = 0;
    uint64_t color = 0, depth = 0;
  };
  std::unordered_map<uint64_t, Pass> passes;
  std::unordered_map<const DkShader*, Sum> per_ps, per_vs;
  std::array<Sum, kGpuCategories> per_category{};
  double total = 0;
  for (size_t i = 0; i < profile_marks_.size(); ++i) {
    uint64_t t0 = 0, t1 = 0;
    std::memcpy(&t0, profile_cpu_ + i * 32 + 8, sizeof(t0));
    std::memcpy(&t1, profile_cpu_ + i * 32 + 24, sizeof(t1));
    const double ns = t1 >= t0 ? double(t1 - t0) * deko::kNsPerUnitGpu : 0.0;
    const ProfileMark& m = profile_marks_[i];
    if (m.repeat) {
      continue;  // the repeat test's extra copy: not part of the frame
    }
    total += ns;
    auto add = [&](Sum& s) {
      s.ns += ns;
      ++s.draws;
      s.vertices += m.vertices;
    };
    auto [pass, fresh] = passes.try_emplace(m.pass);
    if (fresh) {
      pass->second.category = m.category;
      pass->second.width = m.width;
      pass->second.height = m.height;
      pass->second.color = m.color;
      pass->second.depth = m.depth;
      pass->second.order = uint32_t(passes.size());
    }
    add(pass->second.sum);
    add(per_ps[m.ps]);
    add(per_vs[m.vs]);
    add(per_category[std::min<uint32_t>(m.category, kGpuCategories - 1)]);
  }
  std::string categories;
  for (uint32_t c = 0; c < kGpuCategories; ++c) {
    if (per_category[c].draws) {
      categories += fmt::format("{}{} {:.2f} ms in {} draws", categories.empty() ? "" : ", ", kCategories[c],
                                per_category[c].ns / 1e6, per_category[c].draws);
    }
  }
  REXLOG_INFO("[deko3d] GPU profile of frame {}: {} draws measured one by one, {:.2f} ms inside the draws "
              "({} passes); per category: {}",
              profile_frame_, profile_marks_.size(), total / 1e6, passes.size(), categories);
  // The passes that cost most, in frame order within the top.
  std::vector<const Pass*> order_passes;
  for (const auto& [series, pass] : passes) {
    order_passes.push_back(&pass);
  }
  std::sort(order_passes.begin(), order_passes.end(), [](const Pass* a, const Pass* b) { return a->sum.ns > b->sum.ns; });
  for (size_t i = 0; i < std::min<size_t>(order_passes.size(), 12); ++i) {
    const Pass& p = *order_passes[i];
    REXLOG_INFO("[deko3d] GPU profile: pass {} of the frame ({}, {}x{}, color {:016X}, Z {:016X}): {:.2f} ms, {} "
                "draws, {} vertices or indices",
                p.order, kCategories[std::min<uint32_t>(p.category, kGpuCategories - 1)], p.width, p.height, p.color,
                p.depth, p.sum.ns / 1e6, p.sum.draws, p.sum.vertices);
  }
  // The most expensive single draws, with what decides their cost (pixels, textures). The extra copies of the repeat
  // test follow their draw in the marks: listed with it, not on their own.
  auto ms = [&](size_t i) {
    uint64_t t0 = 0, t1 = 0;
    std::memcpy(&t0, profile_cpu_ + i * 32 + 8, sizeof(t0));
    std::memcpy(&t1, profile_cpu_ + i * 32 + 24, sizeof(t1));
    return t1 >= t0 ? double(t1 - t0) * deko::kNsPerUnitGpu / 1e6 : 0.0;
  };
  std::vector<std::pair<double, size_t>> draws;
  for (size_t i = 0; i < profile_marks_.size(); ++i) {
    if (!profile_marks_[i].repeat) {
      draws.emplace_back(ms(i), i);
    }
  }
  std::sort(draws.begin(), draws.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  static constexpr const char* kTimes[5] = {"", "again the same", "with sampler 0", "with empty 1x1 textures",
                                            "writing only target 0"};
  for (size_t k = 0; k < std::min<size_t>(draws.size(), 8); ++k) {
    const size_t i = draws[k].second;
    const ProfileMark& m = profile_marks_[i];
    const auto it = data_shaders_.find(m.ps);
    std::string tests;
    for (size_t j = i + 1; j < profile_marks_.size() && profile_marks_[j].repeat; ++j) {
      tests += fmt::format("; {} {:.2f} ms", kTimes[std::min<uint32_t>(profile_marks_[j].repeat, 4)], ms(j));
    }
    REXLOG_INFO("[deko3d] GPU profile: draw {} ({:.2f} ms): PS {:016X} (n{}), pass {} {}x{}, viewport {:.0f}x{:.0f}, "
                "scissor {}x{}, masks {:04X}, RB_DEPTHCONTROL {:08X}, {} vertices or indices; {} textures, the first "
                "{}x{} format {} sampler {}{}",
                i, draws[k].first, it != data_shaders_.end() ? it->second.hash : 0,
                it != data_shaders_.end() ? it->second.number : 0,
                kCategories[std::min<uint32_t>(m.category, kGpuCategories - 1)], m.width, m.height, m.vp_width,
                m.vp_height, m.scissor_width, m.scissor_height, m.masks, m.depth_control, m.vertices, m.textures,
                m.tex_width, m.tex_height, m.tex_format, m.tex_sampler, tests);
  }
  auto shaders = [&](const std::unordered_map<const DkShader*, Sum>& map, const char* what, size_t how_many) {
    std::vector<std::pair<const DkShader*, Sum>> list(map.begin(), map.end());
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    for (size_t i = 0; i < std::min(list.size(), how_many); ++i) {
      const auto& [shader, sum] = list[i];
      const auto it = data_shaders_.find(shader);
      const ShaderDataDk d = it != data_shaders_.end() ? it->second : ShaderDataDk{};
      REXLOG_INFO("[deko3d] GPU profile: {} {:016X} (n{}, spec {:08X}, variant {:X}): {:.2f} ms in {} draws ({:.1f} "
                  "us per draw, {} vertices or indices); uam: {} registers, {} bytes of code, scratch {}",
                  what, d.hash, d.number, d.spec, d.variant, sum.ns / 1e6, sum.draws,
                  sum.draws ? sum.ns / 1e3 / sum.draws : 0.0, sum.vertices, d.regs, d.bytes_code,
                  d.scratch);
    }
  };
  shaders(per_ps, "PS", 15);
  shaders(per_vs, "VS", 6);
}

// ---- Statistics for the system's report

// ---- Occlusion queries

void RenderDk::BeginOcclusion(uint32_t base) {
  ReadFinishedOcclusions();
  // Every pair may still be waited for (the GPU far behind): this query is not counted, the game gets "visible".
  if (occlusion_pending_.size() + occlusion_open_.size() + 1 >= kPairsOcclusion) {
    ++occlusion_stats_[1];
    occlusion_open_.erase(base);
    return;
  }
  EnsureWork();
  QueryDk c;
  c.pair = occlusion_next_;
  c.drawn = drawn_;
  occlusion_next_ = (occlusion_next_ + 1) % kPairsOcclusion;
  dkCmdBufReportCounter(core_.commands(), DkCounter_SamplesPassed, occlusion_gpu_ + uint64_t(c.pair) * 32);
  occlusion_open_[base] = c;
}

uint64_t RenderDk::FinishOcclusionAsync(uint32_t base) {
  const auto it = occlusion_open_.find(base);
  if (it == occlusion_open_.end()) {
    return 0;
  }
  QueryDk c = it->second;
  occlusion_open_.erase(it);
  // Its box was not drawn (a shader the library lacks, a skipped draw): no count, the game sees it visible.
  if (drawn_ == c.drawn || !core_.OpenWork()) {
    return 0;
  }
  dkCmdBufReportCounter(core_.commands(), DkCounter_SamplesPassed, occlusion_gpu_ + uint64_t(c.pair) * 32 + 16);
  c.ticket = ++occlusion_ticket_;
  c.work = work_;
  occlusion_pending_.push_back(c);
  ++occlusion_stats_[0];
  return c.ticket;
}

bool RenderDk::OcclusionResult(uint64_t ticket, uint64_t& samples) {
  ReadFinishedOcclusions();
  const auto it = occlusion_lists_.find(ticket);
  if (it == occlusion_lists_.end()) {
    return false;
  }
  samples = it->second;
  occlusion_lists_.erase(it);
  ++occlusion_stats_[2];
  occlusion_stats_[3] += samples;
  occlusion_stats_[4] = std::max(occlusion_stats_[4], samples);
  return true;
}

void RenderDk::SendOcclusions() {
  if (core_.OpenWork() && !occlusion_pending_.empty() && occlusion_pending_.back().work == work_) {
    CloseWork();  // the next draw opens another
  }
}

void RenderDk::ReadFinishedOcclusions() {
  while (!occlusion_pending_.empty()) {
    const QueryDk& c = occlusion_pending_.front();
    if ((core_.OpenWork() && c.work == work_) || !core_.FinishedWork(c.work)) {
      break;
    }
    dkMemBlockFlushCpuCache(occlusion_block_, c.pair * 32, 32);
    uint64_t start = 0, end = 0;
    std::memcpy(&start, occlusion_cpu_ + size_t(c.pair) * 32, 8);
    std::memcpy(&end, occlusion_cpu_ + size_t(c.pair) * 32 + 16, 8);
    occlusion_lists_[c.ticket] = end >= start ? end - start : 0;
    occlusion_pending_.pop_front();
  }
  // Tickets the system gave up on (it answered "visible" after waiting too long): forgotten.
  if (occlusion_lists_.size() > kPairsOcclusion) {
    for (auto it = occlusion_lists_.begin(); it != occlusion_lists_.end();) {
      it = it->first + kPairsOcclusion < occlusion_ticket_ ? occlusion_lists_.erase(it) : std::next(it);
    }
  }
}

void RenderDk::OcclusionStats(uint64_t values[5]) const { std::copy(occlusion_stats_, occlusion_stats_ + 5, values); }

DrawStats RenderDk::GetDrawStats() const {
  DrawStats e;
  e.drawn = drawn_;
  e.rejected = rejected_;
  e.textures = textures_.size();
  e.uploads_texture = textures_uploads_;
  e.megabytes_textures = bytes_textures_ >> 20;
  for (const auto& [cause, times] : causes_) {
    e.causes.emplace_back(cause, times);
  }
  std::sort(e.causes.begin(), e.causes.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  return e;
}

void RenderDk::Stats(uint64_t& copies, uint64_t& clears, uint64_t& presented, uint64_t& rejections) const {
  copies = copies_;
  clears = clears_;
  presented = presented_;
  rejections = rejected_;
}

void RenderDk::GpuTime(uint64_t& nanoseconds, uint64_t& jobs) const {
  nanoseconds = gpu_ns_;
  jobs = gpu_jobs_;
}
void RenderDk::GpuWaits(uint64_t& times, uint64_t& nanoseconds) const { times = nanoseconds = 0; }
void RenderDk::RecordCost(uint64_t cost[6]) const { std::fill(cost, cost + 6, 0); }
void RenderDk::PipelineStats(std::array<uint64_t, kGpuCategories>& fragments,
                                    std::array<uint64_t, kGpuCategories>& vertices,
                                    std::array<uint64_t, kGpuCategories>& primitives) const {
  fragments.fill(0);
  vertices.fill(0);
  primitives.fill(0);
}
void RenderDk::CopiesPerSize(std::array<uint64_t, 4>& copies, std::array<uint64_t, 4>& pixels) const {
  copies.fill(0);
  pixels.fill(0);
}
void RenderDk::PerShaderStats(std::vector<uint64_t>& fragments, std::vector<uint64_t>& draws,
                                     uint64_t& frames) const {
  fragments.clear();
  draws.clear();
  frames = 0;
}
void RenderDk::IntervalsBetweenSwaps(std::array<uint64_t, kBucketsSwap>& buckets, uint64_t& overlaps,
                                    double& worst_ms) const {
  buckets = buckets_swap_;
  overlaps = 0;
  worst_ms = worst_swap_ms_;
}
void RenderDk::PresentCost(uint64_t cost[12]) const { std::fill(cost, cost + 12, 0); }

std::unique_ptr<NativeTargets> CreateDeko3dTargets(deko::Deko3dProvider* provider, rex::memory::Memory* memory,
                                                    rex::x360::RenderHooks& hooks) {
  if (!provider) {
    return nullptr;
  }
  return std::make_unique<RenderDk>(*provider, memory, hooks);
}


// ---- The frame dump (RequestDump)

void RenderDk::DumpResolved(const ImageDk& image, uint32_t base, uint32_t guest_format) {
  uint32_t bpp = 0;
  switch (image.format) {
    case DkImageFormat_RGBA8_Unorm:
    case DkImageFormat_RGB10A2_Unorm:
    case DkImageFormat_R32_Float:
    case DkImageFormat_RG16_Float:
    case DkImageFormat_Z24S8:
      bpp = 4;
      break;
    case DkImageFormat_RGBA16_Float:
    case DkImageFormat_RG32_Float:
      bpp = 8;
      break;
    default:
      return;
  }
  const uint32_t bytes = image.width * image.height * bpp;
  if (dump_.size() >= 64 || dump_used_ + bytes > kBytesDump) {
    return;
  }
  BeforeTransfer();
  const DkImageView view = FullView(image.image);
  const DkImageRect rect = {0, 0, 0, image.width, image.height, 1};
  const DkCopyBuf target = {dump_gpu_ + dump_used_, image.width * bpp, bytes};
  dkCmdBufCopyImageToBuffer(core_.commands(), &view, &rect, &target, 0);
  dump_.push_back({dump_used_, image.width, image.height, bpp, base, guest_format, image.format});
  dump_used_ += (bytes + 255) & ~255u;
}

void RenderDk::FinishDump() {
  dumping_ = false;
  CloseWork();
  provider_.device().WaitInactive();
  dkMemBlockFlushCpuCache(dump_block_, 0, std::max<uint32_t>(dump_used_, 256));  // what the GPU wrote
  char name[128];
  std::snprintf(name, sizeof(name), "dump_%02u", dumps_++);
  const std::filesystem::path folder = rex::filesystem::GetExecutableFolder() / name;
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  // The bytes are copied out here (the block is reused by the next dump); converting and writing them go to a thread of
  // their own, so the ring thread (and the game waiting on it) does not stop for the SD card.
  std::vector<std::vector<uint8_t>> copies(dump_.size());
  for (size_t n = 0; n < dump_.size(); ++n) {
    const DumpEntry& e = dump_[n];
    copies[n].assign(dump_cpu_ + e.offset, dump_cpu_ + e.offset + size_t(e.width) * e.height * e.bpp);
  }
  REXLOG_INFO("[deko3d] dump: {} resolved textures copied, being written to {}", dump_.size(), folder.string());
  EnqueueSdWrite([entries = std::move(dump_), copies = std::move(copies), folder]() {
  char name[128];
  for (size_t n = 0; n < entries.size(); ++n) {
    const DumpEntry& e = entries[n];
    const uint8_t* data = copies[n].data();
    const size_t texels = size_t(e.width) * e.height;
    std::vector<float> c(texels * 4, 0.0f);
    bool alpha = false;
    for (size_t i = 0; i < texels; ++i) {
      float* t = &c[i * 4];
      uint32_t v = 0;
      std::memcpy(&v, data + i * e.bpp, 4);
      switch (e.format) {
        case DkImageFormat_RGBA8_Unorm:
          for (int k = 0; k < 4; ++k) t[k] = float((v >> (8 * k)) & 0xFF) / 255.0f;
          alpha = true;
          break;
        case DkImageFormat_RGB10A2_Unorm:
          for (int k = 0; k < 3; ++k) t[k] = float((v >> (10 * k)) & 0x3FF) / 1023.0f;
          t[3] = float(v >> 30) / 3.0f;
          alpha = true;
          break;
        case DkImageFormat_R32_Float:
          std::memcpy(&t[0], &v, 4);
          t[1] = t[2] = t[0];
          break;
        case DkImageFormat_RG16_Float:
          t[0] = HalfToFloat(uint16_t(v));
          t[1] = HalfToFloat(uint16_t(v >> 16));
          break;
        case DkImageFormat_RGBA16_Float: {
          uint16_t h[4];
          std::memcpy(h, data + i * 8, 8);
          for (int k = 0; k < 4; ++k) t[k] = HalfToFloat(h[k]);
          alpha = true;
          break;
        }
        case DkImageFormat_RG32_Float:
          std::memcpy(&t[0], data + i * 8, 4);
          std::memcpy(&t[1], data + i * 8 + 4, 4);
          break;
        case DkImageFormat_Z24S8:
          t[0] = float(v & 0xFFFFFF);  // normalized below by the image's range
          t[3] = float(v >> 24) / 255.0f;
          break;
        default:
          break;
      }
    }
    // Floats and depth are scaled by the image's range, written in the name.
    const bool depth = e.format == DkImageFormat_Z24S8;
    const bool floating = e.format == DkImageFormat_R32_Float || e.format == DkImageFormat_RG16_Float ||
                          e.format == DkImageFormat_RGBA16_Float || e.format == DkImageFormat_RG32_Float;
    float min = 0.0f, max = 1.0f;
    if (depth || floating) {
      min = depth ? c[0] : 0.0f;
      max = depth ? c[0] : 1.0f;
      for (size_t i = 0; i < texels; ++i) {
        for (int k = 0; k < (depth ? 1 : 3); ++k) {
          const float x = c[i * 4 + k];
          if (std::isfinite(x)) {
            min = std::min(min, x);
            max = std::max(max, x);
          }
        }
      }
      if (depth) {
        for (size_t i = 0; i < texels; ++i) c[i * 4 + 1] = c[i * 4 + 2] = c[i * 4];
      }
    }
    const float scale = max > min ? 1.0f / (max - min) : 1.0f;
    std::vector<uint8_t> bgr(texels * 3), a(texels * 3);
    for (size_t i = 0; i < texels; ++i) {
      for (int k = 0; k < 3; ++k) {
        const float x = std::clamp((c[i * 4 + k] - min) * scale, 0.0f, 1.0f);
        bgr[i * 3 + (2 - k)] = uint8_t(x * 255.0f + 0.5f);
      }
      const uint8_t on = uint8_t(std::clamp(c[i * 4 + 3], 0.0f, 1.0f) * 255.0f + 0.5f);
      a[i * 3] = a[i * 3 + 1] = a[i * 3 + 2] = on;
    }
    std::snprintf(name, sizeof(name), "%02u_%08X_%ux%u_g%u%s_range_%g_%g", unsigned(n), e.base, e.width, e.height,
                  e.guest_format, depth ? "_z" : "", double(min), double(max));
    WriteBmp(folder / (std::string(name) + ".bmp"), e.width, e.height, bgr);
    if (alpha) {
      WriteBmp(folder / (std::string(name) + "_alpha.bmp"), e.width, e.height, a);
    }
  }
  REXLOG_INFO("[deko3d] dump: {} textures written to {}", entries.size(), folder.string());
  });
  dump_.clear();
}


// ---- Background writes to the SD card (EnqueueSdWrite)

void EnqueueSdWrite(std::function<void()> write) {
  struct Writer {
    std::mutex lock;
    std::condition_variable has;
    std::deque<std::function<void()>> queue;
    // DAO: a std::thread (DAO's Switch build has them; never detached, the writer is never destroyed) instead of
    // rex::thread::Thread, which is not in DAO's copy.
    std::unique_ptr<std::thread> thread;
  };
  static Writer* e = new Writer();  // never destroyed: its thread lives as long as the process
  {
    std::lock_guard<std::mutex> l(e->lock);
    e->queue.push_back(std::move(write));
    if (!e->thread) {
      e->thread = std::make_unique<std::thread>([] {
        for (;;) {
          std::function<void()> task;
          {
            std::unique_lock<std::mutex> l(e->lock);
            e->has.wait(l, [] { return !e->queue.empty(); });
            task = std::move(e->queue.front());
            e->queue.pop_front();
          }
          task();
        }
      });
      if (!e->thread) {
        // No thread: done here, as before.
        auto task = std::move(e->queue.back());
        e->queue.pop_back();
        task();
        return;
      }
    }
  }
  e->has.notify_one();
}

}  // namespace rex::x360
