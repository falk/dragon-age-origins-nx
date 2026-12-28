// rex::deko3d (from nfsmw-nx): the core: device, queue, memory, work slots, shader code and swapchain
// (docs/HowToDeko3d.md, sections 2, 5.8-5.10 and 6). Switch only.
//
// What the rest of the renderer records its GPU work with. It knows nothing about the game: the test NRO
// (tools/switch/dk_test) uses it as it is, so each part is checked on the console before the game uses it.
//
// Device conventions: DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_DepthZeroToOne. Row 0 of an image and of the
// window is the top and clip-space z goes from 0 to 1, as in Direct3D. Clip-space y points UP in deko3d 0.5.0
// whatever the origin flag (HowToDeko3d.md, section 6, item 2), as in Direct3D too: the deko3d shader library is
// compiled without -fvk-invert-y, and no viewport is ever given a negative height (deko3d computes it unsigned).
//
// Errors: deko3d's release library ends the process on any failed creation (result 2359-xxxx) without calling
// anything, so the log is flushed before each creation; the debug library (libdeko3dd, NFSMW_DEKO3D_DEBUG)
// calls HandleMessage first. A queue in an error state (a GPU fault) aborts every later submit, flush, acquire
// and present, so those check it first and stop with the reason in the log.
//
// Threads: one Device (device and queue) is shared by everything that submits, through its methods, which
// take the queue lock (the game's ring thread records the frames, the presenter paints from the UI thread). Each
// of those threads records with its own Core: command buffer, work slots, upload ring, image heap, code memory
// and descriptors, used by that thread only. One queue keeps the GPU work in submission order, as the Vulkan
// path's single queue does: what the ring thread submitted before a refresh of the guest output is done before
// the presenter's paint that samples it.

#pragma once

#include <deko3d.h>

#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

struct NWindow;

namespace rex::deko3d {

// ---- Log
// The app sends the lines to its log (REXLOG); the test NRO to a file on the SD card. Without a function they go
// to stdout.
using FunctionReg = void (*)(const char* line);
void SetReg(FunctionReg write, void (*flush)());
void Reg(const char* format, ...) __attribute__((format(printf, 1, 2)));
// Before anything that may end the process (a creation, a submit): the lines already written must reach the SD.
void FlushReg();
// Logs, flushes and ends the process.
[[noreturn]] void Fatal(const char* format, ...) __attribute__((format(printf, 1, 2)));

// ---- Time
// The CPU counter (19.2 MHz) in nanoseconds: cheap enough for per-draw timers.
inline uint64_t NowNs() {
  uint64_t tics;
  asm volatile("mrs %0, cntpct_el0" : "=r"(tics));
  return tics * 625 / 12;
}
// GPU timestamps (dkCmdBufReportCounter, DkCounter_Timestamp: the second word of the 16-byte report) count
// 1.627 ns per unit on the Switch, as NVK's (docs/measuring.md). Raw differences times this are nanoseconds; check
// them against the wall clock anyway.
inline constexpr double kNsPerUnitGpu = 1.627;

// The device and its one queue (HowToDeko3d.md, section 2). Every queue operation takes the lock.
class Device {
 public:
  Device() = default;
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;
  ~Device();

  // `zcull`: DkQueueFlags_EnableZcull (HowToDeko3d.md, section 6, item 6). A failure ends the process (above).
  void Create(bool zcull);
  // Waits for the GPU and destroys the queue and the device. Safe to call twice.
  void Destroy();

  DkDevice device() const { return device_; }

  // Memory blocks and swapchains of every thread are created and destroyed here, under their own lock (deko3d
  // does not say its device is safe to share for that). The log is flushed first: a failure ends the process.
  DkMemBlock CreateBlock(uint32_t bytes, uint32_t flags, const char* name);
  void DestroyBlock(DkMemBlock block);
  DkSwapchain CreateChain(NWindow* window, const DkImage* const images[], uint32_t how_many);
  void DestroyChain(DkSwapchain chain);

