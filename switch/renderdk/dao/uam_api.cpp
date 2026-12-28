// DAO: uam::compile over upstream uam's DekoCompiler (compiler_iface.h), with the in-memory
// DKSH output (DekoCompiler::OutputDkshToMemory) of the uam build DAO links. uam writes its
// errors to stderr; the result only says that it failed.
#include "uam_api.h"

#include <cstdlib>

#include "compiler_iface.h"

namespace uam {

void init(bool) {}

Result compile(Stage stage, const char* glsl) {
  Result result;
  DekoCompiler compiler{stage == Stage::Vertex     ? pipeline_stage_vertex
                        : stage == Stage::Geometry ? pipeline_stage_geometry
                                                   : pipeline_stage_fragment};
  if (!compiler.CompileGlsl(glsl)) {
    result.log = "uam: the GLSL did not compile";
    return result;
  }
  void* data = nullptr;
  uint32_t size = 0;
  if (!compiler.OutputDkshToMemory(&data, &size)) {
    result.log = "uam: no DKSH";
    return result;
  }
  result.dksh.assign(static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
  free(data);
  result.ok = true;
  return result;
}

void shutdown() {}

}  // namespace uam
