// rex::deko3d (from nfsmw-nx): the core. See rex/ui/deko3d/core.h.

#include <rex/ui/deko3d/core.h>

#include <switch.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rex::deko3d {
namespace {

FunctionReg g_write = nullptr;
void (*g_flush)() = nullptr;

constexpr uint32_t Align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// Command memory is given to the command buffer in pieces of this size: the first at the start of each work,
// the next ones as it asks (MoreCommandMemory). The report shows the use per slot in these steps.
constexpr uint32_t kChunkCommands = 64u << 10;
// The last bytes of each piece are not given to deko3d. A command buffer made with dkCmdBufCreate has no reserved
// words, so an entry point that reserves fewer words than it writes (dkCmdBufBindVtxBuffers in 0.5.0) writes past
// the end of the piece; when the next piece starts right there, the next command overwrites those words while the
// GPU still reads them as part of the previous piece. With this gap, such words land in memory nobody reuses.
constexpr uint32_t kSlackCommands = 256;

// deko3d's messages. Only the debug library (libdeko3dd) calls this, for every check it makes: warnings with
// DkResult_Success, and errors, after which it traps. The error is logged readably and ends the process here.
void HandleMessage(void*, const char* context, DkResult result, const char* message) {
  if (result != DkResult_Success) {
    Fatal("[dk] deko3d error in %s: result %d: %s", context ? context : "?", int(result),
          message ? message : "");
  }
  static int messages = 0;
  if (messages < 200) {
    Reg("[dk] deko3d %s: %s", context ? context : "?", message ? message : "");
  } else if (messages == 200) {
    Reg("[dk] deko3d: there are more messages; not logged");
  }
  ++messages;
}

void AddCommandMemory(void* core, DkCmdBuf which, size_t min) {
  static_cast<Core*>(core)->MoreCommandMemory(which, min);
}

}  // namespace

// ---- Log

void SetReg(FunctionReg write, void (*flush)()) {
  g_write = write;
  g_flush = flush;
}

