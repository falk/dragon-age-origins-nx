// rex::deko3d (from nfsmw-nx): the shader compile worker (docs/HowToDeko3d.md, section 3.3). Switch only.
//
// uam is not reentrant (Mesa's GLSL front end keeps one static context) and recurses deeply, so every compile in
// the process runs here: one thread with an 8 MB stack at priority 0x3B (0x3C is invalid for an application and
// made thread creation fail with 0xE001 in SwitchWakerHD), sleeping on a condition variable when there is no work.
// A self-test compile at start writes "uam ready" or "SELF-TEST FAILED" to the log.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rex::deko3d {

class Compiler {
 public:
  struct Result {
    bool ok = false;
    std::vector<uint8_t> dksh;
    std::string log;  // uam's lines; may be set when ok
  };
  using Done = std::function<void(Result)>;
  enum class Stage { kVertices, kGeometry, kFragments };

  // Starts the thread. Ends the process if it cannot be created.
  Compiler();
  // Stops it after the current compile; queued work that has not started is dropped.
  ~Compiler();
  Compiler(const Compiler&) = delete;
  Compiler& operator=(const Compiler&) = delete;

  // GLSL to DKSH, waiting for the result (the presenter's own shaders, at start).
  Result Compile(bool vertices, std::string glsl);
  Result Compile(Stage stage, std::string glsl);
  // The same without waiting: `done` runs on the worker thread.
  void Enqueue(bool vertices, std::string glsl, Done done);
  void Enqueue(Stage stage, std::string glsl, Done done);
  // Compiles waiting or queued and not finished.
  uint32_t Pending() const;

 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

}  // namespace rex::deko3d

// NFS's renderer code (nfsmw_pal/src/nfsmw_dk_*) still names these nfsmw::deko::..., until it is renamed.
namespace nfsmw::deko {
using namespace ::rex::deko3d;
}  // namespace nfsmw::deko
