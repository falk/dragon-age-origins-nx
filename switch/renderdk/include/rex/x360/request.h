// nfsmw - native renderer: what the graphics system hands a renderer backend for each draw, and the
// statistics and report helpers they share. No graphics API here: the Vulkan backend (nfsmw_native_draws.h,
// nfsmw_native_targets.cpp) and the deko3d one (nfsmw_dk_targets.cpp) both use it.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace rex::x360 {

struct ShaderEntry;

// GPU time categories (ContextTargets::GpuMark and the C2 report).
inline constexpr uint32_t kGpuOther = 0;
inline constexpr uint32_t kGpuShadows = 1;   // depth-only targets of 1600 or more
inline constexpr uint32_t kGpuScene = 2;    // 1280
inline constexpr uint32_t kGpuReflection = 3;   // 640
inline constexpr uint32_t kGpu320 = 4;       // 320: cubemap faces and blur
inline constexpr uint32_t kGpuSmaller = 5;   // under 320
inline constexpr uint32_t kGpuCopies = 6;    // C2 copies to resolved textures
inline constexpr uint32_t kGpuClears = 7;  // C2 color and depth clears
// 1280 targets without depth: full-screen post-processing and HUD ("scene" is kept for the ones with
// depth, the geometry).
inline constexpr uint32_t kGpuSceneWithoutDepth = 8;
// Not a pass type but the GPU gap between the end of one submission and the start of the next.
inline constexpr uint32_t kGpuGapBetweenJobs = 9;
inline constexpr uint32_t kGpuCategories = 10;
// Buckets of the histogram of intervals between Swaps (originally <15, 15-18, 18-25, 25-30, 30-36, 36-50,
// >=50 ms). Now 11 buckets: the top ones were all lumped into ">=50 ms", where 83 % of race frames fell,
// so a 55 ms frame could not be told from a 150 ms one, which is exactly the difference between "slow"
// and "stuttering".
inline constexpr uint32_t kBucketsSwap = 11;

// Stages of the C6 report. The last four split the pass change, which on the console is the most
// expensive and most variable stage.
inline constexpr uint32_t kStagesDraw = 12;

struct DrawRequest {
  const uint32_t* regs = nullptr;       // register mirror of the ring sink
  const ShaderEntry* vs = nullptr;
  const ShaderEntry* ps = nullptr;
  std::span<const uint32_t> vs_microcode;  // patched by D3D (last IM_LOAD)
  uint64_t vs_generation = 0;                // changes with every VS IM_LOAD
  uint64_t vs_constants_generation = 0;     // changes when 0x4000-0x43FF are written
  uint64_t ps_constants_generation = 0;     // changes when 0x4400-0x47FF are written
  /*
   * The two most expensive stages of recording a draw on the console are "textures" (4.1 ms per frame) and
   * the viewport/scissor that the C6 report includes in "pipeline". Both are pure functions of registers
   * that almost never change between consecutive draws, so the ring sink tracks when they really change
   * (it compares the value before writing it, as with the constants) and the count arrives here.
   *
   * A consumer can keep the last value seen next to its result (the 48+16 texture slots and the 32 1/size
   * words of the shared block; the VkViewport, the VkRect2D and ndc[4]) and skip the whole recomputation
   * while it does not change; the framing cache does this with framing_generation. A generation that goes
   * up too often only causes extra work, never a wrong draw.
   */
  uint64_t fetch_generation = 0;             // changes when 0x4800-0x48BF are written (fetch constants)
  uint64_t framing_generation = 0;          // viewport, scissor, crop, rasterization mode
  // kVeg* flags (nfsmw_native_hooks.h) of the record the draw comes with; 0 = no verdict from the game
  // (nfsmw_d3d_vegetation_game).
  uint16_t vegetation_game = 0;
};