void Reg(const char* format, ...) {
  char line[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (g_write) {
    g_write(line);
  } else {
    std::puts(line);
  }
}

void FlushReg() {
  if (g_flush) {
    g_flush();
  } else {
    std::fflush(stdout);
  }
}

void Fatal(const char* format, ...) {
  char line[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  Reg("%s", line);
  FlushReg();
  std::abort();
}

// ---- Device and queue

Device::~Device() { Destroy(); }

void Device::Create(bool zcull) {
  Reg("[dk] creating the deko3d device (origin top left, depth 0..1)");
  FlushReg();
  DkDeviceMaker dm;
  dkDeviceMakerDefaults(&dm);
  dm.cbDebug = HandleMessage;
  dm.flags = DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_DepthZeroToOne;
  device_ = dkDeviceCreate(&dm);

  DkQueueMaker qm;
  dkQueueMakerDefaults(&qm, device_);
  qm.flags = DkQueueFlags_Graphics | DkQueueFlags_MediumPrio |
             (zcull ? DkQueueFlags_EnableZcull : DkQueueFlags_DisableZcull);
  qm.commandMemorySize = 1u << 20;
  qm.flushThreshold = qm.commandMemorySize / 8;
  Reg("[dk] creating the queue: graphics, ZCULL %s", zcull ? "active" : "off");
  FlushReg();
  queue_ = dkQueueCreate(&qm);
}

void Device::Destroy() {
  if (!device_) {
    return;
  }
  if (queue_) {
    std::lock_guard<std::mutex> latch(lock_);
    if (!dkQueueIsInErrorState(queue_)) {
      dkQueueWaitIdle(queue_);
    }
    dkQueueDestroy(queue_);
    queue_ = nullptr;
  }
  dkDeviceDestroy(device_);
  device_ = nullptr;
}

DkMemBlock Device::CreateBlock(uint32_t bytes, uint32_t flags, const char* name) {
  bytes = Align(bytes, DK_MEMBLOCK_ALIGNMENT);
  std::lock_guard<std::mutex> latch(creations_);
  Reg("[dk] creating a memory block: %s, %u KiB (flags 0x%X)", name, bytes >> 10, flags);
  FlushReg();  // a failed creation ends the process inside deko3d
  DkMemBlockMaker m;
  dkMemBlockMakerDefaults(&m, device_, bytes);
  m.flags = flags;
  return dkMemBlockCreate(&m);
}

void Device::DestroyBlock(DkMemBlock block) {
  if (block) {
    std::lock_guard<std::mutex> latch(creations_);
    dkMemBlockDestroy(block);
  }
}

DkSwapchain Device::CreateChain(NWindow* window, const DkImage* const images[], uint32_t how_many) {
  std::lock_guard<std::mutex> latch(creations_);
  FlushReg();
  DkSwapchainMaker sm;
  dkSwapchainMakerDefaults(&sm, device_, window ? window : nwindowGetDefault(), images, how_many);
  return dkSwapchainCreate(&sm);
}

void Device::DestroyChain(DkSwapchain chain) {
  if (chain) {
    std::lock_guard<std::mutex> latch(creations_);
    dkSwapchainDestroy(chain);
  }
}

void Device::CheckQueue(const char* before) const {
  if (dkQueueIsInErrorState(queue_)) {
    Fatal("[dk] the deko3d queue is in error (a GPU fault) before %s", before);
  }
}

void Device::Send(DkCmdList list, const char* what) {
  std::lock_guard<std::mutex> latch(lock_);
  CheckQueue(what);
  dkQueueSubmitCommands(queue_, list);
  dkQueueFlush(queue_);
}

void Device::Send(DkCmdList first, DkCmdList second, const char* what) {
  std::lock_guard<std::mutex> latch(lock_);
  CheckQueue(what);
  dkQueueSubmitCommands(queue_, first);
  dkQueueSubmitCommands(queue_, second);
  dkQueueFlush(queue_);
}

void Device::WaitInactive() {
  std::lock_guard<std::mutex> latch(lock_);
  CheckQueue("wait for the GPU");
  dkQueueWaitIdle(queue_);
}

int Device::Acquire(DkSwapchain chain) {
  // The acquire may wait for the window to give an image back: without the queue lock, so the ring thread can keep
  // submitting; only the GPU wait for that image goes into the queue.
  int image = 0;
  DkFence fence;
  dkSwapchainAcquireImage(chain, &image, &fence);
  std::lock_guard<std::mutex> latch(lock_);
  CheckQueue("wait for a chain image");
  dkQueueWaitFence(queue_, &fence);
  return image;
}

void Device::Present(DkSwapchain chain, int image) {
  std::lock_guard<std::mutex> latch(lock_);
  CheckQueue("present");
  dkQueuePresentImage(queue_, chain, image);
}

// ---- One recording thread's command buffer and memory

Core::~Core() { Destroy(); }

DkMemBlock Core::CreateBlock(uint32_t bytes, uint32_t flags, const char* name) {
  return disp_->CreateBlock(bytes, flags, name);
}

void Core::Create(Device& disp, const CoreConfig& config) {
  disp_ = &disp;
  config_ = config;
  config_.slots = std::max<uint32_t>(config_.slots, 1);
  config_.kb_commands = std::max<uint32_t>(Align(config_.kb_commands, kChunkCommands >> 10), kChunkCommands >> 10);

  DkCmdBufMaker cm;
  dkCmdBufMakerDefaults(&cm, device());
  cm.userData = this;
  cm.cbAddMem = AddCommandMemory;
  commands_ = dkCmdBufCreate(&cm);
  if (config_.kb_previous) {
    config_.kb_previous = std::max<uint32_t>(Align(config_.kb_previous, kChunkCommands >> 10), kChunkCommands >> 10);
    previous_ = dkCmdBufCreate(&cm);
  }

  constexpr uint32_t kWithoutCacheCpu = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
  const uint32_t n = config_.slots;
  memory_commands_ = CreateBlock(n * (config_.kb_commands << 10), kWithoutCacheCpu, "command memory (per slot)");
  if (previous_) {
    memory_previous_ =
        CreateBlock(n * (config_.kb_previous << 10), kWithoutCacheCpu, "pre-list memory (per slot)");
  }
  upload_ = CreateBlock(n * (config_.mb_upload << 20), kWithoutCacheCpu, "upload ring (per slot)");
  upload_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(upload_));
  upload_gpu_ = dkMemBlockGetGpuAddr(upload_);
  code_ = CreateBlock(config_.mb_code << 20, kWithoutCacheCpu | DkMemBlockFlags_Code, "shader code");
  descriptors_ = CreateBlock((config_.descriptors_image + config_.descriptors_sampler) * 32, kWithoutCacheCpu,
                              "image and sampler descriptors");
  queries_ = CreateBlock(config_.kb_queries << 10, kWithoutCacheCpu, "GPU queries");
  queries_cpu_ = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(queries_));
  queries_gpu_ = dkMemBlockGetGpuAddr(queries_);
  std::memset(queries_cpu_, 0, config_.kb_queries << 10);
  slots_.assign(n, Slot{});
  AddChunk(config_.mb_chunk_images << 20);
  Reg("[dk] core ready: %u slots, %u MiB of upload, %u KiB of commands and %u KiB of pre-list per slot, "
           "%u MiB of code",
           n, config_.mb_upload, config_.kb_commands, previous_ ? config_.kb_previous : 0, config_.mb_code);
}

