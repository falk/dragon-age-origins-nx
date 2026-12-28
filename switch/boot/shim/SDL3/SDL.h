// From daodroid (MIT, Copyright (c) 2026 udarmolota), android/runtime/shim/SDL3/SDL.h at a57f6ff.
// Headless build: the slice of SDL3's API that input/input.cpp uses, with no SDL behind it.
// On Switch the gamepad functions read libnx's pad (switch/boot/sdl_pad_switch.cpp): one
// gamepad, player 1 or handheld, always connected. Scripted presses (DAO_INPUT_SCRIPT) still
// merge in.
#pragma once

#include <cstdint>
#include <cstdlib>

using SDL_JoystickID = uint32_t;
struct SDL_Gamepad;

enum SDL_GamepadButton
{
    SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
    SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_GUIDE, SDL_GAMEPAD_BUTTON_START,
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK,
    SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
    SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
    SDL_GAMEPAD_BUTTON_TOUCHPAD,
};

enum SDL_GamepadAxis
{
    SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY,
    SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
};

constexpr uint32_t SDL_INIT_GAMEPAD = 0x2000;
constexpr uint32_t SDL_INIT_HAPTIC = 0x1000;
constexpr uint32_t SDL_EVENT_GAMEPAD_ADDED = 0x650;
constexpr uint32_t SDL_EVENT_GAMEPAD_REMOVED = 0x651;
#define SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS"

// As in SDL, each event struct starts with the type.
struct SDL_GamepadDeviceEvent { uint32_t type; SDL_JoystickID which; };
union SDL_Event
{
    uint32_t type;
    SDL_GamepadDeviceEvent gdevice;
};

// switch/boot/sdl_pad_switch.cpp (libnx's headers stay out of input.cpp).
bool SDL_Init(uint32_t flags);
bool SDL_PollEvent(SDL_Event* event);
SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID id);
bool SDL_GetGamepadButton(SDL_Gamepad* pad, SDL_GamepadButton button);
int16_t SDL_GetGamepadAxis(SDL_Gamepad* pad, SDL_GamepadAxis axis);
bool SDL_RumbleGamepad(SDL_Gamepad* pad, uint16_t low, uint16_t high, uint32_t milliseconds);

inline const char* SDL_GetError() { return "libnx HID unavailable"; }
inline bool SDL_SetHint(const char*, const char*) { return true; }
inline void SDL_CloseGamepad(SDL_Gamepad*) {}
inline SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad*) { return 1; }
inline SDL_JoystickID* SDL_GetGamepads(int* count) { if (count) *count = 0; return nullptr; }
inline void SDL_free(void* p) { free(p); }
inline const char* SDL_GetGamepadName(SDL_Gamepad*) { return "Switch pad"; }
inline int SDL_GetGamepadType(SDL_Gamepad*) { return 0; }
inline bool SDL_SetGamepadLED(SDL_Gamepad*, uint8_t, uint8_t, uint8_t) { return false; }
