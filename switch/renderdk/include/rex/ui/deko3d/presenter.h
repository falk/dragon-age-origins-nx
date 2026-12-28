#pragma once
// DAO: the parts of the SDK's rex/ui/deko3d/presenter.h that RenderDk uses (rexglue-sdk-nx,
// BSD-3-Clause): the refresh context with the image to paint, and the provider that owns the
// device and the compile worker. DAO's presenter paints straight into the swapchain's image
// (switch/renderdk/dao/presenter_dao.cpp) instead of the SDK's mailbox and UI pass.
#include <deko3d.h>

#include <cstdint>
#include <memory>

#include <rex/ui/deko3d/compiler.h>
#include <rex/ui/deko3d/core.h>
#include <rex/ui/presenter.h>

namespace rex::deko3d {

// The swapchain's format (the SDK's presenter has RGB10A2 mailbox images; DAO paints into the
// window's images directly).
inline constexpr DkImageFormat kFormatOutput = DkImageFormat_RGBA8_Unorm;

class Deko3dOutputContext final : public rex::ui::Presenter::GuestOutputRefreshContext {
 public:
  Deko3dOutputContext(bool& is_8bpc_out_ref, DkImage& image, uint32_t width, uint32_t height, uint64_t version)
      : GuestOutputRefreshContext(is_8bpc_out_ref), image_(image), width_(width), height_(height), version_(version) {}
  DkImage& image() const { return image_; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  // Changes when the image is another one: the renderer's views of it must be made again.
  uint64_t version() const { return version_; }

 private:
  DkImage& image_;
  uint32_t width_, height_;
  uint64_t version_;
};

class Deko3dProvider final {
 public:
  // The device, the queue and the compile worker. A deko3d failure ends the process (core.h).
  static std::unique_ptr<Deko3dProvider> Create();
  ~Deko3dProvider();
  Device& device() { return device_; }
  Compiler& compiler() { return *compiler_; }

 private:
  Deko3dProvider() = default;
  Device device_;
  std::unique_ptr<Compiler> compiler_;
};

}  // namespace rex::deko3d