void Core::Destroy() {
  if (!disp_) {
    return;
  }
  disp_->WaitInactive();
  if (commands_) {
    dkCmdBufDestroy(commands_);
  }
  if (previous_) {
    dkCmdBufDestroy(previous_);
  }
  for (Slot& r : slots_) {
    for (SlotMemory* m : {&r.commands, &r.previous}) {
      for (auto& [block, bytes] : m->overflow) {
        disp_->DestroyBlock(block);
      }
    }
  }
  slots_.clear();
  for (Chunk& t : chunks_) {
    disp_->DestroyBlock(t.block);
  }
  chunks_.clear();
  for (DkMemBlock b : blocks_read_) {
    disp_->DestroyBlock(b);
  }
  blocks_read_.clear();
  for (DkMemBlock b : {memory_commands_, memory_previous_, upload_, code_, descriptors_, queries_}) {
    if (b) {
      disp_->DestroyBlock(b);
    }
  }
  disp_ = nullptr;
  commands_ = previous_ = nullptr;
  memory_commands_ = memory_previous_ = upload_ = code_ = descriptors_ = queries_ = nullptr;
}

// ---- Work slots

void Core::BeginWork(uint64_t work) {
  slot_ = uint32_t(work % config_.slots);
  Slot& r = slots_[slot_];
  if (r.fenced) {
    const uint64_t before = NowNs();
    for (int wait = 1;; ++wait) {
      if (dkFenceWait(&r.fence, 2'000'000'000ll) == DkResult_Success) {
        break;
      }
      disp_->CheckQueue("wait for a slot's fence");
      Reg("[dk] job %llu: the GPU hasn't finished slot %u's after %d s",
               static_cast<unsigned long long>(work), slot_, wait * 2);
      FlushReg();
    }
    ns_waiting_fence_ += NowNs() - before;
  }
  for (const ImageBlock& b : r.per_release) {
    GiveBackOnChunk(chunks_[size_t(b.chunk)], b.offset, b.bytes);
  }
  r.per_release.clear();
  r.upload_used = 0;
  // dkCmdBufClear rewinds to the start of the last piece of memory given (deko3d 0.5.0), which belongs to another
  // slot: the slot's first piece is given again explicitly, as deko_examples' CCmdMemRing does.
  dkCmdBufClear(commands_);
  dkCmdBufAddMemory(commands_, memory_commands_, slot_ * (config_.kb_commands << 10),
                    kChunkCommands - kSlackCommands);
  r.commands.used = kChunkCommands;
  r.commands.overflow_used = 0;
  if (previous_) {
    dkCmdBufClear(previous_);
    dkCmdBufAddMemory(previous_, memory_previous_, slot_ * (config_.kb_previous << 10),
                      kChunkCommands - kSlackCommands);
    r.previous.used = kChunkCommands;
    r.previous.overflow_used = 0;
  }
  previous_used_ = false;
  commands_this_one_work_ = kChunkCommands;
  open_ = true;
}

void Core::MoreCommandMemory(DkCmdBuf which, size_t min) {
  Slot& r = slots_[slot_];
  const bool previous = which == previous_ && previous_;
  SlotMemory& m = previous ? r.previous : r.commands;
  DkMemBlock memory = previous ? memory_previous_ : memory_commands_;
  // Every piece keeps kSlackCommands at its end that deko3d is not told about.
  const uint32_t want =
      Align(uint32_t(std::max<size_t>(min + kSlackCommands, kChunkCommands)), DK_MEMBLOCK_ALIGNMENT);
  const uint32_t slice = (previous ? config_.kb_previous : config_.kb_commands) << 10;
  if (m.used + want <= slice) {
    dkCmdBufAddMemory(which, memory, slot_ * slice + m.used, want - kSlackCommands);
    m.used += want;
    commands_this_one_work_ += want;
    return;
  }
  if (m.overflow_used == 0) {
    ++stats_.overflows_commands;
  }
  while (m.overflow_used < m.overflow.size()) {
    const auto [block, bytes] = m.overflow[m.overflow_used++];
    if (bytes >= want) {
      dkCmdBufAddMemory(which, block, 0, bytes - kSlackCommands);
      commands_this_one_work_ += bytes;
      return;
    }
  }
  const uint32_t bytes = std::max<uint32_t>(want, 1u << 20);
  DkMemBlock block = CreateBlock(bytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached,
                                  previous ? "overflow pre-list" : "overflow command memory");
  m.overflow.push_back({block, bytes});
  m.overflow_used = m.overflow.size();
  dkCmdBufAddMemory(which, block, 0, bytes - kSlackCommands);
  commands_this_one_work_ += bytes;
}

DkCmdList Core::ClosePrevious() {
  if (!previous_ || !previous_used_) {
    return 0;
  }
  // Uploads (copy engine), descriptor writes and code are done and visible before commands() runs
  dkCmdBufBarrier(previous_, previous_with_copy_ ? DkBarrier_Full : DkBarrier_None,
                  DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_Shader);
  previous_used_ = false;
  previous_with_copy_ = false;
  return dkCmdBufFinishList(previous_);
}

void Core::FinishWork() {
  Slot& r = slots_[slot_];
  const DkCmdList previous = ClosePrevious();
  dkCmdBufSignalFence(commands_, &r.fence, true);
  r.fenced = true;
  if (previous) {
    disp_->Send(previous, dkCmdBufFinishList(commands_), "submit a job");
  } else {
    disp_->Send(dkCmdBufFinishList(commands_), "submit a job");
  }
  open_ = false;
  ++stats_.jobs;
  stats_.bytes_upload += r.upload_used;
  stats_.bytes_commands_max = std::max(stats_.bytes_commands_max, commands_this_one_work_);
}

void Core::SendPartial() {
  const DkCmdList previous = ClosePrevious();
  if (previous) {
    disp_->Send(previous, dkCmdBufFinishList(commands_), "a partial submit");
  } else {
    disp_->Send(dkCmdBufFinishList(commands_), "a partial submit");
  }
}

bool Core::FinishedWork(uint64_t work) {
  Slot& r = slots_[work % config_.slots];
  return !r.fenced || dkFenceWait(&r.fence, 0) == DkResult_Success;
}

void Core::WaitWork(uint64_t work, uint64_t last) {
  if (last >= work + config_.slots) {
    return;
  }
  Slot& r = slots_[work % config_.slots];
  if (!r.fenced) {
    return;
  }
  const uint64_t before = NowNs();
  while (dkFenceWait(&r.fence, 2'000'000'000ll) != DkResult_Success) {
    disp_->CheckQueue("wait for a frame's work");
  }
  ns_waiting_fence_ += NowNs() - before;
}

Upload Core::Reserve(uint32_t bytes, uint32_t alignment) {
  Slot& r = slots_[slot_];
  const uint32_t slice = config_.mb_upload << 20;
  const uint32_t offset = Align(r.upload_used, std::max<uint32_t>(alignment, 4));
  if (!open_ || uint64_t(offset) + bytes > slice) {
    if (stats_.upload_full++ < 20) {
      Reg("[dk] upload: %u bytes don't fit in slot %u (%u of %u MiB used)%s", bytes, slot_,
               r.upload_used >> 20, config_.mb_upload, open_ ? "" : " (outside a job)");
    }
    return {};
  }
  r.upload_used = offset + bytes;
  const uint32_t at = slot_ * slice + offset;
  return {upload_cpu_ + at, upload_gpu_ + at};
}

uint32_t Core::FreeUpload() const {
  if (!open_) {
    return 0;
  }
  const uint32_t slice = config_.mb_upload << 20;
  const uint32_t used = slots_[slot_].upload_used;
  return used < slice ? slice - used : 0;
}

DkMemBlock Core::CreateReadBlock(uint32_t bytes, const char* name) {
  DkMemBlock b = CreateBlock(bytes, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuUncached, name);
  blocks_read_.push_back(b);
  return b;
}

// ---- Image heap: first fit in chunks, frees delayed until the slot's fence

void Core::AddChunk(uint32_t bytes) {
  char name[48];
  std::snprintf(name, sizeof(name), "image chunk %zu", chunks_.size());
  bytes = Align(bytes, DK_MEMBLOCK_ALIGNMENT);
  Chunk t;
  t.block = CreateBlock(bytes, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, name);
  t.bytes = bytes;
  t.free.push_back({0, bytes});
  chunks_.push_back(std::move(t));
  stats_.chunks_images = chunks_.size();
}

void Core::GiveBackOnChunk(Chunk& t, uint32_t offset, uint32_t bytes) {
  auto it = std::lower_bound(t.free.begin(), t.free.end(), std::make_pair(offset, 0u));
  it = t.free.insert(it, {offset, bytes});
  if (it + 1 != t.free.end() && it->first + it->second == (it + 1)->first) {
    it->second += (it + 1)->second;
    t.free.erase(it + 1);
  }
  if (it != t.free.begin() && (it - 1)->first + (it - 1)->second == it->first) {
    (it - 1)->second += it->second;
    t.free.erase(it);
  }
}

ImageBlock Core::ReserveImage(uint32_t bytes, uint32_t alignment) {
  alignment = std::max<uint32_t>(alignment, 256);
  bytes = Align(bytes, 256);
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < chunks_.size(); ++i) {
      Chunk& t = chunks_[i];
      for (size_t k = 0; k < t.free.size(); ++k) {
        const auto [start, length] = t.free[k];
        const uint32_t at = Align(start, alignment);
        if (uint64_t(at - start) + bytes > length) {
          continue;
        }
        t.free.erase(t.free.begin() + std::ptrdiff_t(k));
        if (at > start) {
          GiveBackOnChunk(t, start, at - start);
        }
        if (at + bytes < start + length) {
          GiveBackOnChunk(t, at + bytes, start + length - at - bytes);
        }
        stats_.bytes_images += bytes;
        return {t.block, at, bytes, int32_t(i)};
      }
    }
    AddChunk(std::max(config_.mb_chunk_images << 20, Align(bytes + alignment, DK_MEMBLOCK_ALIGNMENT)));
  }
  Fatal("[dk] the image heap can't place %u bytes", bytes);
}

