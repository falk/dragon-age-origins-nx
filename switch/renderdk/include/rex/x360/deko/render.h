// nfsmw - deko3d renderer: the renderer backend (NativeTargets) on deko3d. Switch only.
//
// One class, RenderDk, in three files:
//   nfsmw_dk_targets.cpp   frames and work slots, render targets, copies (resolve and clear), the output pass with
//                           the gamma ramp, statistics;
//   nfsmw_dk_draws.cpp    each draw: shaders and their DKSH, vertex input, indices, constants, state;
//   nfsmw_dk_textures.cpp   game textures (fingerprints, untiling, uploads), samplers and descriptors.
//
// What it reuses from the Vulkan backend: the PM4 reading and everything above NativeTargets is the same code
// (nfsmw_native_system.cpp), and the Xbox 360 arithmetic is shared (nfsmw_native_xenos.h). The decisions of each
// draw (what is skipped, which shader variant, the framing) are the Vulkan backend's, ported as they are. What is
// not: there are no pipelines, render passes or descriptor sets. Each piece of state is emitted only when it changes,
// textures are bound as handles, and uploads and descriptor writes go in the slot's pre-list (Core), which runs
// before the frame's draws, as the Vulkan path's upload command buffer does.
//
// Stage P2 (docs/HowToDeko3d.md): videos, menus, the title screen, races, and the exposure read-back to guest
// memory. Not yet: cubemaps made of resolved faces, the shadow minimum, the deferred sky, early depth variants,
// resolves without copies and occlusion queries. The log of this work is docs/deko3d-devlog.md.

#pragma once

#include <deko3d.h>
#include <rex/x360/shader_entry.h>
#include <rex/x360/render_hooks.h>

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/ui/deko3d/cache_dksh.h>
#include <rex/x360/deko/geometry.h>
#include <rex/ui/deko3d/core.h>
#include <rex/x360/targets.h>
#include <rex/x360/vertices_dedupe.h>

namespace rex::memory {
class Memory;
}

// Forward-declare in the SDK namespace (rex::deko3d) and import, so these are the real SDK types, not phantoms
// local to nfsmw::deko that would shadow them (as happened with Core).
namespace rex::deko3d {
class Deko3dProvider;
class Compiler;
}
// `deko::X` in this renderer means the SDK deko3d layer.
namespace deko = ::rex::deko3d;

namespace rex::x360 {

using ::rex::x360::ShaderEntry;

// Deferred log from the renderer; the game's hooks decide where it goes (used in RenderDk methods, where hooks_ exists).
#define X360_REPORT(...) hooks_.Report(fmt::format(__VA_ARGS__))

// An image of the renderer: a render target, a resolved texture or a game texture.
struct ImageDk {
  DkImage image{};
  deko::ImageBlock memory;
  DkImageType type = DkImageType_2D;
  DkImageFormat format = DkImageFormat_None;
  uint32_t width = 0, height = 0;
  uint32_t layers = 1;  // 6 for a cubemap, the slices of a 3D texture
  uint32_t levels = 1;
  bool depth = false;
  bool alive = false;
  // Resolved with copy_dest_swap: red and blue are swapped (the fetch constant's swizzle undoes it).
  bool swap_rb = false;
  uint64_t series = 0;  // unique per creation: the key of its descriptors
  uint64_t drawn_at = 0;  // drawn_ after the last draw into it (render targets)
  uint64_t version = 0;  // resolved textures: goes up every time a resolve writes it (the cubemaps' faces)
  // Render targets only, and they stay with the target when its image is swapped (SwapImages):
  //  - contents_invalid: a resolve without copying gave this target's image to the resolved texture at
  //    resolved_base; if the game draws on it or resolves it again without clearing, it is brought back first.
  //  - clear_pending: a depth clear asked for and not done yet. It is done right after the target is next bound
  //    for drawing, so the GPU's ZCULL data (which deko3d drops whenever another depth target is bound) starts the
  //    pass valid; or before the target is copied or swapped.
  bool contents_invalid = false;
  uint32_t resolved_base = 0;
  uint64_t swap_key = 0;
  bool clear_pending = false;
  float clear_z = 1.0f;
  uint8_t clear_stencil = 0;
  float clear_color[4] = {};  // color targets: the last clear's value (pending or done)
  // The useful area (nfsmw_dk_erase_area_useful): targets are max(720, pitch) tall (1280x1280 for a 1280x720 scene,
  // 320x720 for a 256x256 cubemap face), and clears only cover the rows the game uses. used_height: the largest draw
  // scissor bottom or resolve y1 seen (0 = not known yet, the whole target is cleared). clear_height: the rows the last
  // clear covered; band_dirty: the rows below hold what was there before it, and are cleared to the same value before
  // anything reaches them (FullBand), so the result is exactly a whole clear.
  uint32_t used_height = 0;
  uint32_t clear_height = 0;
  bool band_dirty = false;
  // Render targets: the MSAA mode (RB_SURFACE_INFO bits 16-17) of the last pass that bound it, for its EDRAM
  // footprint (D3dClearOverlaps). The image itself is always one sample.
  uint32_t msaa = 0;
};

// A texture the game reads from its memory, with what decides when to look at its bytes again.
struct TextureDk {
  ImageDk image;
  uint64_t raw_hash = 0;      // XXH3 of the guest bytes (base level and mips)
  uint64_t frame = UINT64_MAX;  // last frame it was checked
  uint64_t next = 0;           // frame of the next check
  uint32_t interval = 1;           // frames between checks: 1 to 32
  bool with_contents = false;       // uploaded at least once
  bool every_frame = false;         // a glyph cache: rechecked on every frame it is used
  // nfsmw_native_hashes_sampling: the sample fingerprint (HashSample) of the content raw_hash describes, and
  // how many rechecks in a row took the sample alone; the checks deferred in a row by the per-frame budget.
  uint64_t sample_hash = 0;
  bool sample_valid = false;
  uint32_t samples_consecutive = 0;
  uint32_t deferrals = 0;
  uint64_t bytes = 0;
  uint32_t guest_lo = 0, guest_hi = 0;  // the guest bytes its fingerprint reads (physical; 0, 0: not known)
  uint32_t mips_lo = 0, mips_hi = 0;
  bool invalidated = false;  // by a coherency request: the next check is whole and never deferred
  std::array<uint64_t, 6> faces_version{};  // a cubemap of resolved faces: the version of each face it holds
};

// The vertex input of a vertex shader with the fetches D3D patched into it (the Vulkan backend's EntryVertices,
// as deko3d state).
struct VertexInputDk {
  std::array<DkVtxAttribState, 16> attributes{};  // by input location; the ones not given are fixed (0)
  uint32_t n_attributes = 0;                      // up to the last location used, plus one
  struct Link {
    uint32_t slot = 0;   // vertex fetch constant (0-95)
    uint32_t stride = 0;  // bytes
  };
  std::vector<Link> links;
  std::array<DkVtxBufferState, 16> state_buffers{};
  std::array<uint32_t, 16> remaps{};  // g_InputRemap by location
  uint32_t specialization = 0;         // bit 0: a packed 10_11_11 normal
  struct Attribute {
    uint32_t location, link, offset;
  };
  std::vector<Attribute> list;  // for the diagnostics: the position's stream
  // The fetches the shader does itself (VertexFetchElement::manual): each one's descriptor for dsVfetch (shader_common.h
  // of the deko3d library: uint4 {storage buffer | format << 8 | signed << 16 | integer << 17, offset, stride,
  // g_InputRemap code}) at its element's position, and the fetch constants of the storage buffers (0-3).
  struct Manual {
    uint32_t k = 0;  // the element's position: the descriptor's index
    uint32_t slot = 0, format = 0, offset = 0, stride = 0, remap = 0;
    bool with_sign = false, integer = false;
  };
  std::vector<Manual> manual;
  std::vector<uint32_t> slots_manual;  // storage buffer b reads vertex fetch constant slots_manual[b]
};

class RenderDk final : public NativeTargets {
 public:
  RenderDk(deko::Deko3dProvider& provider, rex::memory::Memory* memory,
           rex::x360::RenderHooks& hooks = rex::x360::DefaultHooks());
  ~RenderDk() override;

