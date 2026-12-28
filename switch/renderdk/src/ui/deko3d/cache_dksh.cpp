// rex::deko3d (from nfsmw-nx): the DKSH cache file. See rex/ui/deko3d/cache_dksh.h.

#include <rex/ui/deko3d/cache_dksh.h>

#include <rex/ui/deko3d/glsl.h>

#include <cstring>
// The same xxHash setup as nfsmw_shader_library.cpp (reads through memcpy: see the note there).
#if defined(XXH_IMPLEM_13a8737387)
#error "xxhash.h was already included with its implementation before this point: XXH_FORCE_MEMORY_ACCESS 0 would come too late"
#endif
#undef XXH_FORCE_MEMORY_ACCESS
#define XXH_FORCE_MEMORY_ACCESS 0
#define XXH_INLINE_ALL
#include <xxhash.h>

namespace rex::deko3d {
namespace {

constexpr uint32_t kMagic = 0x4B44464Eu;  // "NFDK"
constexpr uint32_t kVersion = 2;
constexpr size_t kHeader = 32;
constexpr size_t kEntry = 24;
constexpr uint32_t kMaxEntries = 1u << 16;
constexpr uint32_t kMaxDksh = 1u << 20;

uint32_t U32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v;
}
uint64_t U64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}
void Set(std::vector<uint8_t>& d, size_t at, const void* v, size_t n) { std::memcpy(d.data() + at, v, n); }

uint64_t HashId() {
  const std::string id = CompilerId();
  return XXH3_64bits(id.data(), id.size());
}

}  // namespace

std::string CompilerId() {
  return "uam 1.1.0 + switch/uam/uam.patch (no dual issue, stall 2 before a block, defined sched); SPIRV-Cross vulkan-sdk-1.4.363.0; GLSL revision " +
         std::to_string(kRevisionGlsl);
}

uint64_t HashSpirv(std::span<const uint32_t> spirv) { return XXH3_64bits(spirv.data(), spirv.size_bytes()); }

bool CacheDksh::Load(std::span<const uint8_t> file, std::string& reason) {
  entries_.clear();
  if (file.size() < kHeader || U32(file.data()) != kMagic) {
    reason = "not a DKSH cache";
    return false;
  }
  if (U32(file.data() + 4) != kVersion) {
    reason = "another version of the format";
    return false;
  }
  if (U64(file.data() + 8) != HashId()) {
    reason = "made by another compiler (expected: " + CompilerId() + ")";
    return false;
  }
  const uint32_t n = U32(file.data() + 16);
  if (n > kMaxEntries || file.size() < kHeader + size_t(n) * kEntry ||
      XXH3_64bits(file.data() + kHeader, file.size() - kHeader) != U64(file.data() + 24)) {
    reason = "damaged";
    return false;
  }
  size_t data = kHeader + size_t(n) * kEntry;
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t* e = file.data() + kHeader + size_t(i) * kEntry;
    const uint32_t bytes = U32(e + 16);
    if (bytes > kMaxDksh || data + bytes > file.size()) {
      entries_.clear();
      reason = "damaged";
      return false;
    }
    entries_[{U64(e), U32(e + 8), U32(e + 12), U32(e + 20)}].assign(file.data() + data, file.data() + data + bytes);
    data = (data + bytes + 3) & ~size_t(3);
  }
  return true;
}

std::vector<uint8_t> CacheDksh::Serialize() const {
  size_t total = kHeader + entries_.size() * kEntry;
  for (const auto& [key, dksh] : entries_) {
    total = (total + dksh.size() + 3) & ~size_t(3);
  }
  std::vector<uint8_t> d(total, 0);
  const uint32_t header[2] = {kMagic, kVersion};
  Set(d, 0, header, 8);
  const uint64_t id = HashId();
  Set(d, 8, &id, 8);
  const uint32_t n = uint32_t(entries_.size());
  Set(d, 16, &n, 4);
  size_t e = kHeader;
  size_t data = kHeader + entries_.size() * kEntry;
  for (const auto& [key, dksh] : entries_) {
    const uint32_t bytes = uint32_t(dksh.size());
    Set(d, e, &key.hash, 8);
    Set(d, e + 8, &key.specialization, 4);
    Set(d, e + 12, &key.variant, 4);
    Set(d, e + 16, &bytes, 4);
    Set(d, e + 20, &key.remaps, 4);  // was padding (0) before the remap key: older files still load
    e += kEntry;
    if (bytes) {
      Set(d, data, dksh.data(), bytes);
    }
    data = (data + bytes + 3) & ~size_t(3);
  }
  const uint64_t integrity = XXH3_64bits(d.data() + kHeader, d.size() - kHeader);
  Set(d, 24, &integrity, 8);
  return d;
}

const std::vector<uint8_t>* CacheDksh::Find(const Key& key) const {
  const auto it = entries_.find(key);
  return it == entries_.end() ? nullptr : &it->second;
}

void CacheDksh::Add(const Key& key, std::vector<uint8_t> dksh) {
  entries_[key] = std::move(dksh);
}

}  // namespace rex::deko3d
