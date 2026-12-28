// rex::deko3d (from nfsmw-nx): the DKSH cache file (docs/HowToDeko3d.md, section 3.3).
//
// One DKSH per (SPIR-V, specialization value, variant): the SPIR-V the renderer converts (a library shader, or
// its color-write pruning or early depth variant), constant_id 0 masked to the bits the shader reads
// (SpecializationMask), and for a vertex shader the interpolators it keeps (SpirvAGlsl's `outputs`; 0 for
// pixel shaders). The file is made by shaders/dksh/nfsmw_dksh on the PC, or by the console's compile worker, and
// kept on the SD card. It is made from the game's shaders, so it is never distributed.
//
// The DKSH depends on more than the key: uam and its patches, SPIRV-Cross, and sdk/src/ui/deko3d/glsl.cpp. Their identity
// (CompilerId) is in the header, and a cache made by another one is not loaded: the lesson of NVK's shader
// cache, which kept old compiled shaders after a compiler fix (docs/shaders.md).
//
// Layout, little-endian:
//   0  "NFDK"            4  version (2)        8  XXH3 of CompilerId()
//   16 entries           20 0                  24 XXH3 of the bytes from 32 to the end
//   32 entries x {u64 SPIR-V fingerprint, u32 specialization value, u32 variant, u32 DKSH bytes, u32 0}, sorted
//      by key
//   then the DKSH of each entry, in the same order, each starting at a multiple of 4.

#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace rex::deko3d {

// "uam ... ; SPIRV-Cross ... ; GLSL revision N". Change the first two with tools/fetch_thirdparty.py's commits.
std::string CompilerId();

// XXH3 of the SPIR-V words as given to SpirvAGlsl.
uint64_t HashSpirv(std::span<const uint32_t> spirv);

class CacheDksh {
 public:
  // Replaces the content with the file's. false (and empty) if it is not a cache of this compiler or is damaged;
  // `reason` says why, to log it.
  bool Load(std::span<const uint8_t> file, std::string& reason);
  std::vector<uint8_t> Serialize() const;

  struct Key {
    uint64_t hash = 0;
    uint32_t specialization = 0;
    uint32_t variant = 0;
    uint32_t remaps = 0;  // vertex shaders: the input remap codes folded in (0: read from the constants)
    uint32_t zero = 0;    // keeps the struct free of padding (its bytes are hashed)
    auto operator<=>(const Key&) const = default;
  };
  // nullptr if it is not there. Valid until the next Add or Load.
  const std::vector<uint8_t>* Find(const Key& key) const;
  void Add(const Key& key, std::vector<uint8_t> dksh);
  size_t size() const { return entries_.size(); }
  const std::map<Key, std::vector<uint8_t>>& entries() const { return entries_; }

 private:
  std::map<Key, std::vector<uint8_t>> entries_;
};

}  // namespace rex::deko3d

// NFS's renderer code (nfsmw_pal/src/nfsmw_dk_*) still names these nfsmw::deko::..., until it is renamed.
namespace nfsmw::deko {
using namespace ::rex::deko3d;
}  // namespace nfsmw::deko
