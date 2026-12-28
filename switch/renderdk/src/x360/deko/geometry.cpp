// nfsmw - deko3d renderer: vertex and index data kept across frames. See nfsmw_dk_geometria.h.

#include <rex/x360/deko/geometry.h>

// The fingerprints of every vertex range, 64-byte line by line (1.4-1.9 MB a frame in Gears of War 2): XXH3 inlined
// here instead of a call per line (the profile had it at 9 % of the GPU ring thread). Same hash values.
#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

#include <rex/ui/deko3d/core.h>
#include <rex/cvar.h>

REXCVAR_DEFINE_INT32(nfsmw_dk_geometry_confidence, 1, "NFSMW",
                     "deko3d: a vertex range that came out equal in 16 consecutive checks is only checked again 1 "
                     "of every N frames (otherwise the kept block is used). 1 = always check (default: Dead Space 3 "
                     "animates on the CPU and an old pose would show). Gears of War 2: the hash was 9 % of the ring thread")
    .range(1, 8);

namespace rex::deko3d {

namespace {

// Blocks in 64-byte steps: fewer, larger free pieces, and every block aligned for vertex and index fetches.
constexpr uint32_t kStep = 64;

constexpr uint32_t Round(uint32_t v) { return (v + kStep - 1) & ~(kStep - 1); }

// splitmix64 of the identity: the keys are aligned host pointers, which a plain xor would cluster.
uint64_t Key(uint64_t data, uint32_t bytes, uint64_t mode) {
  uint64_t x = data ^ (uint64_t(bytes) * 0x9E3779B97F4A7C15ull) ^ (mode * 0xD1B54A32D192ED03ull);
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

// The content hashes of a range, in 64-byte lines: the whole range (every line, in order) and each phase p (the lines
// i with i % kPhases == p, then the first and the last). A line is hashed with XXH3 and folded in with a multiply-xor
// step; the phase hashes and the whole one come from the same line hashes, so one pass gives all of them.
constexpr uint32_t kLine = 64;

uint64_t Fold(uint64_t h, uint64_t v) {
  h ^= v;
  h *= 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 29);
}

uint64_t HashLine(const uint8_t* data, uint32_t bytes, uint32_t i) {
  const uint32_t start = i * kLine;
  const uint32_t len = std::min(kLine, bytes - start);
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
  // Two independent hardware CRC32C chains on A57 (8 bytes/step) for 64-byte geometry lines.
  const uint8_t* p = data + start;
  uint32_t h0 = len ^ 0x9E3779B9u;
  uint32_t h1 = len ^ 0x85EBCA6Bu;
  uint32_t off = 0;
  for (; off + 16 <= len; off += 16) {
    uint64_t w0, w1;
    std::memcpy(&w0, p + off, 8);
    std::memcpy(&w1, p + off + 8, 8);
    h0 = __crc32cd(h0, w0);
    h1 = __crc32cd(h1, w1);
  }
  for (; off + 8 <= len; off += 8) {
    uint64_t w;
    std::memcpy(&w, p + off, 8);
    h0 = __crc32cd(h0, w);
  }
  for (; off < len; ++off) {
    h1 = __crc32cb(h1, p[off]);
  }
  return (uint64_t(h0) << 32) | uint64_t(h1);
#else
  return XXH3_64bits(data + start, len);
#endif
}

}  // namespace

uint64_t GeometryStore::Hashes(const uint8_t* data, uint32_t bytes, uint64_t* phases) {
  const uint32_t lines = (bytes + kLine - 1) / kLine;
  if (lines <= kPhases) {
    return XXH3_64bits(data, bytes);  // too small for a sample to save anything
  }
  uint64_t full = 0x243F6A8885A308D3ull;
  for (uint32_t p = 0; p < kPhases; ++p) {
    phases[p] = 0x13198A2E03707344ull + p;
  }
  uint64_t first = 0, last = 0;
  for (uint32_t i = 0; i < lines; ++i) {
    const uint64_t h = HashLine(data, bytes, i);
    full = Fold(full, h);
    phases[i % kPhases] = Fold(phases[i % kPhases], h);
    if (i == 0) {
      first = h;
    }
    last = h;
  }
  for (uint32_t p = 0; p < kPhases; ++p) {
    phases[p] = Fold(Fold(phases[p], first), last);
  }
  return full;
}

uint64_t GeometryStore::HashPhase(const uint8_t* data, uint32_t bytes, uint32_t phase, uint64_t& read) {
  const uint32_t lines = (bytes + kLine - 1) / kLine;
  uint64_t h = 0x13198A2E03707344ull + phase;
  for (uint32_t i = phase; i < lines; i += kPhases) {
    h = Fold(h, HashLine(data, bytes, i));
    read += kLine;
  }
  read += 2 * kLine;
  return Fold(Fold(h, HashLine(data, bytes, 0)), HashLine(data, bytes, lines - 1));
}

void GeometryStore::Create(Core& core, uint32_t mb, bool sampling) {
  core_ = &core;
  sampling_ = sampling;
  if (!mb) {
    return;
  }
  bytes_total_ = uint64_t(mb) << 20;
  block_ = core.disp().CreateBlock(uint32_t(bytes_total_), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached,
                                      "geometry between frames");
  cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(block_));
  gpu_ = dkMemBlockGetGpuAddr(block_);
  free_.assign(1, {0u, uint32_t(bytes_total_)});
  table_.reserve(1u << 15);
}

