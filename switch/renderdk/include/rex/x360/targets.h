// nfsmw - native renderer, part C2: render targets, copies (resolve and clear) and presentation of the
// game's image.
//
// Measured on PC: each Swap presents the destination of the last copy (RB_COPY_DEST_BASE), and during the
// videos and the title screen there are 2 copies per frame, both with a clear. This part does that without
// EDRAM: a render target is one Vulkan image per (base, format, pitch), and a resolved texture is another
// image per destination address, which is where the Swap looks it up through its fetch constant.

#pragma once

#include <functional>

#include <rex/x360/request.h>

#include <rex/graphics/registers.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace rex::memory {
class Memory;
}
namespace rex::ui {
class Presenter;
}
namespace rex::x360 {

// Registers a copy needs, taken from the ring sink's register mirror.
struct CopyRegs {
  uint32_t rb_surface_info = 0;
  uint32_t rb_color_info[4] = {};
  uint32_t rb_depth_info = 0;
  uint32_t rb_copy_control = 0;
  uint32_t rb_copy_dest_base = 0;
  uint32_t rb_copy_dest_pitch = 0;
  uint32_t rb_copy_dest_info = 0;
  uint32_t rb_color_clear = 0;
  uint32_t rb_color_clear_lo = 0;
  uint32_t rb_depth_clear = 0;
  uint32_t pa_sc_window_offset = 0;
  uint32_t pa_sc_window_scissor_tl = 0;
  uint32_t pa_sc_window_scissor_br = 0;
  uint32_t pa_its_sc_mode_cntl = 0;
  uint32_t pa_its_vtx_cntl = 0;
  // Fetch constant 0 as vertices: the copy rectangle (D3D9 puts it there).
  uint32_t fetch_vertices[2] = {};
};
// Not a Xenos bit (RB_COPY_CONTROL leaves bit 30 unused): a depth clear of the stencil only, the depth kept. Direct3D's
// clears with depthcontrol 8701 (color and stencil, Z off) are emulated as copies, which otherwise clear both.
constexpr uint32_t kCopyOnlyStencil = 1u << 30;

// Fetch constant 0 as a texture at the time of the Swap: VdSwap writes it.
struct SwapTexture {
  uint32_t dword[6] = {};
};

// Build the Swap's SwapTexture from a game's register mirror. VdSwap writes the frontbuffer descriptor into
// fetch constant 0 just before the Swap packet; the renderer reads the frontbuffer's physical address from
// swap.dword[1] (see RenderDk::Present / ResolvedTexture). Every game's ring reader does this on a Swap, so
// it lives here: pass the result to NativeTargets::Present. An empty SwapTexture leaves base=0 and the
// renderer finds no resolved texture (black screen).
// Runs `write` on a background thread of its own (one, created on first use, in order): writing to the SD card takes
// 10-50 ms per small operation and the ring thread must not wait for it. std::thread is not available on the Switch
// (std::system_error, Function not implemented): this uses rex::thread. deko3d backend (targets.cpp).
void EnqueueSdWrite(std::function<void()> write);

inline SwapTexture ReadSwapTexture(const uint32_t* regs) {
  SwapTexture t;
  for (uint32_t i = 0; i < 6; ++i) {
    t.dword[i] = regs[rex::graphics::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + i];
  }
  return t;
}

class NativeTargets {
 public:
  // The deko3d backend is created by CreateDeko3dTargets (nfsmw_dk_render.h / each game).
  virtual ~NativeTargets() = default;

  // Resolve and/or clear. false if it could not be done (each cause is logged once).
  virtual bool Copy(const CopyRegs& regs) = 0;

  // Submits pending work and draws the Swap's texture into the presenter's output. false if that Swap has
  // no resolved texture.
  virtual bool Present(rex::ui::Presenter* presenter, const SwapTexture& swap, uint32_t width,
                         uint32_t height) = 0;

  // 256-entry gamma ramp loaded by the game, 10 bits per channel (red, green, blue). Subsequent outputs
  // apply it the way the Xbox 360 display does. Called from the same thread as Present.
  virtual void GammaRamp(const std::array<std::array<uint16_t, 3>, 256>& ramp) = 0;

  // The game's occlusion queries (QueryOcclusion in nfsmw_native_system.cpp). Begin: whatever is drawn
  // until End counts for the base structure. End: returns the last complete count measured for
  // that structure, in host samples and from an earlier frame, or false if there is none yet.
  virtual void BeginOcclusion(uint32_t base) = 0;
  virtual bool FinishOcclusion(uint32_t base, uint64_t& samples) = 0;
  // Asynchronous form (Gears of War 2's Direct3D waits for each result): FinishOcclusionAsync records the end
  // of the query BeginOcclusion started at base and returns its ticket (0: not counted, no draw went into it or no
  // room); OcclusionResult gives that query's own count once the GPU has done it (false: not yet). Tickets never
  // asked for again are forgotten after a while.
  virtual uint64_t FinishOcclusionAsync(uint32_t base) {
    (void)base;
    return 0;
  }
  virtual bool OcclusionResult(uint64_t ticket, uint64_t& samples) {
    (void)ticket;
    (void)samples;
    return false;
  }
  // The game waits for a query of the work still being recorded (nothing more comes until it has its count): that
  // work is submitted now.
  virtual void SendOcclusions() {}
  // The game invalidated the GPU's texture cache for guest physical [base, base + size) (a coherency request after
  // the CPU wrote there): the textures read from it are fingerprinted again at their next use, this frame too.
  virtual void InvalidateTextureRange(uint32_t base, uint32_t size) {
    (void)base;
    (void)size;
  }
  // Accumulated: spans counted on the host, spans without room, published queries, published samples and
  // the maximum of a single query.
  virtual void OcclusionStats(uint64_t values[5]) const = 0;

