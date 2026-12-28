// nfsmw - deko3d renderer: vertex and index data kept across frames (the geometry store).
//
// What it fixes
//   Every draw copied the [vmin..vmax] range of each vertex binding, byte-swapped, into the upload ring, and
//   converted its indices into it too: about 10 MB per frame in run 5 (1,550 draws per frame), most of the
//   5.7-6.1 us per draw of "uploads and draw" (docs/deko3d-devlog.md). The Vulkan path measured that 99 % of those
//   bytes repeat: 41-49 % within the frame, which DedupeVertices already reuses, and 51-59 % equal to what an
//   earlier frame copied (nfsmw_native_vertices_dedupe.h). This is the second half.
//
// What it does
//   A persistent block (nfsmw_dk_geometry_mb, CPU-uncached as the ring) holds the host form of guest ranges seen
//   in earlier frames. A range is identified by its host pointer, its guest bytes and its mode (the byte order for
//   vertices; the index format, byte order, restart and offset for indices), and its content by the XXH3 of its
//   guest bytes. A range found with the same hash is bound from the store: no copy, no byte swap, no index
//   conversion, no ring space; for indices the stored vmin/vmax also skip the scan.
//
// Why it is exact
//   - The hash is of the guest bytes at the moment the draw is recorded, which is what the ring copy reads too.
//   - Within one epoch (one work slot, one frame, no guest wait for the GPU in between) a range is hashed once and
//     trusted after that: the same argument as DedupeVertices (a title cannot rewrite a range it already referenced
//     in a frame without synchronizing). A new work, a new frame or a guest wait starts a new epoch.
//   - A stored block is never written again while the GPU may read it. A range whose content changed gets a new
//     block; the old one goes back to the free list only once the last work that bound it is done
//     (Core::FinishedWork, and never the work still being recorded, whose slot fence is the previous one's).
//     The block is stamped when the draw binds it (Use), after any change of work slot the draw may cause.
//
// What it does not keep
//   - Ranges seen once: a range enters the store the second time it is seen with the same hash, so one-off data
//     (a range at a new address every frame) never fills it.
//   - Changing data: a range that changed twice in a row goes to the ring unhashed for kFramesVolatile frames
//     (particles, the HUD); then it is hashed again.
//   When the store is full, the ranges not used for longest go first, never one used in this frame or the last.
//
// Single thread: the ring thread.

#pragma once

#include <deko3d.h>

#include <array>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

// Core lives in the universal SDK (rex::deko3d). Forward-declare it there and import the SDK's deko types into
// NFS's deko namespace, so this header's unqualified Core is the SDK's, not a phantom local one.
namespace rex::deko3d { class Core; }

namespace rex::deko3d {

using namespace ::rex::deko3d;

class GeometryStore {
 public:
  struct Entry;

  struct Result {
    Entry* entry = nullptr;
    DkGpuAddr gpu = 0;  // 0: not in the store, the caller uses the ring as before
    uint32_t vmin = 0, vmax = 0;  // indices: what the conversion found when it was stored
  };

  struct Stats {
    uint64_t queries = 0;
    uint64_t hits = 0;          // bound from the store
    uint64_t bytes_hits = 0;    // guest bytes not copied thanks to it
    uint64_t bytes_hash = 0;      // guest bytes hashed
    uint64_t supported = 0;         // ranges written into the store
    uint64_t bytes_supported = 0;
    uint64_t changes = 0;           // ranges whose content changed
    uint64_t volatiles = 0;         // lookups sent to the ring unhashed (changing data)
    uint64_t without_room = 0;         // admissions that did not fit even after evicting
    uint64_t evictions = 0;         // blocks evicted to make room
    uint64_t collisions = 0;        // two ranges on one key (the old one is dropped)
    uint64_t samplings = 0;         // checks by sample (one phase of the lines)
    uint64_t disagreements = 0;       // a sample that missed a change the whole hash saw (switches sampling off)
  };

  GeometryStore() = default;
  GeometryStore(const GeometryStore&) = delete;
  GeometryStore& operator=(const GeometryStore&) = delete;

  // The block, `mb` MiB in the core's device. 0 = off (Find always answers "not in the store"). `sampling`:
  // stored ranges are rechecked by a rotating sample of their lines (see Query).
  void Create(Core& core, uint32_t mb, bool sampling);
  bool sampling() const { return sampling_; }
  // After the GPU is idle.
  void Destroy();
  bool active() const { return cpu_ != nullptr; }

