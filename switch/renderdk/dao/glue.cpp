// DAO: what RenderDk takes from the rest of rexglue-sdk-nx (provider, presenter, log, executable
// folder, profiler counter), over DAO's runtime. The provider follows the SDK's
// Deko3dProvider::Create (src/ui/deko3d/presenter.cpp, BSD-3-Clause).
#include "dao_render.h"

#include <string>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/ui/deko3d/core.h>

void DaoLog(const char* text);   // switch/boot/main.cpp

void DaoRenderLog(int level, const std::string& line) {
  static const char* const kPrefix[] = {"", "", "warning: ", "error: "};
  DaoLog((std::string(kPrefix[level & 3]) + line).c_str());
}

extern "C" void RexSwitchPerfCount(unsigned) {}

namespace {
std::filesystem::path g_folder = "sdmc:/switch/dao/userdata";
}

namespace rex::filesystem {
std::filesystem::path GetExecutableFolder() { return g_folder; }
}  // namespace rex::filesystem

namespace rex::deko3d {

std::unique_ptr<Deko3dProvider> Deko3dProvider::Create() {
  SetReg([](const char* line) { DaoLog(line); }, nullptr);
  std::unique_ptr<Deko3dProvider> p(new Deko3dProvider());
  p->device_.Create(true);
  p->compiler_ = std::make_unique<Compiler>();
  return p;
}

Deko3dProvider::~Deko3dProvider() {
  compiler_.reset();
  device_.Destroy();
}

}  // namespace rex::deko3d

namespace dao::render {

namespace {

// The window's swapchain (core's Presentation, RGBA8): each refresh
// paints into the image just acquired, and presents it once the refresher has submitted.
class Presenter final : public rex::ui::Presenter {
 public:
  explicit Presenter(rex::deko3d::Deko3dProvider& provider) {
    // 1280x720, the game's frame and the Lite's screen. The default window keeps those
    // dimensions when docked too (the system scales it), so a 1920x1080 chain would be cropped.
    chain_.Create(provider.device(), 1280, 720, 1);
  }

  bool RefreshGuestOutput(uint32_t, uint32_t, uint32_t, uint32_t,
                          std::function<bool(GuestOutputRefreshContext& context)> refresher) override {
    const int image = chain_.Acquire();
    bool is8bpc = false;
    rex::deko3d::Deko3dOutputContext context(is8bpc, chain_.Image(image), chain_.width(), chain_.height(),
                                              uint64_t(image) + 1);
    const bool painted = refresher(context);
    // Presented either way: the acquired image has to go back to the window.
    chain_.Present(image);
    return painted;
  }

 private:
  rex::deko3d::Presentation chain_;
};

}  // namespace

std::unique_ptr<rex::ui::Presenter> CreatePresenter(rex::deko3d::Deko3dProvider& provider) {
  return std::make_unique<Presenter>(provider);
}

void SetDataFolder(const std::filesystem::path& folder) { g_folder = folder; }

}  // namespace dao::render
