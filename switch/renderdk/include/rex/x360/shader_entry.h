// Universal Xbox 360 shader descriptor: what a game's shader library hands the renderer for one translated shader.
//
// The game identifies the Xbox 360 microcode of each draw and looks up the matching entry. The renderer reads only
// the universal fields here (the SPIR-V to compile, the vertex elements, the samplers, the output and discard
// masks); it never touches the game's own storage. `game` is an opaque escape hatch for the game's library (its
// container pointer, a map key); the renderer never dereferences it. `hash` is the fingerprint of the masked
// microcode (identification); `container_hash` is the fingerprint of the original container, which a game may
// use to recognise specific shaders (its sky, glow or composition passes).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rex::x360 {

struct VertexFetchElement {
  uint16_t instruction = 0;  // index of the fetch instruction in the microcode
  uint8_t usage = 0;           // DeclUsage: 0 position, 3 normal, 5 texcoord, 10 color...
  uint8_t usage_index = 0;
  // The fetch reads at an index the shader computes (its source is not r0.x, the vertex's own index): Dead Space
  // 2's particles read one record per particle at vertex / 4. The translated shader reads it from a storage buffer
  // itself (dsVfetch, descriptor `k` = this element's position in `elements`); the renderer binds the whole buffer
  // and describes the fetch instead of making it a vertex attribute.
  bool manual = false;
  bool rounded = false;  // is_index_rounded: the index is rounded, not truncated
};

struct ShaderSampler {
  uint16_t reg = 0;
  uint16_t type = 0;  // D3DXPARAMETER_TYPE: 10-12 = 2D, 13 = 3D, 14 = cube
  bool map_shadows = false;
};

struct ShaderEntry {
  std::span<const uint32_t> spirv;  // the translated SPIR-V, owned by the game's library
  const void* game = nullptr;      // opaque: the game's own container/key; the renderer never reads it
  bool vertices = false;
  uint32_t number = 0;              // position in the library, for reports
  std::vector<uint32_t> microcode;  // in host byte order, with the fetches masked
  uint64_t hash = 0;              // XXH3 of that masked microcode (identification)
  uint64_t container_hash = 0;   // XXH3 of the original container (a game recognises its own passes)
  std::vector<VertexFetchElement> elements;
  std::vector<ShaderSampler> samplers;
  uint32_t outputs = 0;  // pixel shader: bits COLOR0..3 and DEPTH (PixelShaderOutputs)
  uint32_t kills = 0;
  bool discards = false;
  bool shadow_min = false;
  uint32_t constants_bytes = 256 * 16;
  // DAO: the library's GLSL (SPIRV-Cross on the PC); the renderer compiles it with uam through
  // GlslFromLibrary instead of converting `spirv` (which stays for SpecializationMask).
  std::string glsl;
  uint64_t glsl_salt = 0;
  // Writes its textures back into the bound targets at each pixel's own position (DAO's xenonreload).
  bool reload = false;
  // Unconditionally overwrites the full bound color target 0 (post-process quad: skips RestoreContents after swap).
  bool fullscreen_overwrite = false;
  // Vertex shader that emits a full-screen clear triangle/quad (e.g. screencolorclear.vsh.fxo).
  bool fullscreen_clear_vs = false;
};

}  // namespace rex::x360