  // ---- NativeTargets (nfsmw_dk_targets.cpp, except Draw)
  bool Copy(const CopyRegs& regs) override;
  bool Present(rex::ui::Presenter* presenter, const SwapTexture& swap, uint32_t width, uint32_t height) override;
  void GammaRamp(const std::array<std::array<uint16_t, 3>, 256>& ramp) override;
  void BeginOcclusion(uint32_t base) override;
  bool FinishOcclusion(uint32_t base, uint64_t& samples) override {
    (void)base;
    samples = 0;
    return false;  // only the asynchronous form is measured: the system answers the game with its "visible" value
  }
  uint64_t FinishOcclusionAsync(uint32_t base) override;
  bool OcclusionResult(uint64_t ticket, uint64_t& samples) override;
  void SendOcclusions() override;
  void OcclusionStats(uint64_t values[5]) const override;
  void InvalidateTextureRange(uint32_t base, uint32_t size) override;
  bool Draw(const DrawRequest& request) override;  // nfsmw_dk_draws.cpp
  void RequestDump() override { dump_requested_ = true; }
  DrawStats GetDrawStats() const override;
  void WaitUploads() override {}  // vertices are copied on the ring thread, before Draw returns
  uint64_t DepthCopies() const override { return copies_depth_; }
  uint64_t DepthClears() const override { return clears_depth_; }
  void Stats(uint64_t& copies, uint64_t& clears, uint64_t& presented, uint64_t& rejections) const override;
  void GpuTime(uint64_t& nanoseconds, uint64_t& jobs) const override;
  uint64_t GpuMarkFinalNs() const override { return 0; }
  uint64_t PreciseMarkJobs() const override { return 0; }
  void GpuWaits(uint64_t& times, uint64_t& nanoseconds) const override;
  void GpuJobDurations(uint64_t& times, uint64_t& nanoseconds) const override { times = nanoseconds = 0; }
  void RecordCost(uint64_t cost[6]) const override;
  void GpuTimePerCategory(std::array<uint64_t, kGpuCategories>& nanoseconds) const override {
    nanoseconds = gpu_categories_ns_;
  }
  void PipelineStats(std::array<uint64_t, kGpuCategories>& fragments,
                            std::array<uint64_t, kGpuCategories>& vertices,
                            std::array<uint64_t, kGpuCategories>& primitives) const override;
  void CopiesPerSize(std::array<uint64_t, 4>& copies, std::array<uint64_t, 4>& pixels) const override;
  void PerShaderStats(std::vector<uint64_t>& fragments, std::vector<uint64_t>& draws,
                             uint64_t& frames) const override;
  void IntervalsBetweenSwaps(std::array<uint64_t, kBucketsSwap>& buckets, uint64_t& overlaps,
                            double& worst_ms) const override;
  void PresentCost(uint64_t cost[12]) const override;

 private:
  // ---- Frames and work slots (nfsmw_dk_targets.cpp)
  // Opens a work slot if none is open: everything recorded goes into one.
  void EnsureWork();
  // Closes the open slot and submits it (the fence, then the pre-list and the commands).
  void CloseWork();
  // The upload ring of the slot is full: submit and continue in the next slot.
  bool ChangeSlot();
  // Everything the draw path remembers having emitted is forgotten: the next draw emits its state again. After a
  // new command list, a clear, a copy, the output pass.
  void ForgetState();
  // Recorded before anything of a frame's first slot: what the previous frame's output sampled is read, and the
  // tiled cache stays off (deko3d never writes it: HowToDeko3d.md, section 6, item 7).
  void StartWork();
  // A Full barrier: transfers (copies, blits) are ordered against the 3D engine (HowToDeko3d.md, section 5.6).
  void TransferBarrier();
  // The barriers around copy engine transfers (copies, read-backs), only where there is a hazard: before a transfer
  // if 3D work was recorded since the last barrier, and after one before the next 3D work (HasWork3D). The copy
  // engine runs its transfers one after another (non-pipelined, with flush), so transfers need nothing between them.
  void BeforeTransfer();
  void Before3D();
  bool work_3d_without_barrier_ = true;  // 3D work since the last Full barrier
  bool transfer_without_barrier_ = false;  // a transfer since the last Full barrier
  // A depth target's content changed behind the GPU's ZCULL data (a swap of images, a restore by copy): the next 3D
  // work invalidates it first (HowToDeko3d.md, section 6, item 6: deko3d only drops it when another address is bound).
  bool invalidate_zcull_ = false;
  // Copies on the 3D engine (Copy3D): a resolve as a draw that reads the source with texelFetch and writes the
  // destination as a render target (depth through gl_FragDepth). The 3D engine is several times faster than the copy
  // engine (0.78 ms per Mpixel), keeps compressed images compressed, and orders against draws with Fragments barriers
  // instead of Full ones. rop_without_barrier_: render target writes since the last barrier that made them visible to
  // sampling; copy3d_pending_: a copy since then, which the next draw or clear waits for.
  // modes_sign (4 ints, per destination channel): 0 copy, 1 signed 8-bit, 2 biased (2x - 1); nullptr: plain copy.
  // bytes_depth: a depth source written to a color destination as the guest's 32-bit depth word in bytes
  // (DepthBytes).
  bool Copy3D(const ImageDk& source, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, ImageDk& target,
                uint32_t dx, uint32_t dy, const int32_t* modes_sign = nullptr, bool bytes_depth = false);
  bool rop_without_barrier_ = true;
  bool copy3d_pending_ = false;
  uint64_t copies_3d_ = 0, barriers_fragments_ = 0;
  DkShader fs_copy_color_{}, fs_copy_depth_{}, fs_copy_sign_{}, fs_bytes_depth_{};
  bool fs_copy_color_valid_ = false, fs_copy_depth_valid_ = false, fs_copy_sign_valid_ = false,
       fs_bytes_depth_valid_ = false;
  // A depth resolve fetched as 8_8_8_8 color: the GPU reads the bytes of the 32-bit word the resolve wrote (depth in
  // the top 24 bits, stencil in the low 8), so X is the stencil and Y..W the depth's bytes from the lowest. The host
  // resolve holds depth only (its 3D copy writes no stencil), read as depth in every channel. Dead Space 2's ghost
  // necromorphs (final fight) take their mask from that X: the stencil their draws wrote, 255 on them and 0 around;
  // read as depth they came out faint. So the resolves to a base such a fetch was seen reading get a color image
  // of those bytes, made from the depth target at each resolve (DepthCopy), sampled instead (textures.cpp).
  struct DepthBytes {
    ImageDk image;
    uint64_t version = UINT64_MAX;  // the resolve's version it was made with
  };
  std::unordered_map<uint32_t, DepthBytes> bytes_depth_;
  std::unordered_set<uint32_t> bases_bytes_depth_;
  void MakeDepthBytes(const ImageDk& depth, uint32_t base, const ImageDk& resolved, int32_t x0,
                             int32_t y0, uint32_t width, uint32_t height, uint32_t dx, uint32_t dy);
  // A resolved texture sampled with signed or biased components (TextureSign 1 or 2): the GPU applies them while
  // fetching, the host image holds the unsigned values, so a converted copy is sampled instead (textures.cpp).
  struct ConvertedSign {
    ImageDk image;
    uint64_t version = UINT64_MAX;
  };
  std::unordered_map<uint64_t, ConvertedSign> converted_sign_;
  // A resolved texture sampled by a fetch smaller than it (a 320x180 resolve into a 640-wide texture, read as 320x180):
  // a copy of its top-left corner at the fetch's size, so normalized coordinates cover what the game means.
  const ImageDk* CroppedResolve(const ImageDk& resolved, uint32_t width, uint32_t height);
  std::unordered_map<uint64_t, ConvertedSign> cropped_;
  // Depth resolves of one size laid one after another in memory and fetched as one taller texture (Dead Space 3's
  // shadow cascades: three 960x960 resolves 0x384000 bytes apart, read as 960x2880): an image of the fetch's size with
  // each slice copied to its rows, and the series and version of the resolve each slice came from.
  struct StackedDk {
    ImageDk image;
    uint64_t series[4] = {};
    uint64_t versions[4] = {};
  };
  const ImageDk* StackedResolve(uint32_t base, const ImageDk& first, uint32_t height);
  std::unordered_map<uint64_t, StackedDk> stacked_;
  std::set<uint32_t> biases_seen_;  // depth-only target widths whose bias was logged (Draw)
  // A 3D texture whose slices are resolved textures (Dead Space 2's color grading LUT, Copy): its host image and the
  // version of each slice it holds.
  struct ResolvedVolume {
    ImageDk image;
    std::vector<uint64_t> versions;
    uint64_t frame = UINT64_MAX;
  };
  std::unordered_map<uint64_t, ResolvedVolume> volumes_resolved_;
  const ImageDk* SignedResolve(const ImageDk& resolved, uint32_t signs);
  deko::Upload Reserve(uint32_t bytes, uint32_t alignment);

