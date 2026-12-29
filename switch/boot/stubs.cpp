// From daodroid (MIT, Copyright (c) 2026 udarmolota), android/runtime/stubs.cpp at a57f6ff;
// "Headless Android" read "headless Switch" below.
// Headless Android build: what the runtime needs from the parts that are not built
// here, as no-ops. The game window's UI (ui/), SDL3 input (input/input.cpp) and SDL3
// audio output (apu/audio_output.cpp; audio_output_switch.cpp here) are stubbed until phase 5 brings SDL3. The GPU
// is Xenia's Vulkan backend (xenia_host_vulkan.cpp), or the runtime's null command
// processor with DAO_GPU=null.
#include "stdafx.h"

#include <switch.h>

#include "input/input.h"
#include "settings.h"
#include "ui/cheats.h"
#include "ui/keyboard.h"
#include "ui/menu_movies.h"
#include "ui/notice.h"
#include "ui/photo_mode.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// ------------------------------------------------------------------ UI

namespace dao::ui
{
    namespace
    {
        std::atomic<bool> s_keyboardActive{ false };
        std::mutex s_keyboardMutex;

        std::string Utf16ToUtf8(std::u16string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (size_t i = 0; i < text.size(); ++i)
            {
                uint32_t cp = text[i];
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < text.size() &&
                    text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF)
                {
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (uint32_t(text[++i]) - 0xDC00u);
                }
                else if (cp >= 0xD800 && cp <= 0xDFFF)
                {
                    cp = 0xFFFDu;
                }
                if (cp < 0x80)
                    out.push_back(char(cp));
                else if (cp < 0x800)
                {
                    out.push_back(char(0xC0 | (cp >> 6)));
                    out.push_back(char(0x80 | (cp & 0x3F)));
                }
                else if (cp < 0x10000)
                {
                    out.push_back(char(0xE0 | (cp >> 12)));
                    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(char(0x80 | (cp & 0x3F)));
                }
                else
                {
                    out.push_back(char(0xF0 | (cp >> 18)));
                    out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(char(0x80 | (cp & 0x3F)));
                }
            }
            return out;
        }

        std::u16string Utf8ToUtf16(std::string_view text)
        {
            std::u16string out;
            out.reserve(text.size());
            for (size_t i = 0; i < text.size();)
            {
                const uint8_t b = uint8_t(text[i]);
                uint32_t cp = 0xFFFDu;
                size_t n = 1;
                if (b < 0x80)
                {
                    cp = b;
                    n = 1;
                }
                else if ((b & 0xE0) == 0xC0 && i + 1 < text.size())
                {
                    cp = ((b & 0x1Fu) << 6) | (uint8_t(text[i + 1]) & 0x3Fu);
                    n = 2;
                }
                else if ((b & 0xF0) == 0xE0 && i + 2 < text.size())
                {
                    cp = ((b & 0x0Fu) << 12) | ((uint8_t(text[i + 1]) & 0x3Fu) << 6) | (uint8_t(text[i + 2]) & 0x3Fu);
                    n = 3;
                }
                else if ((b & 0xF8) == 0xF0 && i + 3 < text.size())
                {
                    cp = ((b & 0x07u) << 18) | ((uint8_t(text[i + 1]) & 0x3Fu) << 12) |
                         ((uint8_t(text[i + 2]) & 0x3Fu) << 6) | (uint8_t(text[i + 3]) & 0x3Fu);
                    n = 4;
                }
                i += n;
                if (cp <= 0xFFFFu)
                    out.push_back(char16_t(cp));
                else if (cp <= 0x10FFFFu)
                {
                    cp -= 0x10000u;
                    out.push_back(char16_t(0xD800u + (cp >> 10)));
                    out.push_back(char16_t(0xDC00u + (cp & 0x3FFu)));
                }
            }
            return out;
        }
    }

    // The START menu's movie (Photo Mode and Cheats rows; their actions are no-ops here),
    // as photo_mode.cpp installs it on Windows.
    void InitializePhotoMode() { InstallPauseMenuMovie(); }
    void TogglePhotoMode() {}
    bool KeyboardHoldsInput() { return s_keyboardActive.load(std::memory_order_acquire); }
    uint16_t PhotoModeFilterButtons(uint16_t buttons) { return buttons; }
    void ShowNotice(std::string text) { LOGW("Notice: {}", text); }

    // Cheats (ui/cheats.cpp) run without their overlay: scripts asked for through
    // DAO_INPUT_LIVE ("SCRIPT <name> [value]", cheats::RunWithoutMenu).
    namespace cheats
    {
        void ShowOverlay() {}
        void CloseOverlay() {}
    }

    // Horizon native software keyboard (swkbd) for character naming / text entry.
    // Scripted runs keep the default text so automated tests don't block on UI input.
    std::optional<std::u16string> RunKeyboard(const KeyboardRequest& request)
    {
        if (std::getenv("DAO_INPUT_SCRIPT") || std::getenv("DAO_HEADLESS_KEYBOARD"))
        {
            LOGI("Keyboard: scripted/headless mode, answering with the default text");
            return request.text;
        }

        std::lock_guard lock(s_keyboardMutex);
        struct ActiveGuard
        {
            ActiveGuard() { s_keyboardActive.store(true, std::memory_order_release); }
            ~ActiveGuard() { s_keyboardActive.store(false, std::memory_order_release); }
        } guard;

        auto cfg = std::make_unique<SwkbdConfig>();
        const Result createRc = swkbdCreate(cfg.get(), 0);
        if (R_FAILED(createRc))
        {
            LOGW("Keyboard: swkbdCreate failed ({:#x}), falling back to default text", createRc);
            return request.text;
        }

        swkbdConfigMakePresetDefault(cfg.get());
        swkbdConfigSetBlurBackground(cfg.get(), 1);
        swkbdConfigSetInitialCursorPos(cfg.get(), 1);

        const uint32_t maxLen = std::clamp<uint32_t>(request.maxLength ? request.maxLength : 32u, 1u, 500u);
        swkbdConfigSetStringLenMax(cfg.get(), maxLen);

        const std::string titleUtf8 = Utf16ToUtf8(request.title);
        const std::string descUtf8 = Utf16ToUtf8(request.description);
        const std::string initUtf8 = Utf16ToUtf8(request.text);
        if (!titleUtf8.empty())
            swkbdConfigSetHeaderText(cfg.get(), titleUtf8.c_str());
        if (!descUtf8.empty())
            swkbdConfigSetSubText(cfg.get(), descUtf8.c_str());
        if (!initUtf8.empty())
            swkbdConfigSetInitialText(cfg.get(), initUtf8.c_str());

        std::vector<char> outBuf(size_t(maxLen) * 4 + 1, '\0');
        const Result showRc = swkbdShow(cfg.get(), outBuf.data(), outBuf.size());
        swkbdClose(cfg.get());

        if (R_FAILED(showRc))
        {
            LOGI("Keyboard: cancelled ({:#x})", showRc);
            return std::nullopt;
        }

        std::u16string result = Utf8ToUtf16(outBuf.data());
        if (result.size() > maxLen)
            result.resize(maxLen);
        return result;
    }
}

// (Input is the real input/input.cpp over shim/SDL3/SDL.h: no gamepad, but DAO_INPUT_SCRIPT.)

// ------------------------------------------------------------------ launcher (none)

namespace dao
{
    // Settings' default update channel comes from the launcher's release list on Windows;
    // there is no updater here.
    UpdateChannel DefaultUpdateChannel() { return UpdateChannel{}; }
}

