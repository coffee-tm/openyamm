#pragma once

#include <bgfx/bgfx.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;

namespace OpenYAMM::Engine
{
class BgfxContext
{
public:
    struct ScreenshotCapture
    {
        std::string token;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> bgraPixels;
    };

    BgfxContext();
    ~BgfxContext();

    BgfxContext(const BgfxContext &) = delete;
    BgfxContext &operator=(const BgfxContext &) = delete;

    bool initialize(SDL_Window *pWindow, int windowWidth, int windowHeight, bool verticalSync, uint8_t maxAnisotropy);
    void resize(SDL_Window *pWindow, int windowWidth, int windowHeight) const;
    void setVerticalSync(bool enabled)
    {
        m_verticalSync = enabled;
    }
    void setMaxAnisotropy(uint8_t level)
    {
        m_maxAnisotropy = level;
    }
    void shutdown();

    bool isInitialized() const;
    bgfx::RendererType::Enum getRendererType() const;
    static bool isBgfxInitialized();
    static std::optional<ScreenshotCapture> consumeScreenshot(const std::string &token);

    // Shader programs kept alive between map loads: a cached program outlives the view that draws with it, so every
    // owner releases it through releaseProgramHandle() instead of bgfx::destroy(). Handles registered with
    // retainProgramHandle() are left alone by releaseProgramHandle(); the cache callback registered here is invoked
    // from BgfxContext::shutdown() before bgfx tears the handles down, so a re-initialised context starts empty.
    static void retainProgramHandle(bgfx::ProgramHandle handle);
    static bool releaseProgramHandle(bgfx::ProgramHandle handle);
    static void setRetainedProgramReleaseHook(void (*hook)());
    // The same lifetime for game-owned textures kept across map loads (see ModelRenderer's retained textures): the
    // hook runs before bgfx::shutdown() and must forget its handles without touching the context being torn down.
    static void setRetainedTextureReleaseHook(void (*hook)());

private:
    class Callback;

    static bgfx::PlatformData resolvePlatformData(SDL_Window *pWindow);

    bool m_isInitialized;
    bool m_verticalSync;
    uint8_t m_maxAnisotropy;
    bgfx::RendererType::Enum m_rendererType;
    std::unique_ptr<Callback> m_pCallback;
#if defined(__APPLE__)
    void *m_pMetalView = nullptr;
#endif
};

#if defined(OPENYAMM_SWITCH)
// bgfx runs every GL call on its own renderer thread, so a create that runs out of memory fails after the call site
// has already returned. That rules out checking the handle right there - it reads as valid either way - so what is
// kept here is the count of GL calls that failed: enough for a per-frame line, and enough to say whether a frame that
// lost a model lost it to memory. Both read zero when bgfx's GL check is compiled out.
uint64_t glErrorCount();
unsigned int lastGlErrorCode();
void reportGlErrors(const char *pContext);
#endif
}
