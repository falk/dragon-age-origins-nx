// rex::deko3d (from nfsmw-nx): SPIR-V of the deko3d library to GLSL for uam. See rex/ui/deko3d/glsl.h.
//
// DAO: SPIRV-Cross runs on the PC (switch/shaders/dao_spirv.sh), so the console gets the library's GLSL and
// GlslFromLibrary (below, after rexglue-sdk-nx 678f3ff's GlslTraductor) does what SpirvAGlsl did on top of
// SPIRV-Cross: what the shader reads from its declarations, the specialization value, the outputs to drop.

#include <rex/ui/deko3d/glsl.h>

#include <cctype>
#include <cstdio>
#include <exception>

namespace rex::deko3d {
namespace {

// What the deko3d SPIR-V must not ask for: uam's front end (Mesa 19's GLSL) has none of it. Each would mean that
// something compiled without -DNFSMW_DEKO3D, or that shader_common.h's deko3d branch let a path through.
constexpr const char* kExtensionsForbidden[] = {
    "GL_EXT_buffer_reference", "GL_ARB_gpu_shader_int64", "GL_EXT_shader_explicit_arithmetic_types",
    "GL_EXT_nonuniform_qualifier", "GL_EXT_samplerless_texture_functions",
};

// The index after `g_UboX.v[...]`, when there is one and it is not an integer literal: a dynamic component of a
// UBO vector, which uam reads as .x every time (HowToDeko3d.md, section 6, item 12). XenosRecomp's constants
// always index with literals; this guards against a new helper or rewrite that does not.
void FindDynamicComponents(const std::string& glsl, std::vector<std::string>& warnings) {
  for (size_t at = glsl.find("g_Ubo"); at != std::string::npos; at = glsl.find("g_Ubo", at + 1)) {
    size_t i = glsl.find(".v[", at);
    if (i == std::string::npos || i > at + 24) {
      continue;
    }
    // the closing bracket of the vector index, with nested brackets
    i += 3;
    int depth = 1;
    while (i < glsl.size() && depth) {
      depth += glsl[i] == '[' ? 1 : glsl[i] == ']' ? -1 : 0;
      ++i;
    }
    if (i >= glsl.size() || glsl[i] != '[') {
      continue;
    }
    const size_t end = glsl.find(']', i);
    const std::string index = glsl.substr(i + 1, end == std::string::npos ? 0 : end - i - 1);
    bool literal = !index.empty();
    for (char c : index) {
      literal &= std::isdigit(static_cast<unsigned char>(c)) || c == 'u';
    }
    if (!literal) {
      const size_t line = glsl.rfind('\n', at) + 1;
      warnings.push_back("dynamic component of a UBO vector: " +
                       glsl.substr(line, glsl.find('\n', at) - line));
    }
  }
}

// Whether word k of a SPIR-V instruction (k = 0 is the opcode word) is a literal rather than an id. Before the first
// OpFunction only OpTypeArray's length, OpSpecConstantComposite's members and OpVariable's initializer can name a
// constant (OpSpecConstantOp is handled by the caller): everything else there is a literal, a type or a variable.
// In functions, the literal operands of the instructions DXC writes; any other position counts as an id.
bool LiteralOperand(uint32_t op, size_t k, bool in_functions) {
  if (op == 5 || op == 6 || op == 71 || op == 72 || op == 8) {  // OpName, OpMemberName, OpDecorate, ..., OpLine
    return true;
  }
  if (!in_functions) {
    switch (op) {
      case 28: return k != 3;  // OpTypeArray: its length
      case 45: return k < 3;   // OpSpecConstantComposite
      case 59: return k != 4;  // OpVariable: its initializer
      default: return true;
    }
  }
  switch (op) {
    case 54: return k == 3;                      // OpFunction: function control
    case 59: return k == 3;                      // OpVariable: storage class
    case 12: return k == 4;                      // OpExtInst: instruction number
    case 61: return k >= 4;                      // OpLoad: memory access
    case 62: case 63: return k >= 3;             // OpStore, OpCopyMemory: memory access
    case 79: return k >= 5;                      // OpVectorShuffle: components
    case 81: return k >= 4;                      // OpCompositeExtract: indexes
    case 82: return k >= 5;                      // OpCompositeInsert: indexes
    case 246: return k >= 3;                     // OpLoopMerge: loop control
    case 247: return k >= 2;                     // OpSelectionMerge: selection control
    case 250: return k >= 4;                     // OpBranchConditional: weights
    case 251: return k >= 3 && (k - 3) % 2 == 0;  // OpSwitch: case values
    // Image instructions: their image operands mask (the ids after it are operands)
    case 87: case 88: case 91: case 92: case 95: case 98: return k == 5;
    case 89: case 90: case 93: case 94: case 96: case 97: return k == 6;
    case 99: return k == 4;  // OpImageWrite
    default: return false;
  }
}

// The vertex shader outputs at the `remove` locations as plain globals: `layout(location = N) out vec4 x;` becomes
// `vec4 x;`. Nothing reads them, so Mesa's front end in uam drops their writes and everything that only fed them.
// (SPIRV-Cross's mask_stage_output_by_location only acts in its MSL backend.) false if a declaration is not there
// in that form.
bool RemoveOutputs(std::string& glsl, uint32_t remove, std::string& error) {
  for (uint32_t location = 0; location < 32; ++location) {
    if (!(remove & (1u << location))) {
      continue;
    }
    const std::string prefix = "layout(location = " + std::to_string(location) + ") out ";
    size_t at = glsl.find("\n" + prefix);
    if (at == std::string::npos) {
      error = "output not found at location " + std::to_string(location);
      return false;
    }
    ++at;
    const size_t end = glsl.find(';', at);
    const std::string rest = glsl.substr(at + prefix.size(), end - at - prefix.size());  // "vec4 name"
    if (end == std::string::npos || rest.find(' ') == std::string::npos || rest.find('(') != std::string::npos ||
        rest.rfind("flat ", 0) == 0 || rest.rfind("noperspective ", 0) == 0) {
      error = "output with an unexpected shape: " + glsl.substr(at, end - at);
      return false;
    }
    glsl.replace(at, end - at, rest);
  }
  return true;
}

}  // namespace

uint32_t SpecializationMask(std::span<const uint32_t> spirv) {
  constexpr uint32_t kOpConstant = 43, kOpSpecConstantOp = 52, kOpFunction = 54, kOpDecorate = 71,
                     kOpIEqual = 170, kOpINotEqual = 171, kOpBitwiseAnd = 199, kDecorationSpecId = 1;
  constexpr uint32_t kAll = ~0u;
  // Bits a value of the renderer never has (bits 24-30 of shader_common.h): a comparison with a literal that has
  // any of them is always false.
  constexpr uint32_t kBitsNeverUsed = 0x7F000000u;
  if (spirv.size() < 5 || spirv[0] != 0x07230203u) {
    return kAll;
  }
  auto walk = [&](auto&& fn) {
    for (size_t i = 5; i < spirv.size();) {
      const uint32_t n = spirv[i] >> 16;
      if (n == 0 || i + n > spirv.size()) {
        return false;
      }
      fn(spirv[i] & 0xFFFFu, spirv.subspan(i, n));
      i += n;
    }
    return true;
  };
  uint32_t constant = 0;  // the id of constant_id 0
  std::vector<std::pair<uint32_t, uint32_t>> literals;  // OpConstant id, 32-bit value
  if (!walk([&](uint32_t op, std::span<const uint32_t> w) {
        if (op == kOpDecorate && w.size() == 4 && w[2] == kDecorationSpecId && w[3] == 0) {
          constant = w[1];
        } else if (op == kOpConstant && w.size() == 4) {
          literals.push_back({w[2], w[3]});
        }
      })) {
    return kAll;
  }
  if (!constant) {
    return 0;
  }
  auto literal = [&](uint32_t id, uint32_t& value) {
    for (const auto& [i, v] : literals) {
      if (i == id) {
        value = v;
        return true;
      }
    }
    return false;
  };
  uint32_t mask = 0;
  bool unknown = false;
  bool in_functions = false;  // past the first OpFunction: the module's global section is over
  walk([&](uint32_t op, std::span<const uint32_t> w) {
    in_functions |= op == kOpFunction;
    if (op == kOpSpecConstantOp && w.size() == 6 && (w[4] == constant || w[5] == constant)) {
      uint32_t value;
      if (!literal(w[4] == constant ? w[5] : w[4], value)) {
        unknown = true;
      } else if (w[3] == kOpBitwiseAnd) {
        mask |= value;
      } else if (!((w[3] == kOpIEqual || w[3] == kOpINotEqual) && (value & kBitsNeverUsed))) {
        unknown = true;
      }
      return;
    }
    // Any other operand that is the constant's id: a use this does not understand. Literal operands are skipped
    // where they are known to be (a literal that happens to equal the id, a type width or a switch case, would
    // only cost the masking; an operand wrongly taken as a literal would be a wrong DKSH, so only those listed).
    for (size_t k = 1; k < w.size(); ++k) {
      if (w[k] == constant && !LiteralOperand(op, k, in_functions)) {
        unknown = true;
      }
    }
  });
  return unknown ? kAll : mask;
}

GlslDeko GlslFromLibrary(std::string_view text, bool vertex, uint32_t specialization, uint32_t outputs) {
  GlslDeko r;
  r.vertices = vertex;
  uint32_t dropped = 0;  // vertex shader outputs that become plain globals (RemoveOutputs)
  // Each `layout(` declaration at the start of a line: its qualifiers, then the rest of the line.
  for (size_t at = text.find("layout("); at != std::string_view::npos; at = text.find("layout(", at + 7)) {
    if (at && text[at - 1] != '\n') {
      continue;
    }
    const size_t close = text.find(')', at);
    const size_t line_end = text.find('\n', at);
    if (close == std::string_view::npos || close > line_end) {
      continue;
    }
    const std::string qualifiers(text.substr(at + 7, close - at - 7));
    const std::string_view rest = text.substr(close + 1, line_end - close - 1);
    unsigned index = 0;
    if (const size_t l = qualifiers.find("location ="); l != std::string::npos) {
      if (std::sscanf(qualifiers.c_str() + l + 10, "%u", &index) != 1 || index >= 32) {
        continue;
      }
      if (!vertex && rest.starts_with(" in ")) {
        r.interpolators |= 1u << index;
      } else if (vertex && rest.starts_with(" out ")) {
        if (outputs & (1u << index)) {
          r.interpolators |= 1u << index;
        } else {
          dropped |= 1u << index;
        }
      }
      continue;
    }
    const size_t b = qualifiers.find("binding =");
    if (b == std::string::npos || std::sscanf(qualifiers.c_str() + b + 9, "%u", &index) != 1) {
      continue;
    }
    if (rest.starts_with(" uniform sampler")) {
      if (index >= kMaxTextures) {
        r.error = "texture at binding " + std::to_string(index) + ", past deko3d's 32";
        return r;
      }
      r.textures |= 1u << index;
      if (rest.starts_with(" uniform sampler3D")) {
        r.textures_3d |= 1u << index;
      } else if (rest.starts_with(" uniform samplerCube")) {
        r.textures_cube |= 1u << index;
      } else if (rest.starts_with(" uniform sampler2DShadow")) {
        r.textures_shadow |= 1u << index;
      }
    } else if (rest.starts_with(" uniform ")) {
      if (index >= kMaxUbos) {
        r.error = "UBO at binding " + std::to_string(index) + ", past deko3d's 16";
        return r;
      }
      r.ubos |= 1u << index;
    }
  }

  // SPIRV-Cross writes `#ifndef SPIRV_CROSS_CONSTANT_ID_0 / #define SPIRV_CROSS_CONSTANT_ID_0 0u`: the value goes
  // right after #version, so the text says which variant it is and Mesa's front end folds what depends on it.
  const size_t version = text.find("#version");
  const size_t after_version = version == std::string_view::npos ? 0 : text.find('\n', version) + 1;
  char define[64];
  std::snprintf(define, sizeof(define), "#define SPIRV_CROSS_CONSTANT_ID_0 0x%08Xu\n", specialization);
  r.glsl.reserve(text.size() + 64);
  r.glsl.assign(text.substr(0, after_version));
  if (!after_version) {
    r.glsl = "#version 460\n";
  }
  r.glsl += define;
  r.glsl += text.substr(after_version);

  if (dropped && !RemoveOutputs(r.glsl, dropped, r.error)) {
    r.glsl.clear();
    return r;
  }
  for (const char* extension : kExtensionsForbidden) {
    if (r.glsl.find(extension) != std::string::npos) {
      r.error = std::string("the GLSL asks for ") + extension + ", which uam lacks";
      r.glsl.clear();
      return r;
    }
  }
  FindDynamicComponents(r.glsl, r.warnings);
  return r;
}

}  // namespace rex::deko3d