  // ---- Render targets and resolved textures (nfsmw_dk_targets.cpp)
  ImageDk* ColorTarget(uint32_t base, uint32_t format, uint32_t pitch);
  // The target still holds, unchanged, the whole texture last resolved from it to `base`.
  bool TargetHoldsResolved(const ImageDk& target, uint32_t base);
  bool TargetHoldsResolvedDepth(const ImageDk& depth, uint32_t base);
  // Copies nothing samples before the next copy over them: learned per destination and its copy's place in the
  // frame, then skipped; a sample of a skipped one turns that skip off for good.
  struct DeadWatch {
    uint32_t base = 0, ordinal = 0, count_previous = 0;
    uint64_t last_key = 0;
    uint64_t frame = UINT64_MAX;
    bool has_last = false, last_skipped = false, sampled = false;
  };
  struct DeadCopy {
    uint32_t streak = 0;
    bool banned = false;
  };
  std::vector<DeadWatch> dead_watch_;
  std::unordered_map<uint64_t, DeadCopy> dead_copies_;
  std::unordered_set<uint64_t> swap_banned_;  // color resolves whose swap caused a restore or reload miss
  uint32_t note_skip_base_ = 0;  // a reload's texture it doesn't read (the draw being set up)
  bool CopyIsDead(uint32_t base, uint32_t texels, uint64_t* out_key = nullptr);
  void NoteSampled(uint32_t base) {
    if (base != note_skip_base_) {
      for (DeadWatch& w : dead_watch_) {
        w.sampled |= w.base == base;
      }
    }
  }
  uint64_t CopyCounters() const;  // clears, bands, restores: what changes a color target without a draw
  ImageDk* DepthTarget(uint32_t base, uint32_t format, uint32_t pitch);
  // The resolved texture at that address, if one exists and has content.
  // `width`/`height`: the size the fetch constant gives (0 = any). With several sizes resolved to that address
  // (resolved_other_), the one of that size.
  const ImageDk* ResolvedTexture(uint32_t address, uint32_t width = 0, uint32_t height = 0);
  struct Resolved {
    ImageDk image;
    uint32_t guest_format = 0;
    bool written = false;
    bool last_copy_skipped = false;
    uint64_t usage = 0;  // usage_resolved_ when last resolved or sampled: the least recent size goes first
    // The last copy into it, to skip one repeating it with nothing changed.
    std::array<uint64_t, 6> last_copy{};
  };
  // The frame dump (RequestDump): from one Swap to the next, each resolved texture written is copied to a read-back
  // block; at the next Swap the GPU is waited for and they are written as BMPs (targets.cpp, FinishDump).
  struct DumpEntry {
    uint32_t offset = 0, width = 0, height = 0, bpp = 0, base = 0, guest_format = 0;
    DkImageFormat format = DkImageFormat_None;
  };
  void DumpResolved(const ImageDk& image, uint32_t base, uint32_t guest_format);
  void FinishDump();
  bool dump_requested_ = false, dumping_ = false;
  uint32_t draws_without_send_ = 0;  // draws recorded since the last submission (nfsmw_dk_send_partial)
  DkMemBlock dump_block_ = nullptr;
  uint8_t* dump_cpu_ = nullptr;
  DkGpuAddr dump_gpu_ = 0;
  uint32_t dump_used_ = 0, dumps_ = 0;
  std::vector<DumpEntry> dump_;
  // The width of the texture a resolve writes (see Copy): the pitch, or the resolve's own width when it starts at the
  // left edge and is narrower than the pitch by less than 32 texels (the rest is padding), unless the address already
  // has a texture of the full pitch and height: then it is a box in it.
  uint32_t ResolvedWidth(uint32_t base, int32_t x0, uint32_t resolve_width, uint32_t pitch, uint32_t height) const;
  Resolved* GetResolved(uint32_t base, uint32_t width, uint32_t height, uint32_t format, bool swap_rb,
                            bool depth);
  bool CreateImage(ImageDk& image, DkImageType type, DkImageFormat format, uint32_t width, uint32_t height,
                   uint32_t layers, uint32_t levels, uint32_t flags, const char* what);
  void DestroyImage(ImageDk& image);
  // A new render target starts as the Vulkan path's: color 0, depth 1 and stencil 0.
  void PrepareTarget(ImageDk& image);
  bool Rect(const CopyRegs& reg, uint32_t pitch, int32_t& x0, int32_t& y0, int32_t& x1, int32_t& y1);
  void ClearDepth(const CopyRegs& reg, uint32_t pitch);
  void DepthCopy(const CopyRegs& reg, uint32_t pitch, bool would_clear);
  // D3D's clear by draw (its own vertex shader): the color part of the last one, for a depth part that stands in for
  // its other rows through EDRAM (D3dClearAlias).
  struct D3dColorClear {
    bool valid = false;
    uint32_t base = 0, format = 0, pitch = 0, msaa = 0;
    float color[4] = {};
  };
  D3dColorClear d3d_color_clear_;
  // The color base of the last draw if it was a D3D clear with color (D3dClearOverlaps), else UINT32_MAX.
  uint32_t d3d_clear_color_base_ = UINT32_MAX;
  void D3dClearAlias(const uint64_t keys[5], uint32_t msaa, const uint8_t* vertices, uint32_t stride, uint32_t count);
  void D3dClearOverlaps(const uint64_t keys[5], uint32_t masks, uint32_t msaa, uint32_t control_depth,
                        uint32_t stencil_reference, const uint8_t* vertices, uint32_t stride, uint32_t count);
  void TileBase(const CopyRegs& reg, uint32_t format, uint32_t width, uint32_t pitch_target, uint32_t& base,
                uint32_t& dy, uint32_t& height) const;
  // A pending depth clear (ImageDk::clear_pending) recorded now on its own: before a copy or a swap reads it.
  void DoPendingClear(ImageDk& target);
  // A clear of a rectangle smaller than the target, done now inside it (Copy and ClearDepth clear whole
  // targets otherwise). The final fight of Dead Space 2 clears only the box of ghost Nicole's room.
  // only_stencil: a depth target's stencil only, its depth kept (kCopyOnlyStencil); only_depth: the reverse.
  void ClearRect(ImageDk& target, int32_t x0, int32_t y0, int32_t x1, int32_t y1, const float* color,
                        float z, uint8_t stencil, bool only_stencil = false, bool only_depth = false);
  bool PartialRect(const ImageDk& target, int32_t x0, int32_t y0, int32_t x1, int32_t y1) const {
    return x0 > 0 || y0 > 0 || x1 < int32_t(target.width) || y1 < int32_t(target.height);
  }
  std::unordered_set<uint64_t> clears_rect_seen_;  // ClearRect: each rectangle logged once
  // The rows of a clear: the useful area, if known.
  uint32_t ClearHeight(const ImageDk& target) const;
  // The clear of a bound target (index `i` among the bound colors, or depth) on rows [from, until).
  void ClearRows(ImageDk& target, uint32_t i, uint32_t from, uint32_t until);
  // Something is about to reach row `until` of a target: its useful area grows, and the rows its last clear left are
  // cleared first. `bound`: bound in the current pass at index `i` (color) or as depth.
  void FullBand(ImageDk& target, uint32_t until, bool bound, uint32_t i);
  // The bound pass's targets (BeginPass), for FullBand in each draw.
  std::array<ImageDk*, 5> images_pass_{};
  // nfsmw_native_front_buffer_lazy: the resolve of the scene to the front buffer is not copied. The Swap paints from the
  // render target (its clear is deferred until it is bound again, after the output pass); anything that would change
  // the target first, or a draw that samples the front buffer, makes the copy then (MaterializeFrontBuffer).
  struct FrontBuffer {
    bool pending = false;
    uint32_t base = 0;
    ImageDk* target = nullptr;
    Resolved* resolved = nullptr;
    uint32_t width = 0, height = 0;
  } front_buffer_;
  uint32_t last_front_buffer_ = 0;       // the front buffer of the last Swap
  uint32_t front_buffer_stale_ = 0;     // painted from its target: the texture itself was not written
  bool front_buffer_off_ = false;      // a late read showed up: copies from then on
  uint64_t front_saved_ = 0, front_copied_ = 0, bands_completed_ = 0;
  void MaterializeFrontBuffer();
  // Lazy depth resolve: avoids copying 1280x720 scene depth (12E0D000) when subsequent passes only read depth
  // (e.g. distortiongeom sampling + transparent VFX depth-testing with Z_WRITE=0). Materialized on any Z/S write.
  struct LazyDepth {
    bool pending = false;
    uint32_t base = 0;
    ImageDk* depth = nullptr;
    Resolved* resolved = nullptr;
  };
  LazyDepth lazy_depth_{};
  uint32_t lazy_depth_stale_ = 0;
  bool lazy_depth_must_copy_ = false;
  void MaterializeLazyDepth();
  // Before a target's content changes (a pass binds it, a clear, a band): the pending front copy from it is made.
  void BeforeTargetChange(const ImageDk* target) {
    if (front_buffer_.pending && front_buffer_.target == target) {
      MaterializeFrontBuffer();
    }
  }
  // The images (and descriptors) of a render target and a resolved texture of the same size and format change places:
  // the resolve without a copy.
  void SwapImages(ImageDk& target, ImageDk& resolved);
  // A render target whose content went to a resolved texture in a swap gets it back (copy), before it is drawn on or
  // resolved again; or, for the shadow map's car pass while the shadow minimum is applied, a clear instead.
  void RestoreContents(ImageDk& target, bool for_resolver);

