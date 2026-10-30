#pragma once
// Force-included (with DAORecompLib/mmio_hook.h) into the generated guest code when it is
// built with GCC (devkitA64). XenonRecomp emits a few clang-only builtins.
#ifndef __clang__
#include <cstdint>

// __builtin_assume(cond): GCC has no such builtin; tell it the condition holds instead.
#define __builtin_assume(cond) do { if (!(cond)) __builtin_unreachable(); } while (0)

static inline uint32_t dao_rotl32(uint32_t v, uint32_t n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
static inline uint64_t dao_rotl64(uint64_t v, uint64_t n) { n &= 63; return n ? (v << n) | (v >> (64 - n)) : v; }
#define __builtin_rotateleft32(v, n) dao_rotl32((v), (n))
#define __builtin_rotateleft64(v, n) dao_rotl64((v), (n))

#define __builtin_debugtrap() __builtin_trap()
#endif