  // Parts C3-C6: records a ring draw with its shaders. false if it could not.
  virtual bool Draw(const DrawRequest& request) = 0;
  // Debugging: every texture resolved during the next frame is written to the SD card as a BMP (a backend that can).
  virtual void RequestDump() {}
  virtual DrawStats GetDrawStats() const = 0;
  // Deferred vertex copies finished: before returning the read pointer to the game.
  virtual void WaitUploads() = 0;
  // Vertex copies queued and not done yet (only to measure the fences).
  virtual size_t PendingCopies() const { return 0; }

  // Depth copies to a resolved texture: they force keeping the depth tile.
  virtual uint64_t DepthCopies() const = 0;
  // Depth clears: color ones are already in Stats.
  virtual uint64_t DepthClears() const = 0;
  virtual void Stats(uint64_t& copies, uint64_t& clears, uint64_t& presented,
                            uint64_t& rejections) const = 0;
  // GPU nanoseconds of the measured submissions, accumulated (0 without timestamps).
  virtual void GpuTime(uint64_t& nanoseconds, uint64_t& jobs) const = 0;
  // End timestamp of the last measured submission, in nanoseconds per timestampPeriod (0 without
  // timestamps). Used to measure the real timestamp scale: on the console NVK declares 1 ns per unit and
  // it is ~1.628 ns.
  virtual uint64_t GpuMarkFinalNs() const = 0;
  // Submissions measured with precise intermediate timestamps (BOTTOM_OF_PIPE), accumulated.
  virtual uint64_t PreciseMarkJobs() const = 0;
  // Ring thread waits for the GPU (vkWaitForFences in Complete), accumulated.
  virtual void GpuWaits(uint64_t& times, uint64_t& nanoseconds) const = 0;
  // Actual duration of each GPU submission (wall clock, from submit to fence), to compare with the sum of
  // the timestamps.
  virtual void GpuJobDurations(uint64_t& times, uint64_t& nanoseconds) const = 0;
  // Cost of starting each command buffer (Record with no recording active) and of writing the read-backs
  // to guest memory, accumulated: {recordings, ns in Record, ns resetting pools, read-backs written,
  // texels written, ns writing them}.
  virtual void RecordCost(uint64_t cost[6]) const = 0;
  // GPU nanoseconds accumulated per category (kGpuOther..., nfsmw_native_draws.h).
  virtual void GpuTimePerCategory(
      std::array<uint64_t, kGpuCategories>& nanoseconds) const = 0;
  // Shaded fragments, vertex invocations and clipped primitives, accumulated per pass category (only
  // with nfsmw_native_stats_pipeline).
  virtual void PipelineStats(std::array<uint64_t, kGpuCategories>& fragments,
                                    std::array<uint64_t, kGpuCategories>& vertices,
                                    std::array<uint64_t, kGpuCategories>& primitives) const = 0;
  // Fragments and draws per pixel shader number (0 = no PS), accumulated over the diagnostic frames, and
  // how many of those frames there have been.
  // Image copies and megapixels per size bucket (<=64x64, <=320x320, <=1024x1024, larger), accumulated.
  virtual void CopiesPerSize(std::array<uint64_t, 4>& copies,
                               std::array<uint64_t, 4>& pixels) const = 0;
  virtual void PerShaderStats(std::vector<uint64_t>& fragments,
                                     std::vector<uint64_t>& draws,
                                     uint64_t& frames) const = 0;
  // Swaps by interval since the previous one (kBucketsSwap buckets) and submissions whose first timestamp
  // came before the previous submission's last one (the GPU chains them without a gap), accumulated.
  virtual void IntervalsBetweenSwaps(std::array<uint64_t, kBucketsSwap>& buckets, uint64_t& overlaps,
                                    double& worst_ms) const = 0;
  // Breakdown of Present's time, accumulated in nanoseconds and counts:
  // {waits for the previous output, ns; work submissions, ns in the queue lock, ns in vkQueueSubmit;
  //  output submissions, ns in the lock, ns in vkQueueSubmit; RefreshGuestOutput, ns before the callback,
  //  ns inside it, ns after}.
  virtual void PresentCost(uint64_t cost[12]) const = 0;
};

}  // namespace rex::x360