  // ---- nfsmw_native_shadow_min (nfsmw_dk_targets.cpp), the Vulkan backend's, ported with its guards: the shadow
  // map's car pass is drawn over a cleared target instead of the world copied back (1600x1600), and the draws that
  // sample the texture with the cars take the minimum with the world's (tfetch2DShadowMin, spec bit 23). It watches
  // kShadowMinCycles clean cycles before applying and switches off for the session at the first difference.
  void ShadowMinAfterSwap(const ImageDk& target, uint32_t base, bool would_clear);
  bool ShadowMinInTimeRestore(ImageDk& target);
  void ShadowMinCopyFrom(const ImageDk& source);
  void ShadowMinBeforeErase(const ImageDk& target);
  void ShadowMinResolvedWritten(uint32_t base);
  void ShadowMinDifference(const char* reason, uint32_t datum);
  void ShadowMinNotSuitable(const char* reason, uint32_t datum);
  void ShadowMinCycleFailure(const char* reason, uint32_t datum, bool permanent);
  bool ShadowMinOn() const;
  bool CarsShadowPass(const ImageDk* depth, bool only_depth);
  void CarsShadowDraw(bool exact, uint32_t control_z);
  uint32_t CarsShadowAddress() const;
  const ImageDk* CarsShadowPartner(bool able, uint32_t ps);
  enum : uint32_t { kSmFree = 0, kSmAfterWorld = 1, kSmCars = 2 };
  enum : uint32_t { kSmWatching = 0, kSmApplying = 1, kSmOff = 2 };
  uint32_t sm_state_ = kSmFree, sm_phase_ = kSmWatching;
  const ImageDk* sm_target_cycle_ = nullptr;
  const ImageDk* sm_target_ = nullptr;
  uint32_t sm_world_cycle_ = 0, sm_world_ = 0, sm_cars_ = 0;
  bool sm_cycle_clean_ = false, sm_cycle_clear_ = false, sm_world_rewritten_ = false, sm_on_ = false;
  bool sm_virtual_ = false, sm_virtual_valid_ = false;
  bool cars_shadow_pass_ = false;
  uint64_t sm_clean_consecutive_ = 0, sm_cycles_ = 0, sm_cycles_applied_ = 0, sm_differences_ = 0;
  uint64_t sm_draws_cars_ = 0, sm_draws_not_exact_ = 0, sm_reads_min_ = 0, sm_reads_if_same_ = 0;
  uint64_t sm_reads_normals_ = 0, sm_late_reads_ = 0, sm_reads_unable_ = 0;
  uint64_t swaps_ = 0, restores_ = 0, clears_deferred_ = 0, cubes_refreshed_ = 0;
  uint64_t report_swaps_ = 0, report_restores_ = 0, report_cubes_ = 0, report_skies_ = 0;
  bool Reject(uint32_t cause, const char* text);
  void Warn(uint32_t cause, const char* text);