void GeometryStore::Destroy() {
  if (block_ && core_) {
    core_->disp().DestroyBlock(block_);
  }
  block_ = nullptr;
  cpu_ = nullptr;
  gpu_ = 0;
  table_.clear();
  fast_.fill({});
  free_.clear();
  pending_.clear();
  bytes_used_ = 0;
}

bool GeometryStore::Finished(uint64_t work) {
  // Never the work being recorded: its slot's fence is still the one of that slot's previous work.
  if (work == 0 || work <= finished_until_) {
    return true;
  }
  if (work >= work_open_) {
    return false;
  }
  // Opening work A waited for the fence of A - slots, the previous work of its slot: everything up to there is
  // done. Each of the slots - 1 works after it is its slot's latest, so its fence is its own. Works finish in
  // order: advance the mark while they are done.
  const uint64_t slots = core_->config().slots;
  if (work_open_ > slots) {
    finished_until_ = std::max(finished_until_, work_open_ - slots);
  }
  while (finished_until_ + 1 < work_open_ && core_->FinishedWork(finished_until_ + 1)) {
    ++finished_until_;
  }
  return work <= finished_until_;
}

void GeometryStore::NewWork(uint64_t work_open) {
  work_open_ = work_open;
  ++epoch_;
  if (!active()) {
    return;
  }
  while (!pending_.empty() && Finished(pending_.front().work)) {
    GiveBack(pending_.front().offset, pending_.front().size);
    pending_.pop_front();
  }
  // The rest may be out of order (stamped with older works): a whole pass, only when something is left.
  for (size_t i = 0; i < pending_.size();) {
    if (Finished(pending_[i].work)) {
      GiveBack(pending_[i].offset, pending_[i].size);
      pending_.erase(pending_.begin() + std::ptrdiff_t(i));
    } else {
      ++i;
    }
  }
}

void GeometryStore::NewFrame(uint64_t frame) {
  frame_ = frame;
  ++epoch_;
  if (active() && frame_ - sweep_ >= 128) {
    sweep_ = frame_;
    Sweep();
  }
}