void Core::ReleaseImageLater(const ImageBlock& block) {
  if (block.chunk < 0) {
    return;
  }
  stats_.bytes_images -= block.bytes;
  slots_[slot_].per_release.push_back(block);
}

// ---- Shader code

bool Core::LoadShader(DkShader& shader, std::span<const uint8_t> dksh, const char* name) {
  // The DKSH header (uam's dksh.h): the control section, which starts with this header and stays in CPU memory,
  // is followed by the code, which goes to code memory.
  struct Header {
    uint32_t magic, bytes_header, bytes_control, bytes_code, programs_offset, programs;
  } c;
  if (dksh.size() < sizeof(c)) {
    Reg("[dk] shader %s: %zu bytes, not a DKSH", name, dksh.size());
    return false;
  }
  std::memcpy(&c, dksh.data(), sizeof(c));
  if (c.magic != 0x48534B44u || c.programs != 1 || uint64_t(c.bytes_control) + c.bytes_code > dksh.size()) {
    Reg("[dk] shader %s: not a single-program DKSH (magic 0x%08X, %u programs)", name, c.magic,
             c.programs);
    return false;
  }
  const uint32_t at = Align(code_used_, DK_SHADER_CODE_ALIGNMENT);
  if (uint64_t(at) + c.bytes_code > (config_.mb_code << 20) - DK_SHADER_CODE_UNUSABLE_SIZE) {
    Reg("[dk] code memory full: %s (%u bytes) not loaded", name, c.bytes_code);
    return false;
  }
  std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(code_)) + at, dksh.data() + c.bytes_control,
              c.bytes_code);
  DkShaderMaker m;
  dkShaderMakerDefaults(&m, code_, at);
  m.control = dksh.data();
  m.programId = 0;
  dkShaderInitialize(&shader, &m);
  if (!dkShaderIsValid(&shader)) {
    Reg("[dk] shader %s: deko3d doesn't accept it", name);
    return false;
  }
  code_used_ = at + c.bytes_code;
  stats_.bytes_code = code_used_;
  code_new_ = true;
  return true;
}