  // Submits a command list and flushes the queue. `what` names it for the error message.
  void Send(DkCmdList list, const char* what);
  // The same with two lists, in this order, and one flush.
  void Send(DkCmdList first, DkCmdList second, const char* what);
  // Waits until the GPU has finished everything submitted.
  void WaitInactive();
  int Acquire(DkSwapchain chain);
  void Present(DkSwapchain chain, int image);
  // Stops the process if a GPU fault left the queue in an error state; `before` names the call that was next.
  // The caller holds the lock (the methods above check it themselves).
  void CheckQueue(const char* before) const;

 private:
  DkDevice device_ = nullptr;
  DkQueue queue_ = nullptr;
  std::mutex lock_;
  std::mutex creations_;
};

struct CoreConfig {
  uint32_t slots = 3;              // work slots: the CPU records one while the GPU runs the others
  uint32_t mb_upload = 64;           // per slot: vertices, indices, constants, texture uploads
  uint32_t kb_commands = 4096;       // per slot: command memory (it grows past this with extra blocks)
  // per slot: command memory of the pre-list (PreviousCommands); 0 = no pre-list
  uint32_t kb_previous = 0;
  uint32_t mb_code = 32;           // shader code (DKSH), bump allocated
  uint32_t mb_chunk_images = 16;   // image heap chunks (as the Vulkan texture pool's slabs)
  uint32_t descriptors_image = 8192;
  uint32_t descriptors_sampler = 1024;
  uint32_t kb_queries = 64;        // GPU reports: timestamps, occlusion, statistics
};

// A suballocation of the upload ring of the current slot.
struct Upload {
  uint8_t* cpu = nullptr;
  DkGpuAddr gpu = DK_GPU_ADDR_INVALID;
  explicit operator bool() const { return cpu != nullptr; }
};

// A suballocation of the image heap.
struct ImageBlock {
  DkMemBlock block = nullptr;
  uint32_t offset = 0;
  uint32_t bytes = 0;
  int32_t chunk = -1;
  explicit operator bool() const { return block != nullptr; }
};

struct CoreStats {
  uint64_t jobs = 0;             // slots closed since the last call
  uint64_t bytes_upload = 0;         // upload ring bytes used, summed over those slots
  uint64_t upload_full = 0;         // reservations that did not fit
  uint64_t bytes_commands_max = 0;   // the most command memory one slot needed
  uint64_t overflows_commands = 0;   // slots that needed more than kb_commands
  uint64_t bytes_images = 0;       // image heap in use (totals, not reset)
  uint64_t chunks_images = 0;
  uint64_t bytes_code = 0;
};

class Core {
 public:
  Core() = default;
  Core(const Core&) = delete;
  Core& operator=(const Core&) = delete;
  ~Core();

  // Command buffer and memory on that device. Any failure inside deko3d ends the process (see above).
  void Create(Device& device, const CoreConfig& config);
  // Waits for the GPU and frees everything. Safe to call twice.
  void Destroy();

  DkDevice device() const { return disp_ ? disp_->device() : nullptr; }
  Device& disp() const { return *disp_; }
  DkCmdBuf commands() const { return commands_; }
  // The slot's pre-list: what is recorded here runs before everything in commands() of the same submission, and
  // its end waits for every engine and invalidates the image, descriptor and shader caches. Texture uploads and
  // descriptor writes go here, so the draws recorded before and after them in commands() all see them (the
  // Vulkan path's upload command buffer). Only with CoreConfig::kb_previous.
  // copy = false: only inline descriptor writes (dkCmdBufPushData), which the 3D engine itself processes in order:
  // they need the caches invalidated but not a barrier that waits for every engine (with partial submits that drained
  // the GPU on each of them).
  DkCmdBuf PreviousCommands(bool copy = true) {
    previous_used_ = true;
    previous_with_copy_ |= copy;
    return previous_;
  }
  const CoreConfig& config() const { return config_; }

