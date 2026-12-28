#pragma once
// DAO's side of RenderDk: the presenter DAO gives Present (the window's swapchain), the folder
// of the DKSH cache, and the log. switch/boot/render_deko.cpp drives it from the ring.
#include <filesystem>
#include <memory>

#include <rex/ui/deko3d/presenter.h>

namespace dao::render {

// RenderDk paints each Swap's frame into the acquired swapchain image, which is then presented.
std::unique_ptr<rex::ui::Presenter> CreatePresenter(rex::deko3d::Deko3dProvider& provider);

// The DKSH cache goes to <folder>/cache/dao_dksh.bin.
void SetDataFolder(const std::filesystem::path& folder);

}  // namespace dao::render