  // ---- Read-back of small resolved textures to guest memory (nfsmw_dk_targets.cpp). The game measures the
  // scene's brightness for its automatic exposure by reading the 64x64 resolves on the CPU; without them it reads
  // stale memory, takes the scene for very dark and opens the exposure all the way (washed-out image, white sky).
  // The rectangle is copied to a CPU-cached block in the same work and written to guest memory, tiled and in the
  // guest's byte order, once that work's fence has passed: the Vulkan path's ReadResolved and WriteReads.
  void ReadResolved(const CopyRegs& reg, const ImageDk& image, int32_t x0, int32_t y0, uint32_t dx,
                    uint32_t dy, uint32_t width, uint32_t height);
  // The read-backs of work slot `slot`, whose fence has passed.
  void WriteReads(uint32_t slot);
  // Those of the submitted works whose fence has passed, without waiting (once per frame).
  void WriteFinishedReads();
  // GPU time by category, as the Vulkan path's C2 report: a timestamp each time the category changes (a pass with
  // other targets, a copy, a clear), kMarksPerSlot at most per work, in the core's report block. `category` is
  // one of kGpu* (nfsmw_native_request.h) or kGpuEnd, the end of the work.
  void GpuMark(uint32_t category);
  // The marks of the work last recorded in slot `slot`, once its fence has passed: time per category, the whole
  // work, and the GPU idle gap since the previous work.
  void ReadGpuMarks(uint32_t slot);
  struct ReadDk {
    uint32_t offset = 0;  // in the slot's part of read_block_
    uint32_t base = 0;    // RB_COPY_DEST_BASE
    int32_t x0 = 0, y0 = 0;  // texel of the texture where the rectangle starts
    uint32_t width = 0, height = 0;
    uint32_t pitch = 0, target_height = 0;  // RB_COPY_DEST_PITCH
    uint32_t info = 0;                     // RB_COPY_DEST_INFO
  };
  struct SlotReads {
    std::vector<ReadDk> pending;
    uint64_t work = 0;  // the work they were recorded in
    uint32_t used = 0;   // bytes of the slot's part of read_block_
  };

  // ---- Output (nfsmw_dk_targets.cpp)
  bool CreateOutputShaders();
  const DkShader* RampShader(uint32_t variant);
  bool PaintOutput(DkImage& output, uint32_t output_width, uint32_t output_height, const ImageDk& source, uint32_t width,
                    uint32_t height);
  void RecomputeRamp();
  void SaveCacheIfNeeded(bool already);
  void PeriodicReport();

  // ---- The deferred sky (nfsmw_native_sky_deferred, nfsmw_dk_draws.cpp): the scene's sky dome, painted first on
  // an empty depth buffer and then mostly covered, is recorded after the opaque draws of its pass instead, where the
  // depth test discards what the world covers. The same image (the Vulkan path explains why), with the same guard: 90
  // frames with exactly one dome before deferring, and off for the session if two show up in one frame.
  void EmitPendingSky();
  void CloseSkyGuardFrame();

  // ---- Draws (nfsmw_dk_draws.cpp)
  const VertexInputDk* Entry(const DrawRequest& p);
  uint64_t EntryKey(const DrawRequest& p) const;
  bool ComputeEntry(const DrawRequest& p, VertexInputDk& entry);
  uint32_t ComputeFraming(const uint32_t* r, uint32_t vte, bool without_crop, uint32_t mode_sc, float viewport[6],
                            float ndc[4], DkScissor& scissor);
  bool BeginPass(const uint64_t keys[5], uint32_t pitch, uint32_t msaa, bool overwrite_color0 = false);
  // The DKSH of a library shader for that specialization value (masked) and, for a vertex shader, the
  // interpolators it keeps. nullptr if it cannot be had (logged once).
  // `variant_ps` (pixel shaders): kVariant* flags (nfsmw_dk_draws.cpp), part of the DKSH cache key; 0 is the
  // library's shader as is.
  // `remaps` (vertex shaders): the draw's input remap codes, folded into the GLSL as literals; nullptr reads them
  // from the constants.
  const DkShader* Shader(const ShaderEntry& entry, uint32_t specialization, uint32_t outputs,
                           uint32_t variant_ps = 0, const std::array<uint32_t, 16>* remaps = nullptr);
  struct InfoShader {
    uint64_t hash = 0;      // HashSpirv
    uint32_t mask = ~0u;    // SpecializationMask
    uint32_t interpolators = 0;    // pixel shader: the locations it reads
    uint32_t textures_shadow = 0;  // pixel shader: sampler2DShadow bindings (hardware PCF)
    bool interpolators_ready = false;
    uint32_t remap_slots = 0;  // vertex shader: the input remap locations it reads
    bool remap_ready = false;
  };
  InfoShader& Info(const ShaderEntry& entry);
  void CollectCompilations();

  // ---- Textures, samplers and descriptors (nfsmw_dk_textures.cpp)
  struct FormatDk {
    DkImageFormat format = DkImageFormat_None;
    uint8_t block = 1;        // texels per block side
    uint8_t bytes = 1;         // bytes per block
    uint8_t unit_order = 0;  // 0 = no byte swap, else 2 or 4 bytes
    uint16_t swizzle_host = 0;
    bool rgba4 = false;  // k_4_4_4_4: guest 16-bit texels, expanded on the CPU to the host's RGBA8 (from 678f3ff)
  };
  static bool Format(uint32_t format, FormatDk& f);
  // The descriptor slot of the texture a fetch constant names (0 = the empty one of that type), with what the shader
  // needs: the host size (1/size) and whether it is sampled without filtering (depth).
  // `valid_until`: the last frame the answer holds without asking again (a game texture until its next fingerprint
  // check; resolved textures and cubemaps, this frame only).
  uint32_t PrepareTexture(const uint32_t* f, uint16_t shader_type, uint32_t& width, uint32_t& height, bool& point,
                           uint64_t& valid_until);
  // view_format: DkImageFormat_None keeps the image's; a compatible one reinterprets it (signed, sRGB).
  // stencil: a depth image's stencil (unsigned integer) instead of its depth.
  uint32_t View(const ImageDk& image, uint32_t swizzle_guest, uint16_t swizzle_host,
                   DkImageFormat view_format = DkImageFormat_None, bool stencil = false);
  uint32_t Sampler(const uint32_t* f, bool point, bool shadow_compare = false);
  uint32_t Empty(uint16_t shader_type) const;
  bool ReadLevel(uint64_t address, bool tiling, uint32_t pitch_blocks, uint64_t row_bytes, const FormatDk& tf,
                 uint32_t ox, uint32_t oy, uint32_t bx, uint32_t by, uint32_t bx_host, uint8_t* target);
  bool ReadVolume(const uint32_t* f, const FormatDk& tf, uint32_t blocks_x, uint32_t blocks_y, uint32_t background,
                   uint32_t blocks_x_host, uint32_t blocks_y_host, uint32_t pitch_blocks, bool tiling,
                   uint8_t* data);
  bool CreateEmpty();
  uint32_t ReserveImageDescriptor();
  void ReleaseDescriptors(uint64_t series);
  void WriteImageDescriptor(uint32_t slot, const DkImageView& view);
  void DropTexturesIfNeeded();