void Core::InvalidateCodeIfNeeded() {
  if (code_new_) {
    dkCmdBufBarrier(commands_, DkBarrier_None, DkInvalidateFlags_Shader);
    code_new_ = false;
  }
}

DkGpuAddr Core::ImageDescriptors() const { return dkMemBlockGetGpuAddr(descriptors_); }
DkGpuAddr Core::SamplerDescriptors() const {
  return dkMemBlockGetGpuAddr(descriptors_) + DkGpuAddr(config_.descriptors_image) * 32;
}
void Core::BindDescriptors() {
  dkCmdBufBindImageDescriptorSet(commands_, ImageDescriptors(), config_.descriptors_image);
  dkCmdBufBindSamplerDescriptorSet(commands_, SamplerDescriptors(), config_.descriptors_sampler);
}

CoreStats Core::TakeStats() {
  const CoreStats e = stats_;
  stats_.jobs = stats_.bytes_upload = stats_.upload_full = 0;
  stats_.bytes_commands_max = stats_.overflows_commands = 0;
  return e;
}

// ---- Images

void FixTileSize(DkImageLayoutMaker& m, uint32_t rows) {
  if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo)) {
    return;
  }
  if (m.type == DkImageType_1D || m.type == DkImageType_1DArray || m.type == DkImageType_3D ||
      m.type == DkImageType_Buffer) {
    return;  // 3D: deko3d never shrinks the depth tile at level 0
  }
  if ((m.type == DkImageType_2DMS || m.type == DkImageType_2DMSArray) &&
      (m.msMode == DkMsMode_4x || m.msMode == DkMsMode_8x)) {
    rows *= 2;  // the multisampled height
  }
  // deko3d's choice (pickTileSize of 1.5 times the height in 8-row GOBs) ...
  const uint32_t gobs = (rows + rows / 2 + 7) / 8;
  const uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
  // ... and the shrink its layout applies to level 0 (calcLevelOffset), which the descriptor and the engines do not
  uint32_t reduced = tile;
  while (reduced && (8u << (reduced - 1)) >= rows) {
    --reduced;
  }
  if (reduced == tile) {
    return;
  }
  m.flags |= DkImageFlags_CustomTileSize;
  m.tileSize = DkTileSize(reduced);
}

