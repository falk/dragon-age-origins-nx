#pragma once
// DAO: the library interface RenderDk's compile worker expects from uam (rexglue-sdk-nx builds a
// uam fork that has one), over upstream uam's DekoCompiler: switch/renderdk/dao/uam_api.cpp.
#include <cstdint>
#include <string>
#include <vector>

namespace uam {

enum class Stage { Vertex, Geometry, Fragment };

struct Result {
  bool ok = false;
  std::vector<uint8_t> dksh;
  std::string log;
};

void init(bool quiet);
Result compile(Stage stage, const char* glsl);
void shutdown();

}  // namespace uam