  deko::Deko3dProvider& provider_;
  deko::Compiler& compiler_;
  rex::memory::Memory* memory_;
  rex::x360::RenderHooks& hooks_;  // the game's effects and image settings (default: none)
  deko::Core core_;  // the ring thread's

  // Work slots and frames
  uint64_t work_ = 0;
  uint64_t frame_ = 1;
  bool prepare_every_frame_ = false;  // the texture being prepared is drawn by Scaleform's text shader
  // The last work of each of the latest frames (by frame_ % 4), for the frames-in-flight limit (Swap).
  uint64_t frame_last_work_[4] = {};
  uint64_t series_images_ = 0;

  // Render targets, resolved textures
  std::unordered_map<uint64_t, ImageDk> targets_;
  std::unordered_map<uint64_t, ImageDk> depths_;
  std::unordered_map<uint32_t, Resolved> resolved_;
  // The other sizes resolved to the same address, kept instead of destroyed. Dead Space 2 resolves 1280x360 and
  // 1280x720 to one address every frame: each resolve destroyed and recreated the other's texture (175 times in
  // 10 s), and the effects that sample the older one read an empty image (half the screen, in the decompression
  // scene). Key: base, width, height, host format. At most kOtherPerBase per address, the least recently used
  // dropped first: Dante's Inferno resolves five sizes to one address, and dropping by key order (the smallest
  // heights kept) destroyed the 1280x720 and 1280x360 ones of every frame again.
  std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, Resolved> resolved_other_;
  static constexpr uint32_t kOtherPerBase = 6;
  uint64_t usage_resolved_ = 0;
  // Read-backs: kBytesReadSlot per work slot in one CPU-cached, GPU-uncached block
  std::vector<SlotReads> reads_;
  DkMemBlock read_block_ = nullptr;
  uint8_t* read_cpu_ = nullptr;
  DkGpuAddr read_gpu_ = 0;
  uint64_t reads_done_ = 0, reads_written_ = 0, reads_without_room_ = 0;
  // Occlusion queries: the GPU's samples-passed counter reported at each query's start and end (16 bytes each, a
  // pair per query) into a CPU-cached block. A query's count is read once its work's fence has passed.
  struct QueryDk {
    uint32_t pair = 0;          // pair index in occlusion_block_
    uint64_t ticket = 0;
    uint64_t work = 0;      // the work its end was recorded in
    uint64_t drawn = 0;    // drawn_ at its start: a query no draw went into is not counted
  };
  static constexpr uint32_t kPairsOcclusion = 4096;
  DkMemBlock occlusion_block_ = nullptr;
  uint8_t* occlusion_cpu_ = nullptr;
  DkGpuAddr occlusion_gpu_ = 0;
  uint32_t occlusion_next_ = 0;
  std::unordered_map<uint32_t, QueryDk> occlusion_open_;     // by base: started, not ended
  std::deque<QueryDk> occlusion_pending_;                     // ended, the GPU has not finished them
  std::unordered_map<uint64_t, uint64_t> occlusion_lists_;         // by ticket: counted, not asked for yet
  uint64_t occlusion_ticket_ = 0;
  uint64_t occlusion_stats_[5] = {};  // as OcclusionStats
  void ReadFinishedOcclusions();
  // GPU time: timestamps at the start and the end of each work's command list (the pre-list's uploads before it are
  // not counted). Totals since start, as GpuTime gives them.
  std::vector<std::vector<uint8_t>> marks_;  // per slot: the category starting at each timestamp
  uint64_t gpu_ns_ = 0, gpu_jobs_ = 0;
  std::array<uint64_t, kGpuCategories> gpu_categories_ns_{};
  uint64_t mark_end_previous_ = 0;  // raw end timestamp of the last work read
  // nfsmw_native_skip_clears_repeated: per image (its series), the last clear value while nothing has been
  // drawn since (the global draw count then).
  struct ClearState {
    uint64_t value = 0;
    uint64_t draws = UINT64_MAX;
  };
  std::unordered_map<uint64_t, ClearState> clear_previous_;
  uint64_t clears_skipped_ = 0, copies_repeated_ = 0, reloads_skipped_ = 0, copies_dead_ = 0;
  // Pixel shader variants in use (report): early depth, glow natural or soft.
  uint64_t draws_z_early_ = 0, draws_glow_ = 0;

  // Textures, samplers, descriptors. Image descriptors: 0-2 the empty 2D, 3D and cube textures, then on demand.
  // A freed slot waits for the fence of the slot it was freed in.
  std::unordered_map<uint64_t, TextureDk> textures_;
  uint64_t bytes_textures_ = 0;
  // Texture checks (the Vulkan path's C3): the sampled recheck of stable textures (nfsmw_native_hashes_sampling,
  // its guard: the first kSamplesToCheck stable rechecks compute both hashes) and the per-frame budget
  // (nfsmw_native_hashes_kb_frame). Counters are totals.
  static constexpr uint64_t kSamplesToCheck = 3000;
  static constexpr uint32_t kDeferralMax = 8;
  // Guest addresses whose sample missed a change the whole hash saw: always rechecked whole (at most this many,
  // then sampling is off for all).
  static constexpr size_t kBasesWithoutSampleMax = 4;
  std::unordered_set<uint32_t> bases_without_sample_;
  int32_t sampling_hashes_ = -1;  // -1: not read yet; 0: off; N: 1 in N stable rechecks is whole
  uint64_t hashes_budget_ = 0;  // bytes per frame, 0 = no limit
  uint64_t frame_hashes_ = 0, bytes_hash_frame_ = 0;
  uint64_t samples_checked_ = 0, samples_hits_ = 0, samples_distinct_ = 0;
  uint64_t bytes_hash_ = 0, bytes_saved_sample_ = 0, deferred_hashes_ = 0;
  uint64_t report_bytes_hash_ = 0, report_bytes_saved_sample_ = 0, report_samples_hits_ = 0;
  uint64_t report_hashes_deferred_ = 0;
  std::unordered_map<uint64_t, uint32_t> views_;                  // (series, swizzles) -> descriptor
  std::unordered_map<uint64_t, std::vector<uint64_t>> views_per_series_;
  std::vector<uint32_t> descriptors_free_;
  std::vector<std::vector<uint32_t>> descriptors_per_release_;  // per work slot
  uint32_t next_descriptor_ = 8;
  std::unordered_map<uint64_t, uint32_t> samplers_;  // key -> descriptor
  uint32_t next_sampler_ = 1;
  std::array<ImageDk, 3> empty_;
  std::vector<uint8_t> temporal_;  // untiled texture levels before they go to the upload ring
  // Per fetch constant, within one frame: the slot, the size and whether it is a point sample.
  struct CacheFetch {
    std::array<uint32_t, 6> fetch{};
    uint64_t frame = UINT64_MAX;
    uint64_t valid_until = 0;
    uint64_t generation = 0;
    uint32_t slot = 0, sampler = 0, sampler_shadow = 0, width = 0, height = 0;
  };
  std::array<CacheFetch, 512> cache_fetch_{};
  uint64_t textures_generation_ = 1;
  uint64_t textures_invalidated_ = 0, report_textures_invalidated_ = 0;  // coherency requests that hit a texture (InvalidateTextureRange)  // goes up when a resolved texture appears or changes size

