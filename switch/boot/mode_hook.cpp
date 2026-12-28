// The game mode controller's update, hooked as photo_mode.cpp does on Windows (photo mode
// itself isn't built here): the cheats run their scripts from it (ui/cheats.cpp; on the
// Switch only those asked for through DAO_INPUT_LIVE, cheats::RunWithoutMenu).
#include "stdafx.h"
#include "ui/cheats.h"
#include "kernel/function.h"
#include "kernel/game_build.h"
#include "kernel/game_modes.h"

namespace
{
    constexpr dao::kernel::GameAddress kGame{ 0x83211BB0, 0x832E20E8 };

    int32_t CurrentMode(uint8_t* base, uint32_t controller)
    {
        using namespace dao::kernel;
        const uint32_t current = PPC_LOAD_U32(controller + kCurrentModeOffset);
        return current ? int32_t(PPC_LOAD_U32(current + kModeNumberOffset)) : -1;
    }

    // r3 is the controller.
    void ModeUpdateHook(PPCContext& ctx, uint8_t* base, PPCFunc* original)
    {
        const uint32_t controller = ctx.r3.u32;
        dao::ui::UpdateCheats(base, CurrentMode(base, controller), PPC_LOAD_U32(kGame.Get()));
        original(ctx, base);
    }
}

GAME_HOOK(sub_82317138, tu6_sub_82348590, ModeUpdateHook)
