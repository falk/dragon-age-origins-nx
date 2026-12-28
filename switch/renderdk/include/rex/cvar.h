#pragma once
// DAO: the SDK's cvar registry (command line, config file, debug menu) replaced by plain
// settings with their defaults. REXCVAR_DEFINE_* keeps the storage function the renderer reads
// through REXCVAR_GET; the category and description stay in the source as documentation.
// An environment variable with the cvar's name (env.txt on the SD, or nxlink arguments) overrides
// the default when the cvar is first read, e.g. nfsmw_dk_compression_depth=0.
#include <cstdint>
#include <cstdlib>
#include <string>
#include <type_traits>

#define REXCVAR_DECLARE(type, name) type& FLAGS_##name##_storage_()
#define REXCVAR_GET(name) (FLAGS_##name##_storage_())
#define REXCVAR_SET(name, value) (FLAGS_##name##_storage_() = (value))

namespace rex::cvar {
enum class Lifecycle { kInitOnly, kRuntime };
// What a definition's .lifecycle(...) and .range(...) are called on: nothing to record here.
struct Options {
  template <typename... T>
  Options lifecycle(T&&...) const { return *this; }
  template <typename... T>
  Options range(T&&...) const { return *this; }
};

template <typename T>
T FromEnv(const char* name, T fallback) {
  const char* text = std::getenv(name);
  if (!text || !*text) {
    return fallback;
  }
  if constexpr (std::is_same_v<T, std::string>) {
    return std::string(text);
  } else if constexpr (std::is_same_v<T, bool>) {
    return !(text[0] == '0' || text[0] == 'f' || text[0] == 'F' || text[0] == 'n' || text[0] == 'N');
  } else if constexpr (std::is_floating_point_v<T>) {
    return T(std::strtod(text, nullptr));
  } else {
    return T(std::strtoll(text, nullptr, 0));
  }
}
}  // namespace rex::cvar

#define DAO_REXCVAR_DEFINE(type, name, default_val) \
  type& FLAGS_##name##_storage_() {                 \
    static type storage = ::rex::cvar::FromEnv<type>(#name, (default_val)); \
    return storage;                                 \
  }                                                 \
  [[maybe_unused]] static const ::rex::cvar::Options _cvar_options_##name = ::rex::cvar::Options{}

#define REXCVAR_DEFINE_BOOL(name, default_val, category, desc) DAO_REXCVAR_DEFINE(bool, name, default_val)
#define REXCVAR_DEFINE_INT32(name, default_val, category, desc) DAO_REXCVAR_DEFINE(int32_t, name, default_val)
#define REXCVAR_DEFINE_UINT32(name, default_val, category, desc) DAO_REXCVAR_DEFINE(uint32_t, name, default_val)
#define REXCVAR_DEFINE_DOUBLE(name, default_val, category, desc) DAO_REXCVAR_DEFINE(double, name, default_val)
#define REXCVAR_DEFINE_STRING(name, default_val, category, desc) DAO_REXCVAR_DEFINE(std::string, name, default_val)