  // ---- Work slots (HowToDeko3d.md, section 5.8)
  // Starts recording work number `work` in slot work % slots: waits for that slot's previous fence, frees
  // the image memory released while it was recorded, rewinds its upload ring and its command memory.
  void BeginWork(uint64_t work);
  // Signals the slot's fence after everything recorded, submits it and flushes the queue.
  void FinishWork();
  bool OpenWork() const { return open_; }
  // The GPU has finished work number `work` (no wait).
  bool FinishedWork(uint64_t work);
  // Waits until the GPU has finished work number `work`; `last` is the newest work begun (an older one whose slot
  // has been reused since is finished already).
  void WaitWork(uint64_t work, uint64_t last);
  // Nanoseconds spent waiting for slot fences in BeginWork since start (the GPU being behind, not recording).
  uint64_t NsWaitingForFence() const { return ns_waiting_fence_; }
  // Submits what was recorded so far in the middle of a slot (without its fence) and keeps recording.
  void SendPartial();
  // Waits until the GPU is idle (at the end, or before freeing things whose last use is unknown).
  void WaitGpu() { disp_->WaitInactive(); }

  // ---- Memory
  // `bytes` of the current slot's upload ring (CPU-uncached: write it once, in order, never read it back).
  // Empty when the slot's ring is full (counted; the caller skips what needed it).
  Upload Reserve(uint32_t bytes, uint32_t alignment);
  // Bytes left in the open slot's upload ring (0 without an open slot), before any alignment.
  uint32_t FreeUpload() const;
  ImageBlock ReserveImage(uint32_t bytes, uint32_t alignment);
  // Returns it to the heap once the GPU has finished the slot being recorded now.
  void ReleaseImageLater(const ImageBlock& block);
  // GPU memory the CPU reads back (CPU-cached, GPU-uncached): flush its CPU cache (dkMemBlockFlushCpuCache)
  // before the GPU writes it and again before reading. Its own block: few and small (HowToDeko3d.md, 5.7).
  DkMemBlock CreateReadBlock(uint32_t bytes, const char* name);

  // Copies a DKSH's code into code memory and initializes `shader` from it. false (logged) if it does not fit or
  // is not a DKSH. Sets code_new(): code copied in the middle of a frame is only seen by the GPU after the
  // shader caches are invalidated (deko3d does it at dkQueueFlush only).
  bool LoadShader(DkShader& shader, std::span<const uint8_t> dksh, const char* name);
  bool code_new() const { return code_new_; }
  // Records the invalidation if code was loaded since the last one.
  void InvalidateCodeIfNeeded();

  // Image and sampler descriptor tables. The renderer writes them with dkCmdBufPushData only, ordered with the
  // commands (HowToDeko3d.md, section 5.4); BindDescriptors binds both (once per command buffer start).
  DkGpuAddr ImageDescriptors() const;
  DkGpuAddr SamplerDescriptors() const;
  void BindDescriptors();

  // kb_queries of CPU-uncached memory for dkCmdBufReportCounter (16 bytes per report).
  uint8_t* CpuQueries() const { return queries_cpu_; }
  DkGpuAddr GpuQueries() const { return queries_gpu_; }

  CoreStats TakeStats();

  // Called by deko3d's command buffers when they run out of memory (dkCmdBufMaker::cbAddMem).
  void MoreCommandMemory(DkCmdBuf which, size_t min);

 private:
  // The command memory one command buffer has used in one slot.
  struct SlotMemory {
    uint32_t used = 0;
    // Blocks created when the slice ran out, kept for the next time this slot runs out (after its fence).
    std::vector<std::pair<DkMemBlock, uint32_t>> overflow;
    size_t overflow_used = 0;
  };
  struct Slot {
    DkFence fence{};
    bool fenced = false;
    uint32_t upload_used = 0;
    SlotMemory commands, previous;
    std::vector<ImageBlock> per_release;
  };
  struct Chunk {
    DkMemBlock block = nullptr;
    uint32_t bytes = 0;
    std::vector<std::pair<uint32_t, uint32_t>> free;  // offset, bytes; sorted by offset
  };

