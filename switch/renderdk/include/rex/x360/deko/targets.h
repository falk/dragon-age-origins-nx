// nfsmw - deko3d renderer: the renderer backend of the graphics system (NativeTargets) on deko3d. Switch only.
//
// nfsmw_native_system.cpp reads the game's command ring and hands every draw, copy (resolve and clear) and Swap to
// a NativeTargets (nfsmw_native_targets.h); the Vulkan one is nfsmw_native_targets.cpp. This is the deko3d
// one, on the ring thread with its own Core.
//
// The implementation is RenderDk (nfsmw_dk_render.h): render targets, copies and the output pass in
// nfsmw_dk_targets.cpp, draws in nfsmw_dk_draws.cpp, textures in nfsmw_dk_textures.cpp.

#pragma once

#include <memory>

#include <rex/x360/targets.h>
#include <rex/x360/render_hooks.h>

// Forward-declare in the SDK namespace (rex::deko3d) and import, so this is the real SDK type, not a phantom
// local to nfsmw::deko that would shadow it.
namespace rex::deko3d {
class Deko3dProvider;
}
// `deko::X` in this renderer means the SDK deko3d layer.
namespace deko = ::rex::deko3d;

namespace rex::x360 {

std::unique_ptr<NativeTargets> CreateDeko3dTargets(deko::Deko3dProvider* provider,
                                                     rex::memory::Memory* memory,
                                                     rex::x360::RenderHooks& hooks = rex::x360::DefaultHooks());

}  // namespace rex::x360
