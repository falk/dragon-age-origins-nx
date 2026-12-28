#pragma once
// DAO: the renderer reads guest memory only through physical addresses (vertices, indices,
// textures, the exposure read-back), so the SDK's Memory with its heaps is replaced by the one
// translation it needs. DAO's guest memory has the 512 MB of physical memory at 0xA0000000
// (DAORecomp/kernel/memory.h); switch/renderdk/dao/ passes that view's host address.
#include <cstdint>

namespace rex::memory {

class Memory {
 public:
  explicit Memory(uint8_t* physical_membase) : physical_membase_(physical_membase) {}

  inline uint8_t* physical_membase() const { return physical_membase_; }

  // Contents are big-endian.
  template <typename T = uint8_t*>
  inline T TranslatePhysical(uint32_t guest_address) const {
    return reinterpret_cast<T>(physical_membase_ + (guest_address & 0x1FFFFFFF));
  }

 private:
  uint8_t* physical_membase_;
};

}  // namespace rex::memory
