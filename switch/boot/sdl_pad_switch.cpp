// The gamepad half of boot/shim/SDL3/SDL.h over libnx's pad: player 1 or the handheld
// controls, read on input.cpp's thread each time it polls (every 4 ms). Face buttons by
// position (the Switch's B is the Xbox A), ZL/ZR as full triggers. Setup and mapping follow
// rexglue-sdk-nx's src/input/switch/switch_input_driver.cpp (BSD-3-Clause, Copyright (c) 2026
// Tom Clay): hidInitialize before the first padUpdate (else 2345-0008), the standard styles.
#include <switch.h>

#include "SDL3/SDL.h"

namespace
{
    PadState g_pad;
    HidVibrationDeviceHandle g_vibration[2];
    bool g_vibrationReady = false;
    bool g_ready = false;
    bool g_announced = false;
    SDL_Gamepad* const kPad = reinterpret_cast<SDL_Gamepad*>(&g_pad);

    int16_t Axis(s32 value)
    {
        return int16_t(value < -32767 ? -32767 : value > 32767 ? 32767 : value);
    }
}

bool SDL_Init(uint32_t)
{
    if (R_FAILED(hidInitialize()))
        return false;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitialize(&g_pad, HidNpadIdType_No1, HidNpadIdType_Handheld);
    g_vibrationReady = R_SUCCEEDED(hidInitializeVibrationDevices(g_vibration, 2, HidNpadIdType_Handheld,
        HidNpadStyleTag_NpadHandheld));
    hidPermitVibration(true);
    g_ready = true;
    return true;
}

// Reads the pad; the first call reports it as connected.
bool SDL_PollEvent(SDL_Event* event)
{
    if (!g_ready)
        return false;
    if (!g_announced)
    {
        g_announced = true;
        event->type = SDL_EVENT_GAMEPAD_ADDED;
        event->gdevice.which = 1;
        return true;
    }
    padUpdate(&g_pad);
    return false;
}

SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID)
{
    return g_ready ? kPad : nullptr;
}

bool SDL_GetGamepadButton(SDL_Gamepad*, SDL_GamepadButton button)
{
    const u64 held = padGetButtons(&g_pad);
    switch (button)
    {
    // By position, as the game's prompts are drawn (Switch B is where Xbox A is; the art is relabeled to match).
    case SDL_GAMEPAD_BUTTON_SOUTH: return held & HidNpadButton_B;
    case SDL_GAMEPAD_BUTTON_EAST: return held & HidNpadButton_A;
    case SDL_GAMEPAD_BUTTON_WEST: return held & HidNpadButton_Y;
    case SDL_GAMEPAD_BUTTON_NORTH: return held & HidNpadButton_X;
    case SDL_GAMEPAD_BUTTON_BACK: return held & HidNpadButton_Minus;
    case SDL_GAMEPAD_BUTTON_START: return held & HidNpadButton_Plus;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return held & HidNpadButton_StickL;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return held & HidNpadButton_StickR;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return held & HidNpadButton_L;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return held & HidNpadButton_R;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return held & HidNpadButton_Up;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return held & HidNpadButton_Down;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return held & HidNpadButton_Left;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return held & HidNpadButton_Right;
    default: return false;
    }
}

// SDL's convention: sticks with +Y down, triggers 0..32767.
int16_t SDL_GetGamepadAxis(SDL_Gamepad*, SDL_GamepadAxis axis)
{
    switch (axis)
    {
    case SDL_GAMEPAD_AXIS_LEFTX: return Axis(padGetStickPos(&g_pad, 0).x);
    case SDL_GAMEPAD_AXIS_LEFTY: return Axis(-padGetStickPos(&g_pad, 0).y);
    case SDL_GAMEPAD_AXIS_RIGHTX: return Axis(padGetStickPos(&g_pad, 1).x);
    case SDL_GAMEPAD_AXIS_RIGHTY: return Axis(-padGetStickPos(&g_pad, 1).y);
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return (padGetButtons(&g_pad) & HidNpadButton_ZL) ? 32767 : 0;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return (padGetButtons(&g_pad) & HidNpadButton_ZR) ? 32767 : 0;
    }
    return 0;
}

// The handheld's two motors (an attached pad's rumble is not wired up yet).
bool SDL_RumbleGamepad(SDL_Gamepad*, uint16_t low, uint16_t high, uint32_t)
{
    if (!g_vibrationReady)
        return false;
    HidVibrationValue values[2];
    for (int i = 0; i < 2; i++)
    {
        const float amplitude = (i == 0 ? low : high) / 65535.0f;
        values[i] = { amplitude, 160.0f, amplitude, 320.0f };
    }
    return R_SUCCEEDED(hidSendVibrationValues(g_vibration, values, 2));
}
