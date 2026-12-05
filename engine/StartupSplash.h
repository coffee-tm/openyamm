#pragma once

#include <cstddef>

namespace OpenYAMM::Engine
{
// The console shows nothing until the application draws, so every millisecond between NRO launch and the engine's
// first frame is a black screen with no way to tell "starting" from "hung". This is a window that exists before any
// asset is mounted: it is created right after SDL_Init, drawn with SDL's own renderer (no shaders, no game data, no
// fonts), and torn down just before the engine's own window takes the console's single EGL surface.
//
// It is the same surface the content bootstrap uses - same size, same palette, same 8x8 debug font - so a start that
// downloads content and a start that only mounts it look like one continuous screen.
//
// Everything here is a no-op away from the console: the desktops have a compositor that shows the window by itself,
// and a second window there would only flicker.
class StartupSplash
{
public:
    static void begin(const char *pTitle, const char *pStatus);
    static void status(const char *pStatus);
    static void progress(float fraction, const char *pDetail);
    static void pump();
    static void end();
    static bool isActive();

    // A long stretch of work that reports no progress of its own (a load, a scan) can keep the screen alive with this:
    // it draws at most every other frame's worth of time, so calling it in a tight loop costs almost nothing.
    static void idle();
};
}
