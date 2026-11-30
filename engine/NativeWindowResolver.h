#pragma once

struct SDL_Window;

namespace OpenYAMM::Engine
{
// bgfx reads the native window out of bgfx::PlatformData, and for most platforms SDL publishes it as a window
// property. A platform that does not - the Switch, whose handle lives behind libnx - names it here before the first
// BgfxContext::initialize(). A non-null window ends the search, so the property probing never runs.
//
// Deliberately declared without a bgfx type: the entry point that knows the platform handle must not pull in bgfx
// headers, because the executable target does not carry bgfx's include directories the way the engine target does.
struct NativeWindowHandle
{
    void *display = nullptr; // null asks EGL for EGL_DEFAULT_DISPLAY
    void *window = nullptr;
};

using NativeWindowResolver = NativeWindowHandle (*)(SDL_Window *pWindow);

void setNativeWindowResolver(NativeWindowResolver resolver);
}