  // Shaders
  std::unordered_map<const ShaderEntry*, InfoShader> info_shaders_;
  struct LoadedKey {
    const ShaderEntry* entry;
    uint32_t specialization;
    uint32_t outputs;
    uint32_t remaps;
    bool operator==(const LoadedKey&) const = default;
  };
  struct HashLoaded {
    size_t operator()(const LoadedKey& c) const {
      return std::hash<const void*>()(c.entry) ^ (size_t(c.specialization) * 0x9E3779B97F4A7C15ull) ^
             (size_t(c.outputs) << 17) ^ (size_t(c.remaps) * 0xBF58476D1CE4E5B9ull);
    }
  };
  std::unordered_map<LoadedKey, std::unique_ptr<DkShader>, HashLoaded> loaded_;  // nullptr: failed
  deko::CacheDksh cache_;
  bool cache_dirty_ = false;
  std::thread saving_;  // writes the cache file (SaveCacheIfNeeded)
  uint64_t cache_saved_ns_ = 0;
  uint32_t compiled_in_act_ = 0, compiled_in_background_ = 0, hits_cache_ = 0;
  uint32_t compiled_background_only_ = 0;  // DAO_DK_COMPILE_BACKGROUND_ONLY: compiles queued with their draws skipped
  // Background compiles (the exact vertex shader variant, while the one with every interpolator draws). The
  // worker's callback outlives this object if it has to, so its mailbox is shared.
  struct Tray {
    std::mutex lock;
    std::vector<std::pair<deko::CacheDksh::Key, std::vector<uint8_t>>> done;
    uint32_t failed = 0;
  };
  std::shared_ptr<Tray> tray_ = std::make_shared<Tray>();
  std::unordered_map<uint64_t, bool> in_background_;  // keys queued (by a hash of the key)
  DkShader fs_empty_{};
  bool fs_empty_valid_ = false;
  // Rectangle lists: drawn as triangles, the geometry shader adds each one's fourth corner (rexglue-sdk-nx 678f3ff).
  DkShader gs_rects_{};
  bool gs_rects_valid_ = false;

  // Vertex input (the same VS with the same patched fetches gives the same input)
  std::unordered_map<uint64_t, std::unique_ptr<VertexInputDk>> entries_;
  const ShaderEntry* vs_entry_ = nullptr;
  uint64_t entry_generation_ = UINT64_MAX;
  const VertexInputDk* current_entry_ = nullptr;