struct DrawStats {
  uint64_t drawn = 0;
  uint64_t rejected = 0;
  uint64_t pipelines = 0;
  uint64_t textures = 0;
  uint64_t uploads_texture = 0;
  uint64_t megabytes_uploaded = 0;  // vertices, indices, constants and textures
  uint64_t megabytes_textures = 0;  // texture images created (base level, no eviction)
  uint64_t ms_pipelines = 0;  // creating pipelines, accumulated
  // Accumulated for "C6 counters" (the system prints the differences per report).
  uint64_t passes = 0;             // render passes started
  uint64_t sends_full = 0;     // submissions due to a full upload buffer
  uint64_t ns_sends_full = 0;  // inside those submissions, including the wait for the GPU
  uint64_t bytes_vertices = 0;
  // Deduplication of vertex uploads within the frame.
  uint64_t dedupe_hits = 0;
  uint64_t dedupe_bytes = 0;
  uint64_t dedupe_collisions = 0;
  uint64_t bytes_indices = 0;
  uint64_t samplers = 0;          // samplers prepared
  uint64_t samplers_cache = 0;    // of those, resolved by the register cache
  uint64_t ns_passes = 0;          // inside FinishPass + BeginPass on a pass change
  uint64_t ns_vertices = 0;       // copying vertices with byte swap
  uint64_t entries_computed = 0;   // ComputeEntry due to another VS generation
  uint64_t ns_entries = 0;           // inside ComputeEntry
  uint64_t entries_reused = 0; // Entry with the same generation and VS
  uint64_t passes_per_generation = 0;  // pass change due to a new command buffer
  uint64_t passes_per_target = 0;     // pass change due to other render targets
  uint64_t passes_resumed = 0;      // the same pass, closed earlier by a copy or a clear
  uint64_t ns_render_pass = 0;        // in vkCmdBeginRenderPass + vkCmdEndRenderPass
  uint64_t texels_passes = 0;          // area opened, summed over every pass opening
  // The same area, split by render target type (indices kGpuShadows..kGpuSmaller).
  std::array<uint64_t, kGpuCategories> texels_per_category{};
  // Pass openings per render target type, to know the average area of each.
  std::array<uint64_t, kGpuCategories> passes_per_category{};
  // Draws and triangles per render target type. With each one's GPU time (C2 report) it is possible to
  // tell whether an expensive pass is geometry-bound or pixel-bound: the counts do not depend on the
  // machine, so what is measured on PC holds for the console.
  std::array<uint64_t, kGpuCategories> draws_per_category{};
  // Draws with no color to write, by whether their pixel shader is needed.
  uint64_t draws_ps_useless = 0;
  uint64_t draws_ps_needed = 0;
  // Shadow map draws by their constant c1 (g_bShadowMapAlphaEnabled).
  uint64_t shadows_alpha_active = 0;
  uint64_t shadows_alpha_off = 0;
  std::array<uint64_t, kGpuCategories> triangles_per_category{};
  // Submissions (upload slot changes) with constants through UBOs and in total, to separate the modes of
  // nfsmw_native_constants_ubo_toggle_s in the report.
  uint64_t sends_ubo = 0;
  uint64_t sends = 0;
  // How many draws really change the 488 bytes of shared constants. It decides whether the comparison or
  // the double memcpy is what needs to get cheaper.
  uint64_t shared_watched = 0;
  uint64_t shared_changed = 0;
  uint64_t bytes_repeated_frame = 0;  // nfsmw_native_diag_vertices_repeated
  uint64_t bytes_equal_previous = 0;
  uint64_t ns_hash_vertices = 0;
  // Rejections by cause (Reject in the .cpp), most frequent first.
  std::vector<std::pair<uint32_t, uint64_t>> causes;
  // Accumulated nanoseconds per stage of the draws that get recorded: state, indices, textures, pass,
  // uploads, pipeline and recording.
  std::array<uint64_t, kStagesDraw> stages_ns{};
  // Scene draws that allow or prevent early depth rejection.
  uint64_t scene_with_discard = 0;
  uint64_t scene_without_discard = 0;
  // Recorded draws with the stopwatch (1 in kCronometroEach): the divisor of stages_ns and ns_vertices.
  uint64_t drawn_timed = 0;
  // Shadow map vegetation dropped right on entry, before paying for indices, textures, upload and pass. It
  // was counted but never printed anywhere, so the gain could not be verified at first. Now it is printed.
  uint64_t vegetation_early = 0;
};

/*
 * Incremented every time the ring thread handles a guest wait for the GPU (WAIT_REG_MEM). That is the
 * only point at which the game may legally rewrite a vertex range it has already referenced in this
 * frame, so it is where upload deduplication must forget what it recorded. See
 * nfsmw_native_vertices_dedupe.h.
 */
extern std::atomic<uint32_t> g_ring_syncs;

/*
 * The ring thread's reports are written on another thread (nfsmw_native_deferred_reports).
 *
 * The ring's periodic dump (the system report, every 20 s) took 29-32 ms, and not because of formatting:
 * the log is synchronous (log_async = false) and every 2-4 lines the SD FILE is flushed to the card. In
 * one race there were 6 stutters of 60 ms or more: 3 ended 40-70 ms after a dump started, and 1 within
 * 0.12 s of the C6 substages line (0.5 would be expected by chance).
 * The line is formatted on the calling thread (it reads the ring's state, which is only consistent on its
 * own thread) and queued; the "NFSMW reports" thread (priority 0x3B) writes it. The queue never blocks
 * the producer: if it fills up, the line is dropped and counted. Defined in nfsmw_native_system.cpp.
 */

}  // namespace rex::x360