// ---- Presentation

Presentation::~Presentation() { Destroy(); }

void Presentation::Create(Device& disp, uint32_t width, uint32_t height, uint32_t interval, NWindow* window) {
  Destroy();
  disp_ = &disp;
  width_ = width;
  height_ = height;
  DkImageLayoutMaker lm;
  dkImageLayoutMakerDefaults(&lm, disp.device());
  lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
  lm.format = DkImageFormat_RGBA8_Unorm;
  lm.dimensions[0] = width;
  lm.dimensions[1] = height;
  DkImageLayout arrangement;
  dkImageLayoutInitialize(&arrangement, &lm);
  const uint32_t alignment = dkImageLayoutGetAlignment(&arrangement);
  const uint32_t bytes = Align(uint32_t(dkImageLayoutGetSize(&arrangement)), alignment);
  Reg("[dk] creating the presentation chain: %u RGBA8 images of %ux%u", kImages, width, height);
  memory_ = disp.CreateBlock(kImages * bytes, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image,
                              "presentation chain images");
  const DkImage* images[kImages];
  for (uint32_t i = 0; i < kImages; ++i) {
    dkImageInitialize(&images_[i], &arrangement, memory_, i * bytes);
    images[i] = &images_[i];
  }
  chain_ = disp.CreateChain(window, images, kImages);
  dkSwapchainSetSwapInterval(chain_, interval);
}

void Presentation::Destroy() {
  if (!chain_) {
    return;
  }
  disp_->WaitInactive();
  disp_->DestroyChain(chain_);
  disp_->DestroyBlock(memory_);
  chain_ = nullptr;
  memory_ = nullptr;
}

int Presentation::Acquire() { return disp_->Acquire(chain_); }

void Presentation::Present(int image) { disp_->Present(chain_, image); }

void ScreenSize(uint32_t& width, uint32_t& height) {
  const bool desktop = appletGetOperationMode() == AppletOperationMode_Console;
  width = desktop ? 1920 : 1280;
  height = desktop ? 1080 : 720;
}

}  // namespace rex::deko3d