  // What the draw path has emitted in the current command list
  struct Recorded {
    bool valid = false;
    uint64_t pass[5] = {};
    bool pass_valid = false;
    uint32_t pass_width = 0, pass_height = 0;
    uint64_t pass_series = 0;  // goes up at every pass change (the framing cache depends on it)
    const DkShader* vs = nullptr;
    const DkShader* ps = nullptr;
    const DkShader* gs = nullptr;  // gs_rects_ or none
    DkRasterizerState raster{};
    DkColorState color{};
    DkColorWriteState masks{};
    DkDepthStencilState depth{};
    std::array<DkBlendState, 4> blends{};
    float viewport[6] = {};
    bool flipped = false;
    DkScissor scissor{};
    float blend_constant[4] = {};
    float bias[2] = {};
    uint32_t stencil[2] = {};
    bool restart = false;
    const VertexInputDk* entry = nullptr;
    std::array<DkResHandle, 32> textures{};
    uint32_t n_textures = 0;
    DkGpuAddr ubo[3] = {};
  } g_;
  // The deferred sky: its whole state as the draw left it in g_, and what g_ does not hold.
  struct SkyDk {
    Recorded state;
    std::array<DkBufExtents, 16> buffers{};
    uint32_t n_buffers = 0;
    bool with_indices = false, indices_16 = false;
    DkGpuAddr indices = 0;
    DkPrimitive primitive = DkPrimitive_Triangles;
    uint32_t n_indices = 0, vmin = 0, count = 0;
  };
  SkyDk sky_{};
  bool sky_pending_ = false;
  uint32_t draws_in_pass_ = 0;
  uint32_t pass_category_ = kGpuOther;  // the bound pass's GPU category, again after a transfer in the middle of it
  uint64_t keys_pass_previous_[5] = {};
  enum : uint32_t { kSkyWatching = 0, kSkyDeferring = 1, kSkyDiscarded = 2 };
  uint32_t sky_guard_ = kSkyWatching;
  uint32_t sky_guard_in_frame_ = 0, sky_guard_max_ = 0;
  uint64_t sky_guard_frames_ = 0, sky_guard_with_one_ = 0;
  uint64_t sky_deferred_ = 0, sky_emitted_ = 0;
  // Vertex uploads already made in this work slot (the Vulkan path's DedupeVertices: exact within a work, forgotten at
  // every guest wait for the GPU, g_ring_syncs).
  DedupeVertices dedupe_;
  uint32_t dedupe_sync_view_ = 0;
  // nfsmw_dk_profile_gpu_s: one frame every N seconds gets a GPU timestamp right before and right after each draw
  // (that frame is slower: the GPU finishes each draw before the next), so each pass and each shader gets its own
  // time; the report names the shaders by their library fingerprint, with uam's registers and code size.
  struct ShaderDataDk {
    uint64_t hash = 0;
    uint32_t number = 0, spec = 0, variant = 0;
    bool vertices = false;
    uint32_t regs = 0, bytes_code = 0, scratch = 0;
  };
  std::unordered_map<const DkShader*, ShaderDataDk> data_shaders_;
  std::unordered_set<const DkShader*> constants_registered_;  // pixel shaders whose constants the variants logged
  struct ProfileMark {
    const DkShader* vs;
    const DkShader* ps;
    uint64_t pass;  // g_.pass_series
    uint32_t category, width, height;
    uint64_t color, depth;  // the pass keys of target 0 and depth
    uint32_t vertices;            // indices or vertices drawn
    // For the most expensive single draws: the viewport and scissor sizes, the color write masks, RB_DEPTHCONTROL,
    // the first texture (size, format, sampler key) and how many textures.
    float vp_width, vp_height;
    uint32_t scissor_width, scissor_height, masks, depth_control;
    uint32_t tex_width, tex_height, tex_format, tex_sampler, textures;
    // 0: the draw. Otherwise an extra copy of the draw before it (the repeat test): 1 identical, 2 with sampler 0,
    // 3 with the empty 1x1 textures, 4 writing only target 0 (nfsmw_dk_profile_variants).
    uint32_t repeat;
  };
  static constexpr uint32_t kMarksProfile = 4096;
  std::vector<ProfileMark> profile_marks_;
  DkMemBlock profile_block_ = nullptr;
  uint8_t* profile_cpu_ = nullptr;
  DkGpuAddr profile_gpu_ = 0;
  bool profiling_ = false, profile_pending_ = false;
  uint64_t profile_frame_ = 0, profile_work_ = 0, profile_ns_ = 0;
  void ProfileOnFrameChange();
  void ProfileReport();
  // The previous draw's textures (Draw reuses them when the pixel shader and its samplers' fetch words match).
  struct PreviousTextures {
    const ShaderEntry* ps = nullptr;
    uint64_t work = UINT64_MAX, generation = 0, valid_until = 0;
    bool due_cars = false;
    uint32_t dir_cars = 0;
    std::array<uint32_t, 96> fetch{};
    std::array<DkResHandle, 32> textures{};
    uint32_t n_textures = 0;
    std::array<uint32_t, 32> inverse{};
    std::array<uint32_t, 4> tex0{};
  } textures_previous_;
  uint64_t textures_reused_ = 0, report_textures_reused_ = 0;
  // Vertex and index ranges kept across frames (nfsmw_dk_geometria.h, nfsmw_dk_geometry_mb).
  deko::GeometryStore geometry_;
  deko::GeometryStore::Stats report_geometry_{};
  // Ring thread time per draw by stage (ns, totals): preparation (indices, vertex ranges), textures, state, uploads and
  // the draw.
  std::array<uint64_t, 6> ns_stages_{};  // preparing, textures, state, vertices, indices, constants and the draw
  std::array<uint64_t, 6> report_stages_{};
  uint64_t report_dedupe_bytes_ = 0;
  uint64_t report_copies_3d_ = 0, report_barriers_fragments_ = 0, report_front_ = 0, report_bands_ = 0, report_repeated_ = 0, report_reloads_ = 0, report_dead_ = 0;
  // Framing cache (framing_generation and the pass)
  uint64_t framing_generation_ = UINT64_MAX;
  uint64_t framing_pass_series_ = UINT64_MAX;
  float framing_viewport_[6] = {};
  float framing_ndc_[4] = {};
  DkScissor framing_scissor_{};
  uint32_t framing_empty_ = 0;
  // Constants: the last upload of each block, valid within one slot
  uint64_t constants_vs_generation_ = UINT64_MAX, constants_ps_generation_ = UINT64_MAX;
  uint32_t constants_vs_bytes_ = 0, constants_ps_bytes_ = 0;
  DkGpuAddr constants_vs_gpu_ = 0, constants_ps_gpu_ = 0;
  uint64_t constants_work_ = UINT64_MAX;
  // Constants by differences (nfsmw_dk_constants_per_differences): one block per stage and work slot, written whole
  // once when the work starts and then kept in step with the game's registers by pushing only the 16-byte registers
  // that changed (dkCmdBufPushConstants: inline in the command list, in order with the draws). The game changes a
  // few registers per draw (a world matrix) and the copy of whole blocks into uncached memory was most of the ring
  // thread's "uploads" stage. The comparison is exact (against what was pushed); the generations only decide
  // whether to compare. The deferred sky keeps whole copies: later pushes would change what it reads.
  uint64_t blocks_work_ = UINT64_MAX;
  DkGpuAddr vs_block_ = 0, ps_block_ = 0, shared_block_ = 0;
  std::array<uint32_t, 1024> shadow_vs_{};  // 256 registers
  std::array<uint32_t, 1024> shadow_ps_{};  // 256 registers
  std::array<uint32_t, 128> shadow_shared_{};
  uint64_t block_vs_generation_ = UINT64_MAX, block_ps_generation_ = UINT64_MAX;
  uint32_t block_vs_covered_ = 0, block_ps_covered_ = 0;  // bytes compared at that generation
  uint64_t regs_pushed_ = 0, pushes_ = 0, report_regs_pushed_ = 0, report_pushes_ = 0;
  static constexpr uint32_t kWordsShared = 124;  // 31 float4: what the deko3d library declares
  uint32_t shared_previous_[kWordsShared] = {};
  DkGpuAddr shared_gpu_ = 0;
  uint64_t shared_work_ = UINT64_MAX;
  float pass_scale_ = 1.0f;

  // Output: the guest output pass and the game's gamma ramp
  DkShader vs_output_{};
  bool vs_output_valid_ = false;
  std::array<std::unique_ptr<DkShader>, 8> ramps_{};  // by variant: exact, grading, FXAA
  std::array<bool, 8> ramps_attempted_{};
  std::array<std::array<uint16_t, 3>, 256> ramp_game_{};
  std::array<float, 256 * 4 + 8> ramp_values_{};
  ImageDk ramp_table_;     // the ramp as a 256x1 RGBA32F texture (kFsRamp)
  bool ramp_upload_ = true;   // ramp_values_ changed: upload it before the next output pass
  uint64_t postprocess_version_ = UINT64_MAX;
  bool grading_ = false;
  bool ramp_gamma_ = true;
  bool ramp_identity_ = true;
  bool fxaa_noted_ = false;
  uint64_t series_output_ = UINT64_MAX;  // the guest output image's version, for its descriptor
  uint32_t output_slot_ = 3;            // image descriptor 3: the output pass's source

  // Statistics
  uint64_t copies_ = 0, clears_ = 0, presented_ = 0, rejected_ = 0, drawn_ = 0;
  uint64_t copies_depth_ = 0, clears_depth_ = 0;
  uint64_t textures_created_ = 0, textures_uploads_ = 0, bytes_uploaded_ = 0;
  uint64_t changes_slot_ = 0, barriers_ = 0;
  std::array<uint64_t, kBucketsSwap> buckets_swap_{};
  double worst_swap_ms_ = 0;
  uint64_t last_swap_ns_ = 0;
  uint64_t ns_recording_ = 0;
  std::unordered_map<uint32_t, uint64_t> causes_;
  std::unordered_map<uint32_t, bool> warned_;
  uint64_t report_ns_ = 0;
  uint64_t report_draws_ = 0, report_frames_ = 0;
  // The counters at the previous report: the report gives what happened in its interval
  uint64_t report_copies_ = 0, report_clears_ = 0, report_barriers_ = 0, report_created_ = 0;
  uint64_t report_uploads_ = 0, report_bytes_uploaded_ = 0, report_ns_recording_ = 0, report_reads_ = 0;
  uint64_t report_gpu_ns_ = 0, report_gpu_jobs_ = 0, report_wait_ns_ = 0, report_skipped_ = 0;
  uint64_t report_z_early_ = 0;
  std::array<uint64_t, kGpuCategories> report_categories_{};
};

std::unique_ptr<NativeTargets> CreateDeko3dTargets(deko::Deko3dProvider* provider, rex::memory::Memory* memory,
                                                    rex::x360::RenderHooks& hooks);  // default in nfsmw_dk_targets.h

// Host formats of what the backend can draw into and resolve to (targets.cpp). false: not handled yet.
bool ColorTargetFormatDk(uint32_t target_format, DkImageFormat& host);  // ColorRenderTargetFormat
bool ResolvedFormatDk(uint32_t copy_format, DkImageFormat& host);        // ColorFormat of RB_COPY_DEST_INFO

}  // namespace rex::x360
