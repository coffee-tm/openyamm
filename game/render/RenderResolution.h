#pragma once

#include <algorithm>
#include <cmath>

namespace OpenYAMM::Game
{
// The pixel size of the 3D world's render targets for a window and GameSettings::renderScale.
//
// One helper so the settings screen, the world renderers and CinematicGrading agree on the same numbers: a target
// whose size differs between them would draw the world into part of the frame or sample the wrong texels. 1.0 (and
// anything above 0.999) keeps the window's own size, so the native 1280x720 path is exactly what it was before.
struct RenderResolution
{
    int width = 0;
    int height = 0;
};

inline RenderResolution computeRenderResolution(int windowWidth, int windowHeight, float renderScale)
{
    const int width = std::max(windowWidth, 1);
    const int height = std::max(windowHeight, 1);

    if (!std::isfinite(renderScale) || renderScale >= 0.999f)
    {
        return {width, height};
    }

    const float scale = std::clamp(renderScale, 0.25f, 1.0f);
    const auto scaled = [scale](int size)
    {
        int value = static_cast<int>(std::lround(static_cast<float>(size) * scale));
        value = std::max(2, value);
        // Even sizes keep the half-resolution chains (AO, bloom, reflections) on whole texels.
        return value & ~1;
    };
    return {std::min(width, scaled(width)), std::min(height, scaled(height))};
}

// The world target the current frame draws into, set by GameApplication before any world pass. The world renderers
// size their view rectangle and pixel-space shader parameters (pixel-sized sky projections, sprite outlines, health
// bars) to it, while pointer, HUD and picking coordinates stay in the window's pixels. Unset (0) falls back to the
// window, which is the native path.
inline RenderResolution &activeWorldRenderResolutionStorage()
{
    static RenderResolution value = {};
    return value;
}

inline void setActiveWorldRenderResolution(int width, int height)
{
    activeWorldRenderResolutionStorage() = {width, height};
}

inline RenderResolution activeWorldRenderResolution(int windowWidth, int windowHeight)
{
    const int width = std::max(windowWidth, 1);
    const int height = std::max(windowHeight, 1);
    const RenderResolution value = activeWorldRenderResolutionStorage();

    if (value.width <= 0 || value.height <= 0)
    {
        return {width, height};
    }

    return {std::min(value.width, width), std::min(value.height, height)};
}
} // namespace OpenYAMM::Game