GeometryStore::Result GeometryStore::Query(const uint8_t* data, uint32_t bytes, uint64_t mode,
                                                        uint32_t bytes_host, uint8_t*& target) {
  target = nullptr;
  if (!active() || !bytes || bytes_host > bytes_total_ / 8) {
    return {};
  }
  ++stats_.queries;
  const uint64_t address = uint64_t(reinterpret_cast<uintptr_t>(data));
  const uint64_t key = Key(address, bytes, mode);
  // A direct-mapped cache in front of the table: the same ranges come back every frame, and one array slot is
  // cheaper than the map's chain of nodes. The map's entries never move (node-based); Sweep, the only erase,
  // empties this cache.
  Fast& fast = fast_[key & (kFast - 1)];
  Entry* found = nullptr;
  bool fresh = false;
  if (fast.entry && fast.key == key) {
    found = fast.entry;
  } else {
    auto [it, inserted] = table_.try_emplace(key);
    found = &it->second;
    fresh = inserted;
    fast = {key, found};
  }
  Entry& e = *found;
  if (!fresh && (e.data != address || e.bytes != bytes || e.mode != mode)) {
    ++stats_.collisions;
    DropBlock(e);
    e = Entry{};
    fresh = true;
  }
  e.frame = frame_;
  if (fresh) {
    e.phase = uint8_t((address >> 6) % kPhases);
    e.data = address;
    e.bytes = bytes;
    e.mode = mode;
  } else if (e.epoch == epoch_) {
    // Already checked in this epoch: its answer holds.
    if (e.size) {
      ++stats_.hits;
      stats_.bytes_hits += bytes;
      return {&e, gpu_ + e.offset, e.vmin, e.vmax};
    }
    return {};
  } else if (e.volatile_until > frame_) {
    ++stats_.volatiles;
    return {};
  }
  e.epoch = epoch_;
  // A range found unchanged 16 times in a row is trusted for confidence - 1 frames out of confidence (a range the game
  // rewrites in place shows its old content for at most that long; ranges that change go to the ring as volatile).
  static const uint32_t confidence = uint32_t(REXCVAR_GET(nfsmw_dk_geometry_confidence));
  if (e.size && confidence > 1 && e.confirmed >= 16 && (frame_ + (e.data >> 6)) % confidence != 0) {
    ++stats_.hits;
    stats_.bytes_hits += bytes;
    return {&e, gpu_ + e.offset, e.vmin, e.vmax};
  }
  // A stored range with its phase hashes: one eighth of its lines (rotating, so every line is read at least once
  // every kPhases frames) plus the first and the last. The guard: the first kSamplesGuard sampled checks also hash
  // everything, and one disagreement switches sampling off.
  if (e.size && e.phases_valid && sampling_) {
    // Per entry, not from the frame: with checks only 1 frame in confidence, a frame-based phase would read only some
    // of the phases.
    const uint32_t phase = e.phase;
    e.phase = uint8_t((e.phase + 1) % kPhases);
    uint64_t read = 0;
    const bool sample_equal = HashPhase(data, bytes, phase, read) == e.phases[phase];
    stats_.bytes_hash += read;
    ++stats_.samplings;
    if (sample_equal && stats_.samplings > kSamplesGuard) {
      e.changes = 0;
      e.confirmed += e.confirmed < 16;
      ++stats_.hits;
      stats_.bytes_hits += bytes;
      return {&e, gpu_ + e.offset, e.vmin, e.vmax};
    }
    if (sample_equal) {
      uint64_t phases[kPhases];
      const uint64_t full = Hashes(data, bytes, phases);
      stats_.bytes_hash += bytes;
      if (full == e.hash) {
        e.changes = 0;
        e.confirmed += e.confirmed < 16;
        ++stats_.hits;
        stats_.bytes_hits += bytes;
        return {&e, gpu_ + e.offset, e.vmin, e.vmax};
      }
      ++stats_.disagreements;
      sampling_ = false;
      Reg("[dk] geometry: the SAMPLE of a range of %u bytes didn't see a change the full hash did: sampling "
               "is turned OFF (after %llu checks per sample)",
               bytes, static_cast<unsigned long long>(stats_.samplings));
    }
    // The sample changed (or disagreed): the whole path below decides.
  }
  uint64_t phases[kPhases];
  const uint64_t hash = Hashes(data, bytes, phases);
  stats_.bytes_hash += bytes;
  const bool with_phases = (bytes + kLine - 1) / kLine > kPhases;
  if (fresh) {
    e.hash = hash;  // first sighting: the ring this time
    e.phases_valid = with_phases;
    std::copy(phases, phases + kPhases, e.phases);
    return {};
  }
  if (hash == e.hash) {
    if (with_phases && !e.phases_valid) {
      e.phases_valid = true;
      std::copy(phases, phases + kPhases, e.phases);
    }
    e.changes = 0;
    e.confirmed += e.confirmed < 16;
    if (e.size) {
      ++stats_.hits;
      stats_.bytes_hits += bytes;
      return {&e, gpu_ + e.offset, e.vmin, e.vmax};
    }
    // The second sighting with the same content: into the store.
    if (!Reserve(bytes_host, e)) {
      return {};
    }
    target = cpu_ + e.offset;
    ++stats_.supported;
    stats_.bytes_supported += bytes_host;
    return {&e, gpu_ + e.offset, 0, 0};
  }
  // Changed: a new block next time it is stable; changing again, to the ring for a while.
  ++stats_.changes;
  e.confirmed = 0;
  e.hash = hash;
  e.phases_valid = with_phases;
  std::copy(phases, phases + kPhases, e.phases);
  DropBlock(e);
  if (++e.changes >= 2) {
    e.volatile_until = frame_ + kFramesVolatile;
  }
  return {};
}

