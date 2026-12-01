#pragma once

#if defined(OPENYAMM_SWITCH)

#include <switch.h>

#include <cstring>
#include <optional>
#include <string>

namespace OpenYAMM::Engine
{
// Asks the console for its own keyboard and returns what the player typed, or nothing when they cancelled.
//
// SDL's Switch backend opens the keyboard by turning its text-input state on, and that state is also the switch that
// stops it polling the pad, the touch panel and a physical keyboard (SDL_switchvideo.c pumps them only while text
// input is inactive, and SDL_sysjoystick skips the pad for the same reason). The state is cleared from the keyboard's
// own callbacks, which do not run when the rest of the app has moved on: the first prompt worked, and after it closed
// no button and no touch was ever read again.
//
// This calls libnx directly, so that state is never entered. Blocking on purpose: the system keyboard is a separate
// applet that covers the screen, and a frame drawn behind it would not be seen. The caller gets the text in one piece
// and feeds it to the game the way a SDL text event would have.
inline std::optional<std::string> showSwitchSoftwareKeyboard(const char *pGuideText, size_t maximumLength)
{
    SwkbdConfig keyboard;

    if (R_FAILED(swkbdCreate(&keyboard, 0)))
    {
        return std::nullopt;
    }

    swkbdConfigMakePresetDefault(&keyboard);
    swkbdConfigSetType(&keyboard, SwkbdType_Normal);
    swkbdConfigSetStringLenMax(&keyboard, static_cast<u32>(maximumLength));

    if (pGuideText != nullptr)
    {
        swkbdConfigSetGuideText(&keyboard, pGuideText);
    }

    std::string text(maximumLength + 1, '\0');
    const Result result = swkbdShow(&keyboard, text.data(), text.size());
    swkbdClose(&keyboard);

    if (R_FAILED(result))
    {
        return std::nullopt;
    }

    text.resize(std::strlen(text.c_str()));
    return text;
}
} // namespace OpenYAMM::Engine

#endif