  DkMemBlock CreateBlock(uint32_t bytes, uint32_t flags, const char* name);
  // The pre-list recorded so far, ended with its barrier; 0 if nothing was recorded in it.
  DkCmdList ClosePrevious();
  void AddChunk(uint32_t bytes);
  static void GiveBackOnChunk(Chunk& t, uint32_t offset, uint32_t bytes);

  CoreConfig config_;
  Device* disp_ = nullptr;
  DkCmdBuf commands_ = nullptr;
  DkCmdBuf previous_ = nullptr;
  bool previous_used_ = false;
  bool previous_with_copy_ = false;
  uint64_t ns_waiting_fence_ = 0;
  DkMemBlock memory_previous_ = nullptr;
  DkMemBlock upload_ = nullptr, memory_commands_ = nullptr, code_ = nullptr, descriptors_ = nullptr,
             queries_ = nullptr;
  std::vector<DkMemBlock> blocks_read_;
  uint8_t* upload_cpu_ = nullptr;
  DkGpuAddr upload_gpu_ = 0;
  uint8_t* queries_cpu_ = nullptr;
  DkGpuAddr queries_gpu_ = 0;
  std::vector<Slot> slots_;
  uint32_t slot_ = 0;
  bool open_ = false;
  uint32_t code_used_ = 0;
  bool code_new_ = false;
  std::vector<Chunk> chunks_;
  uint64_t commands_this_one_work_ = 0;
  CoreStats stats_;
};

// ---- Images
// Before dkImageLayoutInitialize of a block-linear 2D (array, cube, multisampled) image whose level 0 is `rows`
// rows tall (compressed formats: rows of blocks): deko3d 0.5.0 gives images of 6 to 8 rows of 8-row blocks a tile
// height that its layout and its descriptor disagree on, and the second column of blocks of level 0 lands on
// mip 1 (HowToDeko3d.md, section 6, item 3). This sets the tile its level 0 really uses.
void FixTileSize(DkImageLayoutMaker& m, uint32_t rows);

// ---- Presentation (HowToDeko3d.md, section 5.9)
class Presentation {
 public:
  static constexpr uint32_t kImages = 3;
  Presentation() = default;
  Presentation(const Presentation&) = delete;
  Presentation& operator=(const Presentation&) = delete;
  ~Presentation();

  // A swapchain of kImages RGBA8 images of that size on `window` (nullptr: the default window), in its own
  // memory block. `interval` 0 presents at once (the Vulkan path's IMMEDIATE), 1 waits for vsync.
  void Create(Device& disp, uint32_t width, uint32_t height, uint32_t interval, NWindow* window = nullptr);
  // Waits for the GPU and frees it. Safe to call twice.
  void Destroy();
  // Index of the image to draw into; the acquire is ordered on the queue before what is submitted next.
  int Acquire();
  void Present(int image);
  DkImage& Image(int i) { return images_[i]; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  bool created() const { return chain_ != nullptr; }

 private:
  Device* disp_ = nullptr;
  DkSwapchain chain_ = nullptr;
  DkMemBlock memory_ = nullptr;
  DkImage images_[kImages];
  uint32_t width_ = 0, height_ = 0;
};

// 1920x1080 docked, 1280x720 handheld (appletGetOperationMode). The game recreates the swapchain when it changes.
void ScreenSize(uint32_t& width, uint32_t& height);

}  // namespace rex::deko3d

// NFS's renderer code (nfsmw_pal/src/nfsmw_dk_*) still names these nfsmw::deko::..., until it is renamed.
namespace nfsmw::deko {
using namespace ::rex::deko3d;
}  // namespace nfsmw::deko