void GeometryStore::Supported(const Result& r) {
  r.entry->vmin = r.vmin;
  r.entry->vmax = r.vmax;
}

void GeometryStore::Use(Entry* e, uint64_t work) {
  if (e) {
    e->work = work;
  }
}

bool GeometryStore::Reserve(uint32_t bytes, Entry& e) {
  const uint32_t size = Round(bytes);
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t k = 0; k < free_.size(); ++k) {
      auto& [start, length] = free_[k];
      if (length < size) {
        continue;
      }
      e.offset = start;
      e.size = size;
      start += size;
      length -= size;
      if (!length) {
        free_.erase(free_.begin() + std::ptrdiff_t(k));
      }
      bytes_used_ += size;
      return true;
    }
    if (pass == 0) {
      Evict(size);
    }
  }
  ++stats_.without_room;
  return false;
}

void GeometryStore::GiveBack(uint32_t offset, uint32_t size) {
  auto it = std::lower_bound(free_.begin(), free_.end(), std::make_pair(offset, 0u));
  it = free_.insert(it, {offset, size});
  if (it + 1 != free_.end() && it->first + it->second == (it + 1)->first) {
    it->second += (it + 1)->second;
    free_.erase(it + 1);
  }
  if (it != free_.begin() && (it - 1)->first + (it - 1)->second == it->first) {
    (it - 1)->second += it->second;
    free_.erase(it);
  }
}

void GeometryStore::DropBlock(Entry& e) {
  if (!e.size) {
    return;
  }
  bytes_used_ -= e.size;
  if (Finished(e.work)) {
    GiveBack(e.offset, e.size);
  } else {
    pending_.push_back({e.offset, e.size, e.work});
  }
  e.size = 0;
  e.offset = 0;
  e.work = 0;
}

void GeometryStore::Evict(uint32_t needed) {
  // The blocks not used in this frame or the last, oldest first, until an eighth of the store (or what is needed)
  // is free again: one sort for many admissions.
  std::vector<std::pair<uint64_t, Entry*>> candidates;
  for (auto& [key, e] : table_) {
    if (e.size && e.frame + 2 <= frame_) {
      candidates.emplace_back(e.frame, &e);
    }
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  const uint64_t target = std::max<uint64_t>(needed, bytes_total_ / 8);
  uint64_t released = 0;
  for (const auto& [frame, e] : candidates) {
    if (released >= target) {
      break;
    }
    released += e->size;
    ++stats_.evictions;
    DropBlock(*e);
    e->epoch = 0;  // the next lookup checks it again (and may admit it again)
  }
  // What was freed earlier and is done by now.
  for (size_t i = 0; i < pending_.size();) {
    if (Finished(pending_[i].work)) {
      GiveBack(pending_[i].offset, pending_[i].size);
      pending_.erase(pending_.begin() + std::ptrdiff_t(i));
    } else {
      ++i;
    }
  }
}

void GeometryStore::Sweep() {
  fast_.fill({});
  // Entries without a block nobody asked for in a while (the first sightings of one-off ranges).
  for (auto it = table_.begin(); it != table_.end();) {
    if (!it->second.size && it->second.frame + 256 < frame_) {
      it = table_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace rex::deko3d