  // A work was opened (its number, the Core's BeginWork argument): the blocks freed earlier go back once
  // their works are done, and what was checked must be checked again.
  void NewWork(uint64_t work_open);
  // A new frame (the LRU clock), also a new epoch.
  void NewFrame(uint64_t frame);
  // A guest wait for the GPU: what was checked must be checked again.
  void Forget() { ++epoch_; }

  // Looks the range up (`bytes` guest bytes at `data`, its host form is `bytes_host` bytes). When it is admitted
  // now, write(uint8_t* target, uint32_t& vmin, uint32_t& vmax) writes its host form into the store (in order,
  // once: the memory is CPU-uncached) and gives vmin/vmax for indices.
  template <class Write>
  Result Find(const uint8_t* data, uint32_t bytes, uint64_t mode, uint32_t bytes_host, Write&& write) {
    uint8_t* target = nullptr;
    Result r = Query(data, bytes, mode, bytes_host, target);
    if (target) {
      write(target, r.vmin, r.vmax);
      Supported(r);
    }
    return r;
  }
  // The draw binds it in work `work` (the one being recorded).
  void Use(Entry* e, uint64_t work);

  const Stats& stats() const { return stats_; }
  uint64_t bytes_used() const { return bytes_used_; }
  uint64_t bytes_total() const { return bytes_total_; }
  size_t entries() const { return table_.size(); }

  struct Entry {
    uint64_t data = 0;
    uint64_t mode = 0;
    uint64_t hash = 0;
    uint64_t epoch = 0;           // the last epoch it was checked in
    uint64_t frame = 0;       // the last frame it was looked up in
    uint64_t work = 0;         // the last work that bound its block (0: never bound)
    uint64_t volatile_until = 0;   // up to this frame it goes to the ring unhashed
    uint32_t bytes = 0;
    uint32_t offset = 0, size = 0;  // its block (size 0: none)
    uint32_t vmin = 0, vmax = 0;
    uint32_t changes = 0;          // content changes in a row
    uint32_t confirmed = 0;      // checks in a row that found it unchanged (nfsmw_dk_geometry_confidence)
    uint8_t phase = 0;              // the next phase its sampled check reads (rotates per entry)
    bool phases_valid = false;    // phases[] describe the stored content (ranges of more than kPhases lines)
    uint64_t phases[8] = {};        // the hash of each phase of its 64-byte lines (Hashes)
  };

 private:
  static constexpr uint64_t kFramesVolatile = 64;
  static constexpr uint32_t kPhases = 8;
  static constexpr uint64_t kSamplesGuard = 20000;

  // The whole hash of a range and, when it has more than kPhases lines, the hash of each phase into phases[].
  static uint64_t Hashes(const uint8_t* data, uint32_t bytes, uint64_t* phases);
  // The hash of one phase; adds the bytes it read to `read`.
  static uint64_t HashPhase(const uint8_t* data, uint32_t bytes, uint32_t phase, uint64_t& read);

  Result Query(const uint8_t* data, uint32_t bytes, uint64_t mode, uint32_t bytes_host, uint8_t*& target);
  void Supported(const Result& r);
  bool Reserve(uint32_t bytes, Entry& e);
  // Gives its block back: at once if no work that bound it can be running, later otherwise.
  void DropBlock(Entry& e);
  void GiveBack(uint32_t offset, uint32_t size);
  bool Finished(uint64_t work);
  void Evict(uint32_t needed);
  void Sweep();

  Core* core_ = nullptr;
  DkMemBlock block_ = nullptr;
  uint8_t* cpu_ = nullptr;
  DkGpuAddr gpu_ = 0;
  uint64_t bytes_total_ = 0, bytes_used_ = 0;
  std::vector<std::pair<uint32_t, uint32_t>> free_;  // offset, bytes; sorted by offset
  struct Pending {
    uint32_t offset, size;
    uint64_t work;
  };
  std::deque<Pending> pending_;
  std::unordered_map<uint64_t, Entry> table_;
  struct Fast {
    uint64_t key = 0;
    Entry* entry = nullptr;
  };
  static constexpr size_t kFast = 8192;
  std::array<Fast, kFast> fast_{};
  uint64_t epoch_ = 1;
  uint64_t frame_ = 1;
  uint64_t work_open_ = 0;
  uint64_t finished_until_ = 0;  // every work up to this one is done
  uint64_t sweep_ = 0;          // frame of the last sweep
  bool sampling_ = false;
  Stats stats_;
};

}  // namespace rex::deko3d
