#include "engine/StartupSplash.h"

#include <cstdint>
#include <iostream>
#include <string>

#if defined(OPENYAMM_SWITCH)
#include <SDL3/SDL.h>
#endif

namespace OpenYAMM::Engine
{
#if defined(OPENYAMM_SWITCH)
namespace
{
// The same 640x360 logical surface as the content bootstrap and the language download: SDL's Switch driver presents a
// 1280x720 window, the logical size keeps the debug font at whole pixels, and the two screens end up visually identical.
constexpr int SplashWidth = 640;
constexpr int SplashHeight = 360;
constexpr float SplashMargin = 24.0f;
constexpr float SplashGlyphHeight = float(SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE);

// A redraw is a present, and a present on this console waits for the compositor. Work that reports progress per pack
// would otherwise pay that wait per pack; nothing on this screen changes faster than a person reads it.
constexpr uint64_t SplashRedrawIntervalMs = 40;

SDL_Window *gSplashWindow = nullptr;
SDL_Renderer *gSplashRenderer = nullptr;
bool gSplashDirty = false;
uint64_t gSplashLastRedraw = 0;
std::string gSplashTitle;
std::string gSplashStatus;
std::string gSplashDetail;
float gSplashFraction = 0.0f;
bool gSplashHasProgress = false;

void drawText(SDL_Renderer *pRenderer, float x, float y, float scale, const std::string &text)
{
    SDL_SetRenderScale(pRenderer, scale, scale);
    SDL_RenderDebugText(pRenderer, x / scale, y / scale, text.c_str());
    SDL_SetRenderScale(pRenderer, 1.0f, 1.0f);
}

void drawSplash(SDL_Renderer *pRenderer)
{
    SDL_SetRenderDrawColor(pRenderer, 10, 10, 13, 255);
    SDL_RenderClear(pRenderer);

    SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
    drawText(pRenderer, SplashMargin, SplashMargin, 2.0f, gSplashTitle);

    SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
    drawText(pRenderer, SplashMargin, SplashMargin + 40.0f, 1.0f, gSplashStatus);

    if (gSplashHasProgress)
    {
        const SDL_FRect frame = {SplashMargin, 200.0f, float(SplashWidth) - 2.0f * SplashMargin, 18.0f};
        const float fraction = gSplashFraction < 0.0f ? 0.0f : (gSplashFraction > 1.0f ? 1.0f : gSplashFraction);
        const SDL_FRect bar = {frame.x + 2.0f, frame.y + 2.0f, (frame.w - 4.0f) * fraction, frame.h - 4.0f};

        SDL_SetRenderDrawColor(pRenderer, 120, 98, 58, 255);
        SDL_RenderRect(pRenderer, &frame);
        SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
        SDL_RenderFillRect(pRenderer, &bar);

        if (!gSplashDetail.empty())
        {
            SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
            drawText(pRenderer, SplashMargin, 228.0f, 1.0f, gSplashDetail);
        }
    }

    SDL_SetRenderDrawColor(pRenderer, 170, 166, 158, 255);
    drawText(pRenderer, SplashMargin, float(SplashHeight) - SplashMargin - SplashGlyphHeight, 1.0f,
             "Please keep the console on.");

    SDL_RenderPresent(pRenderer);
}

bool ensureWindow()
{
    if (gSplashRenderer != nullptr)
    {
        return true;
    }

    // SDL's Switch driver refuses to create a window until it has loaded EGL, and it only loads it for windows that ask
    // for OpenGL - which this one does not, because it draws through SDL's renderer.
    if (SDL_GetCurrentVideoDriver() == nullptr)
    {
        std::cerr << "[splash] no video driver yet; the splash waits for SDL_Init\n";
        return false;
    }

    if (!SDL_GL_LoadLibrary(nullptr))
    {
        std::cerr << "[splash] SDL_GL_LoadLibrary failed: " << SDL_GetError() << '\n';
    }

    gSplashWindow = SDL_CreateWindow("OpenYAMM", SplashWidth * 2, SplashHeight * 2, 0);

    if (gSplashWindow == nullptr)
    {
        std::cerr << "[splash] SDL_CreateWindow failed: " << SDL_GetError() << '\n';
        return false;
    }

    gSplashRenderer = SDL_CreateRenderer(gSplashWindow, "opengles2");

    if (gSplashRenderer == nullptr)
    {
        std::cerr << "[splash] the opengles2 renderer failed (" << SDL_GetError() << "); trying the default one\n";
        gSplashRenderer = SDL_CreateRenderer(gSplashWindow, nullptr);
    }

    if (gSplashRenderer == nullptr)
    {
        std::cerr << "[splash] no renderer available: " << SDL_GetError() << '\n';
        SDL_DestroyWindow(gSplashWindow);
        gSplashWindow = nullptr;
        return false;
    }

    SDL_SetRenderLogicalPresentation(gSplashRenderer, SplashWidth, SplashHeight, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    std::cout << "[splash] window ready, from here the console is never black\n";
    std::cout.flush();
    return true;
}
}
#endif

void StartupSplash::begin(const char *pTitle, const char *pStatusText)
{
#if defined(OPENYAMM_SWITCH)
    if (!ensureWindow())
    {
        return;
    }

    gSplashTitle = pTitle != nullptr ? pTitle : "OpenYAMM";
    gSplashStatus = pStatusText != nullptr ? pStatusText : "";
    gSplashDetail.clear();
    gSplashHasProgress = false;
    gSplashDirty = true;
    gSplashLastRedraw = 0;

    // Without this the screen would be black until the first caller happened to report something, and the first few
    // callers are exactly the ones that cannot say anything yet.
    drawSplash(gSplashRenderer);
    gSplashLastRedraw = SDL_GetTicks();
    gSplashDirty = false;
#else
    static_cast<void>(pTitle);
    static_cast<void>(pStatusText);
#endif
}

void StartupSplash::status(const char *pStatusText)
{
#if defined(OPENYAMM_SWITCH)
    if (gSplashRenderer == nullptr)
    {
        return;
    }

    gSplashStatus = pStatusText != nullptr ? pStatusText : "";
    gSplashDirty = true;
#else
    static_cast<void>(pStatusText);
#endif
}

void StartupSplash::progress(float fraction, const char *pDetailText)
{
#if defined(OPENYAMM_SWITCH)
    if (gSplashRenderer == nullptr)
    {
        return;
    }

    gSplashFraction = fraction;
    gSplashHasProgress = true;

    if (pDetailText != nullptr)
    {
        gSplashDetail = pDetailText;
    }

    gSplashDirty = true;
#else
    static_cast<void>(fraction);
    static_cast<void>(pDetailText);
#endif
}

void StartupSplash::pump()
{
#if defined(OPENYAMM_SWITCH)
    if (gSplashRenderer == nullptr || !gSplashDirty)
    {
        return;
    }

    const uint64_t now = SDL_GetTicks();

    if (gSplashLastRedraw != 0 && now - gSplashLastRedraw < SplashRedrawIntervalMs)
    {
        return;
    }

    // Nothing that draws into the splash handles events, and a button pressed during a load should reach the game
    // rather than be eaten here, so events are left in the queue.
    drawSplash(gSplashRenderer);
    gSplashLastRedraw = now;
    gSplashDirty = false;
#endif
}

void StartupSplash::idle()
{
#if defined(OPENYAMM_SWITCH)
    if (gSplashRenderer == nullptr)
    {
        return;
    }

    // The caller is inside a long call; a redraw it did not ask for keeps the window from being composited away, and
    // the interval keeps the price at one present per 40 ms at worst.
    if (gSplashLastRedraw == 0 || SDL_GetTicks() - gSplashLastRedraw >= SplashRedrawIntervalMs)
    {
        drawSplash(gSplashRenderer);
        gSplashLastRedraw = SDL_GetTicks();
        gSplashDirty = false;
    }
#endif
}

void StartupSplash::end()
{
#if defined(OPENYAMM_SWITCH)
    if (gSplashRenderer != nullptr)
    {
        drawSplash(gSplashRenderer);
    }

    // The surface has to be gone before the engine's window asks for the console's one surface, or bgfx's EGL context
    // creation fails with "Failed to create surface".
    if (gSplashRenderer != nullptr)
    {
        SDL_DestroyRenderer(gSplashRenderer);
        gSplashRenderer = nullptr;
    }

    if (gSplashWindow != nullptr)
    {
        SDL_DestroyWindow(gSplashWindow);
        gSplashWindow = nullptr;
    }

    gSplashDirty = false;
    gSplashHasProgress = false;
#endif
}

bool StartupSplash::isActive()
{
#if defined(OPENYAMM_SWITCH)
    return gSplashRenderer != nullptr;
#else
    return false;
#endif
}
}
