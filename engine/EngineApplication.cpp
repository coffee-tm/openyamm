#include "engine/BgfxContext.h"
#include "engine/Diagnostics.h"
#include "engine/EngineApplication.h"
#include "engine/ImageAssetLoader.h"
#include "engine/MainThreadWatchdog.h"
#include "engine/SaveTrace.h"
#include "engine/StartupSplash.h"
#include "engine/SwitchMemoryProbe.h"
#include "engine/SwitchSoftwareKeyboard.h"
#include "engine/SwitchTrace.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace OpenYAMM::Engine
{
namespace
{
constexpr int MinimumWindowAspectWidth = 4;
constexpr int MinimumWindowAspectHeight = 3;

int64_t framePercentileMicroseconds(std::vector<uint64_t> &values, size_t percentile)
{
    if (values.empty())
    {
        return -1;
    }
    const size_t index = (values.size() - 1) * percentile / 100;
    std::nth_element(values.begin(), values.begin() + index, values.end());
    return int64_t(values[index] / 1000);
}

#if defined(__ANDROID__)
constexpr Sint64 AndroidInputTypeClassText = 0x00000001;
constexpr Sint64 AndroidInputTypeTextVariationVisiblePassword = 0x00000090;
constexpr Sint64 AndroidInputTypeTextFlagNoSuggestions = 0x00080000;

#endif

#if defined(OPENYAMM_SWITCH)
// Long enough for a save name or an answer, short enough to stay inside the keyboard's own limit.
constexpr size_t SwitchKeyboardMaximumLength = 64;
#endif

#if !defined(OPENYAMM_SWITCH)
bool startManagedTextInput(SDL_Window *pWindow)
{
#if defined(__ANDROID__) || defined(OPENYAMM_IOS)
    SDL_PropertiesID properties = SDL_CreateProperties();

    if (properties == 0)
    {
        return SDL_StartTextInput(pWindow);
    }

#if defined(__ANDROID__)
    const Sint64 inputType =
        AndroidInputTypeClassText
        | AndroidInputTypeTextVariationVisiblePassword
        | AndroidInputTypeTextFlagNoSuggestions;

    SDL_SetNumberProperty(properties, SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER, inputType);
#else
    // Answers and names are typed as entered, without automatic capitals.
    SDL_SetNumberProperty(properties, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, SDL_CAPITALIZE_NONE);
#endif
    SDL_SetBooleanProperty(properties, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false);
    SDL_SetBooleanProperty(properties, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN, false);

    const bool started = SDL_StartTextInputWithProperties(pWindow, properties);
    SDL_DestroyProperties(properties);
    return started;
#else
    return SDL_StartTextInput(pWindow);
#endif
}
#endif // !OPENYAMM_SWITCH

uint64_t averageNanoseconds(uint64_t totalNanoseconds, uint64_t count)
{
    return count != 0 ? totalNanoseconds / count : 0;
}

uint64_t nanosecondsToMicroseconds(uint64_t nanoseconds)
{
    return nanoseconds / 1000ULL;
}

class SdlSubsystemGuard
{
public:
    explicit SdlSubsystemGuard(bool isInitialized)
        : m_isInitialized(isInitialized)
    {
    }

    SdlSubsystemGuard(const SdlSubsystemGuard &) = delete;
    SdlSubsystemGuard &operator=(const SdlSubsystemGuard &) = delete;

    ~SdlSubsystemGuard()
    {
        if (m_isInitialized)
        {
            SDL_Quit();
        }
    }

private:
    bool m_isInitialized;
};

class SdlForegroundWatch
{
public:
    SdlForegroundWatch() = default;
    SdlForegroundWatch(const SdlForegroundWatch &) = delete;
    SdlForegroundWatch &operator=(const SdlForegroundWatch &) = delete;

    ~SdlForegroundWatch()
    {
        SDL_RemoveEventWatch(onEvent, this);
    }

    bool initialize()
    {
        return SDL_AddEventWatch(onEvent, this);
    }

    bool consumeForegroundTransition()
    {
        return m_enteredForeground.exchange(false);
    }

private:
    static bool SDLCALL onEvent(void *pUserData, SDL_Event *pEvent)
    {
        if (pEvent->type == SDL_EVENT_DID_ENTER_FOREGROUND)
        {
            SdlForegroundWatch *pWatch = static_cast<SdlForegroundWatch *>(pUserData);
            pWatch->m_enteredForeground.store(true);
        }

        return true;
    }

    // SDL lifecycle events bypass the queue and watchers may run on another thread.
    // Only signal here; the application thread owns the bgfx reset.
    std::atomic<bool> m_enteredForeground = false;
};

struct SdlWindowDeleter
{
    void operator()(SDL_Window *pWindow) const
    {
        if (pWindow != nullptr)
        {
            SDL_DestroyWindow(pWindow);
        }
    }
};

void enforceMinimumWindowAspect(SDL_Window *pWindow)
{
    if (pWindow == nullptr)
    {
        return;
    }

    int windowWidth = 0;
    int windowHeight = 0;
    SDL_GetWindowSize(pWindow, &windowWidth, &windowHeight);

    if (windowWidth <= 0 || windowHeight <= 0)
    {
        return;
    }

    if (windowWidth * MinimumWindowAspectHeight >= windowHeight * MinimumWindowAspectWidth)
    {
        return;
    }

    const int correctedWidth =
        (windowHeight * MinimumWindowAspectWidth + MinimumWindowAspectHeight - 1) / MinimumWindowAspectHeight;

    if (correctedWidth != windowWidth)
    {
        SDL_SetWindowSize(pWindow, correctedWidth, windowHeight);
    }
}

// Agent test runs set OPENYAMM_START_MINIMIZED=1 so the window renders without covering the desktop.
bool startMinimizedRequested()
{
#if defined(__ANDROID__)
    return false;
#else
    const char *pValue = std::getenv("OPENYAMM_START_MINIMIZED");
    return pValue != nullptr && std::string_view(pValue) != "0" && std::string_view(pValue) != "false";
#endif
}

uint64_t initialWindowFlagsForMode(WindowMode mode)
{
    uint64_t flags = 0;

    if (mode == WindowMode::Windowed)
    {
        flags |= SDL_WINDOW_RESIZABLE;
    }

#if defined(OPENYAMM_IOS)
    // Render in device pixels, as on Android. In UIKit points an iPhone screen is only about 400 high, too small for
    // the 480-unit HUD canvases and their bitmap fonts.
    flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
#endif

    return flags;
}

SDL_Window *createApplicationWindow(const ApplicationConfig &config)
{
    uint64_t flags = initialWindowFlagsForMode(config.windowMode);

    if (startMinimizedRequested())
    {
        flags |= SDL_WINDOW_MINIMIZED;
    }

#if defined(__ANDROID__)
    const SDL_PropertiesID properties = SDL_CreateProperties();

    if (properties == 0)
    {
        return nullptr;
    }

    SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, config.appName.c_str());
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, config.windowWidth);
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, config.windowHeight);
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, static_cast<Sint64>(flags));
    SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN, true);

    SDL_Window *pWindow = SDL_CreateWindowWithProperties(properties);
    SDL_DestroyProperties(properties);
    return pWindow;
#else
    return SDL_CreateWindow(
        config.appName.c_str(),
        config.windowWidth,
        config.windowHeight,
        flags);
#endif
}

// Exclusive fullscreen accepts only a mode the display lists, so a saved size picks the display's closest mode.
bool setExclusiveFullscreenMode(SDL_Window *pWindow, int width, int height)
{
    SDL_DisplayMode displayMode = {};

    return SDL_GetClosestFullscreenDisplayMode(
               SDL_GetDisplayForWindow(pWindow), width, height, 0.0f, true, &displayMode)
        && SDL_SetWindowFullscreenMode(pWindow, &displayMode);
}

bool applyWindowMode(SDL_Window *pWindow, const ApplicationConfig &config)
{
    if (pWindow == nullptr)
    {
        return false;
    }

    switch (config.windowMode)
    {
    case WindowMode::Windowed:
        return true;

    case WindowMode::WindowedFullscreen:
        if (!SDL_SetWindowBordered(pWindow, false))
        {
            std::cerr << "SDL_SetWindowBordered failed: " << SDL_GetError() << '\n';
            return false;
        }

        if (!SDL_SetWindowFullscreen(pWindow, true))
        {
            std::cerr << "SDL_SetWindowFullscreen failed: " << SDL_GetError() << '\n';
            return false;
        }

        return true;

    case WindowMode::Fullscreen:
    {
#if !defined(OPENYAMM_IOS)
        // iOS owns its display mode; a desktop resolution is not a valid UIKit mode.
        // A display without that mode (another monitor, Gamescope) starts at desktop resolution instead of quitting.
        if (!setExclusiveFullscreenMode(pWindow, config.windowWidth, config.windowHeight))
        {
            std::cerr << "No " << config.windowWidth << "x" << config.windowHeight
                      << " fullscreen mode (" << SDL_GetError() << "), using the desktop resolution\n";
        }
#endif

        if (!SDL_SetWindowFullscreen(pWindow, true))
        {
            std::cerr << "SDL_SetWindowFullscreen failed: " << SDL_GetError() << '\n';
            return false;
        }

        return true;
    }
    }

    return true;
}

const char *windowModeName(WindowMode mode)
{
    switch (mode)
    {
    case WindowMode::Windowed:
        return "windowed";

    case WindowMode::WindowedFullscreen:
        return "windowed_fullscreen";

    case WindowMode::Fullscreen:
        return "fullscreen";
    }

    return "windowed";
}

void invokeShutdownCallback(const EngineApplication::ShutdownCallback &shutdownCallback)
{
    if (shutdownCallback)
    {
        shutdownCallback();
    }
}
}

EngineApplication::EngineApplication(
    const ApplicationConfig &config,
    StartupCallback startupCallback,
    RenderSetupCallback renderSetupCallback,
    EventCallback eventCallback,
    RenderFrameCallback renderFrameCallback,
    ShutdownCallback shutdownCallback,
    TextInputActiveCallback textInputActiveCallback
)
    : m_config(config)
    , m_startupCallback(std::move(startupCallback))
    , m_renderSetupCallback(std::move(renderSetupCallback))
    , m_eventCallback(std::move(eventCallback))
    , m_renderFrameCallback(std::move(renderFrameCallback))
    , m_shutdownCallback(std::move(shutdownCallback))
    , m_textInputActiveCallback(std::move(textInputActiveCallback))
{
}

int EngineApplication::run() const
{
#if defined(OPENYAMM_SWITCH)
    // Unbuffered was chosen so a crash would not lose the line naming the stage it died in. On this console that
    // choice costs far more than the line is worth: one write per line is one filesystem transaction per line, and
    // the SD card charges tens of milliseconds for each. The loading breadcrumbs alone - a dozen lines a frame - were
    // adding about 0.6 s to every frame of a map load, which is the "one frame per second for a minute" a player sees
    // and reads as the port being slow.
    //
    // A block buffer folds a frame's lines into one transaction. The stage reports flush on their own (every two
    // seconds), so a crash still leaves the last report on the card and loses at most the frames since it.
    static char stdoutBuffer[8192];
    // The same size as stdout's, where it used to be 1 KB. A single diagnostics line on this port runs past a
    // kilobyte, and a buffer smaller than the line splits it into several write()s - with the streams' own lines,
    // which go to the same descriptor, landing between them. That is how a log came back with the beginning of one
    // line and the end of another. A block that holds a whole line is what keeps the two paths from interleaving
    // inside one (engine/LogFile.cpp explains the shared descriptor).
    static char stderrBuffer[8192];
    std::setvbuf(stdout, stdoutBuffer, _IOFBF, sizeof(stdoutBuffer));
    std::setvbuf(stderr, stderrBuffer, _IOFBF, sizeof(stderrBuffer));
#endif

    if (!validateConfiguration())
    {
        return 1;
    }

#if defined(__ANDROID__) || defined(OPENYAMM_IOS) || defined(OPENYAMM_SWITCH)
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD))
    {
        std::cerr << "SDL_Init with gamepad support failed: " << SDL_GetError() << ", retrying without it\n";

        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS))
        {
            std::cerr << "SDL_Init failed: " << SDL_GetError() << '\n';
            return 1;
        }
    }

#if defined(OPENYAMM_SWITCH)
    // A Switch title has no compositor and no system splash of its own: from the moment the NRO is launched until the
    // application presents a frame, the screen keeps whatever the menu left, which reads as black. Mounting the packs
    // and loading the tables happens before the engine's window exists, so all of that time - the whole start - used to
    // be a black screen with no way to tell "starting" from "hung". This window exists from here on, before a single
    // asset is opened, and is closed just before bgfx takes the console's one EGL surface (StartupSplash.h).
    StartupSplash::begin("OpenYAMM", "Starting up");

    // A Switch NWindow carries exactly one EGL surface and mesa refuses to create a second one on it ("Failed to
    // create surface." from bgfx's EGL context). SDL's driver takes that surface inside SWITCH_CreateWindow, before
    // the engine has a chance to ask, so opt out: bgfx creates the surface the game renders into. SDL's own GL path
    // still works for the windows that do not set this hint (the bootstrap progress window and this splash).
    SDL_SetHint("SDL_SWITCH_NX_DEFER_WINDOW_SURFACE", "1");

    // SDL's Switch video driver refuses to create a window until its EGL is loaded (SWITCH_CreateWindow checks
    // _this->egl_data), and SDL only loads it for SDL_WINDOW_OPENGL windows. The engine renders through bgfx and never
    // asks for a GL context, so the window's precondition has to be met here.
    if (!SDL_GL_LoadLibrary(nullptr))
    {
        std::cerr << "SDL_GL_LoadLibrary failed: " << SDL_GetError() << '\n';
        return 1;
    }
#endif

    // Every stage line carries the milliseconds since SDL_Init. "Three to forty seconds" is not a measurement, and the
    // candidates behind it - opening 213 archives, loading tables, rasterising font atlases - are each fixed by a
    // different change, so a single start has to say which one it was.
    const uint64_t startupBeginTicks = SDL_GetTicks();
    const auto elapsedMilliseconds = [startupBeginTicks]() { return SDL_GetTicks() - startupBeginTicks; };

    std::cout << "Stage: SDL video driver " << (SDL_GetCurrentVideoDriver() != nullptr ? SDL_GetCurrentVideoDriver() : "?")
              << " ms=" << elapsedMilliseconds() << '\n';
    std::cout.flush();

    const SdlSubsystemGuard sdlGuard(true);
    SdlForegroundWatch foregroundWatch;

    if (!foregroundWatch.initialize())
    {
        std::cerr << "SDL_AddEventWatch failed: " << SDL_GetError() << '\n';
        return 1;
    }

    AssetFileSystem assetFileSystem;

    StartupSplash::status("Opening the content archives");
    StartupSplash::pump();

    // Opening the archives is the longest silent stretch of the start, and the file system reports each one it opens.
    // What that report looks like is this side's business: AssetFileSystem is shared with the map studio, which has no
    // window (and would otherwise have to link a splash it never draws).
    assetFileSystem.setMountProgressCallback([](std::size_t opened, std::size_t total)
    {
        const std::string detail = "archive " + std::to_string(opened) + " / " + std::to_string(total);
        StartupSplash::progress(float(total > 0 ? double(opened) / double(total) : 0.0), detail.c_str());
        StartupSplash::pump();
    });

    if (!initializeAssetFileSystem(assetFileSystem))
    {
        StartupSplash::status("The content is unusable; see openyamm.log");
        StartupSplash::pump();
        return 1;
    }

    std::cout << "Stage: loading game data ms=" << elapsedMilliseconds() << '\n';
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    // Which applet the game is running in decides the ceiling: a library applet (hbmenu from the album) is given a
    // few hundred megabytes, a title-takeover launch several gigabytes. Same NRO, different budget.
    std::cout << "[mem] applet=" << SwitchProbe::appletKind() << '\n';
    SwitchProbe::reportStage("game data: begin");
#endif
    std::cout.flush();

    StartupSplash::status("Loading game data");
    StartupSplash::pump();

    if (m_startupCallback && !m_startupCallback(assetFileSystem))
    {
        return 1;
    }

    std::cout << "Stage: game data loaded ms=" << elapsedMilliseconds() << '\n';
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    SwitchProbe::reportStage("game data: done");
#endif
    std::cout.flush();

    std::cout << "Stage: creating window " << m_config.windowWidth << 'x' << m_config.windowHeight
              << " mode=" << static_cast<int>(m_config.windowMode) << " ms=" << elapsedMilliseconds() << '\n';
    std::cout.flush();

#if defined(OPENYAMM_SWITCH)
    // The engine's window is about to take the console's one EGL surface, so the splash has to let go of it first.
    StartupSplash::end();
#endif

    SDL_Window *pRawWindow = createApplicationWindow(m_config);

    if (pRawWindow == nullptr)
    {
        std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << '\n';
        invokeShutdownCallback(m_shutdownCallback);
        return 1;
    }

    std::unique_ptr<SDL_Window, SdlWindowDeleter> pWindow(pRawWindow);
#if !defined(__ANDROID__) && !defined(__APPLE__) && !defined(OPENYAMM_SWITCH)
    // Apple app bundles carry their own icon; a window icon would replace it in the Dock.
    const std::optional<std::vector<uint8_t>> iconBytes =
        assetFileSystem.readBinaryFile("engine/branding/app_icon.png");
    std::optional<ImagePixelsBgra> icon = iconBytes
        ? decodeImagePixelsBgra(*iconBytes, "engine/branding/app_icon.png") : std::nullopt;
    if (icon)
    {
        SDL_Surface *pIcon = SDL_CreateSurfaceFrom(
            icon->width, icon->height, SDL_PIXELFORMAT_BGRA32, icon->pixels.data(), icon->width * 4);
        if (pIcon != nullptr)
        {
            // Compositors that use the desktop app ID may not support window icons.
            SDL_SetWindowIcon(pWindow.get(), pIcon);
            SDL_DestroySurface(pIcon);
        }
    }
#endif
    if (!applyWindowMode(pWindow.get(), m_config))
    {
        invokeShutdownCallback(m_shutdownCallback);
        return 1;
    }

    if (m_config.windowMode == WindowMode::Windowed)
    {
        enforceMinimumWindowAspect(pWindow.get());
    }
    else if (startMinimizedRequested())
    {
        // Entering fullscreen can restore a window created minimized.
        SDL_MinimizeWindow(pWindow.get());
    }

    BgfxContext bgfxContext;
    int drawableWidth = 0;
    int drawableHeight = 0;
    SDL_GetWindowSizeInPixels(pWindow.get(), &drawableWidth, &drawableHeight);
    std::cout << "Stage: window created, drawable " << drawableWidth << 'x' << drawableHeight << '\n';
    std::cout.flush();

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
    std::cout << "[window] flags=0x" << std::hex << SDL_GetWindowFlags(pWindow.get()) << std::dec
              << " driver=" << SDL_GetCurrentVideoDriver()
              << " vsync_mode=" << static_cast<int>(m_config.verticalSync)
              << " touch_mouse=" << (SDL_GetHint(SDL_HINT_TOUCH_MOUSE_EVENTS) != nullptr
                      ? SDL_GetHint(SDL_HINT_TOUCH_MOUSE_EVENTS) : "unset")
              << std::endl;
#endif

    if (!bgfxContext.initialize(
            pWindow.get(), drawableWidth, drawableHeight, m_config.verticalSync, m_config.maxAnisotropy))
    {
        invokeShutdownCallback(m_shutdownCallback);
        return 1;
    }

#if defined(OPENYAMM_SWITCH)
    // The splash gave the console's surface up just before the window was created, and the first real frame is still a
    // font atlas away - the one stretch of the start that cannot be covered by a window, because there is only one
    // surface. A clear needs no shader, so a few frames in the splash's own background colour hand the screen over
    // without the black that made the start look like a hang.
    for (int clearFrame = 0; clearFrame < 3; ++clearFrame)
    {
        bgfx::setViewClear(0, BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH, 0x0a0a0dff, 1.0f, 0);
        bgfx::touch(0);
        bgfx::frame();
    }

    // The second half of the log's self-check: Mesa is live from here on, so this line takes the same
    // stdio path its diagnostics take, and it arrives after the descriptors were moved. A log whose first
    // lines hold both proofs is a log whose renderer output is not being lost. The value is read here,
    // after the session's settings decided it, because at log-open time it has not been set yet
    // (OpenYAMM-Switch-排障进展.md §39).
    {
        const char *const mesaDebug = std::getenv("MESA_DEBUG");
        std::fprintf(stderr, "[log] channel check: stdio after bgfx init MESA_DEBUG=%s\n",
            mesaDebug != nullptr ? mesaDebug : "unset");
        std::fflush(stderr);
    }
#endif

    if (m_renderSetupCallback && !m_renderSetupCallback())
    {
        invokeShutdownCallback(m_shutdownCallback);
        return 1;
    }

    std::cout << m_config.appName << '\n';
    std::cout << "Development assets: " << m_config.assetRoot << '\n';
    const AssetScaleProfile &assetScaleProfile = m_config.assetScaleProfile;
    std::cout << "Asset scale: default=" << assetScaleTierToString(m_config.assetScaleTier)
              << " texture=" << assetScaleTierToString(assetScaleProfile.textures)
              << " sky=" << assetScaleTierToString(assetScaleProfile.sky)
              << " decorations=" << assetScaleTierToString(assetScaleProfile.decorations)
              << " icons=" << assetScaleTierToString(assetScaleTierForCategory(assetScaleProfile, AssetScaleCategory::Icons))
              << '\n';
    std::cout << "Window mode: " << windowModeName(m_config.windowMode) << '\n';
    std::cout << "Window requested: " << m_config.windowWidth << "x" << m_config.windowHeight << '\n';
    std::cout << "Window drawable: " << drawableWidth << "x" << drawableHeight << '\n';
    m_pRunningWindow = pWindow.get();
    m_pRunningContext = &bgfxContext;
    std::cout << "VSync: " << (m_config.verticalSync ? "on" : "off") << '\n';
    std::cout << "Renderer: " << bgfx::getRendererName(bgfxContext.getRendererType()) << '\n';
    if (const bgfx::Caps *pCaps = bgfx::getCaps())
    {
        std::cout << "GPU: vendor=0x" << std::hex << pCaps->vendorId << " device=0x" << pCaps->deviceId << std::dec
                  << " SDL=" << SDL_GetCurrentVideoDriver() << '\n';
    }
    std::cout << "Mounted search paths:\n";

    const std::vector<std::string> searchPaths = assetFileSystem.getSearchPaths();

    for (const std::string &searchPath : searchPaths)
    {
        std::cout << "  " << searchPath << '\n';
    }

    const bool hasDataDirectory = assetFileSystem.exists("Data");
    std::cout << "Data directory available: " << (hasDataDirectory ? "yes" : "no") << '\n';
    std::cout << "Close the window to exit.\n";

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
    // Switch bring-up: the renderer comes up but the console shows nothing and ignores every input, so record the
    // loop, the buffer swap and the raw SDL events. If the log stops after "[swap] begin", the hang is inside
    // bgfx::frame(); if events_total stays at zero, SDL is not delivering anything at all.
    uint32_t switchTraceFrame = 0;
    uint64_t switchTraceEventCount = 0;
    uint64_t switchTraceGamepadButtonEvents = 0;
    uint64_t switchTraceGamepadAxisEvents = 0;
    uint64_t switchTraceJoystickButtonEvents = 0;
    uint64_t switchTraceFingerEvents = 0;
    uint64_t switchTraceKeyEvents = 0;
    uint64_t switchTraceMouseEvents = 0;

    uint32_t switchTraceSeenTypes[32] = {};
    int switchTraceSeenTypeCount = 0;

    std::cout << "[loop] render_callback=" << (m_renderFrameCallback ? "yes" : "no")
              << " undrawn_callback=" << (m_undrawnFrameCallback ? "yes" : "no")
              << " fixed_delta=" << m_fixedFrameSeconds
              << std::endl;

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    // The applet kind is the memory ceiling: hbmenu started from the album runs as a library applet and gets a few
    // hundred megabytes, a title takeover gets the console's several gigabytes.
    std::cout << "[mem] applet=" << SwitchProbe::appletKind() << std::endl;
#endif

    int switchTraceJoystickCount = 0;
    SDL_JoystickID *pSwitchTraceJoysticks = SDL_GetJoysticks(&switchTraceJoystickCount);
    int switchTraceTouchCount = 0;
    SDL_TouchID *pSwitchTraceTouches = SDL_GetTouchDevices(&switchTraceTouchCount);

    std::cout << "[input] joysticks=" << switchTraceJoystickCount
              << " touches=" << switchTraceTouchCount
              << std::endl;

    for (int joystickIndex = 0; joystickIndex < switchTraceJoystickCount; ++joystickIndex)
    {
        const SDL_JoystickID joystickId = pSwitchTraceJoysticks[joystickIndex];
        const char *pJoystickName = SDL_GetJoystickNameForID(joystickId);
        std::cout << "[input] joystick id=" << joystickId << ": "
                  << (pJoystickName != nullptr ? pJoystickName : "null") << std::endl;
    }

    SDL_free(pSwitchTraceJoysticks);
    SDL_free(pSwitchTraceTouches);
#endif

    bool isRunning = true;
    bool refreshRenderWindow = false;
    uint64_t lastFrameTickCount = SDL_GetTicksNS();
    // [logging] enabled=false switches every probe off, not just the file: the per-frame timers and the sampling the
    // [FramePerf]/[GpuFrameResources]/[FrameHitch] lines are built from are what cost a frame, so the ini switch
    // gates the collection here as well as the writes.
    const bool probesEnabled = diagnosticsEnabled();
    const bool logFps = probesEnabled && m_config.fpsTrace;
    const bool collectPerformanceDiagnostics = probesEnabled && m_config.performanceTrace;
    const bool logFrameHitches = probesEnabled && m_config.hitchTrace;
    const bool collectFrameTimings = collectPerformanceDiagnostics || logFrameHitches;
    const bool sampleFrames = logFps || collectPerformanceDiagnostics;
    const uint64_t hitchThresholdNanoseconds =
        static_cast<uint64_t>(std::max(0.1f, m_config.hitchThresholdMilliseconds) * 1000000.0f);
    float fpsSampleSeconds = 0.0f;
    uint32_t fpsSampleFrameCount = 0;
    uint64_t fpsSampleEventCount = 0;
    uint64_t fpsLoopNanoseconds = 0;
    uint64_t fpsEventNanoseconds = 0;
    uint64_t fpsWindowSizeNanoseconds = 0;
    uint64_t fpsRenderCallbackNanoseconds = 0;
    uint64_t fpsBgfxFrameNanoseconds = 0;
    std::vector<uint64_t> cpuFrameTimes;
    std::vector<uint64_t> gpuFrameTimes;
    int64_t lastGpuTimeBegin = -1;
    int64_t lastGpuTimeEnd = -1;
    const auto syncManagedTextInput = [this, &pWindow]()
    {
        if (!m_textInputActiveCallback)
        {
            return;
        }
        const bool textInputRequested = m_textInputActiveCallback();

#if defined(OPENYAMM_SWITCH)
        // Never SDL's text input here: entering that state is what stops the backend polling the pad and the touch
        // panel (SDL_switchvideo.c, SDL_sysjoystick.c), and leaving it is up to callbacks that do not run once the
        // screen that asked for the text has gone. The first prompt worked and everything after it was dead.
        if (textInputRequested && !m_switchKeyboardOpen)
        {
            m_switchKeyboardOpen = true;
            // The software keyboard runs on this thread until the player is done: a wait they control, not a hang.
            Watchdog::setWaitPhase("engine:ime-keyboard");
            const std::optional<std::string> typed = showSwitchSoftwareKeyboard(nullptr, SwitchKeyboardMaximumLength);
            Watchdog::setPhase("engine:input");

            if (typed)
            {
#if OPENYAMM_SWITCH_TRACE
                std::cout << "[ime] closed length=" << typed->size() << std::endl;
#endif

                if (!typed->empty())
                {
                    // Handed over as the event SDL would have posted, so screens that read text events directly (a
                    // character's name, a save list, the chat line) and the gameplay input frame both see it.
                    SDL_Event textInputEvent = {};
                    textInputEvent.type = SDL_EVENT_TEXT_INPUT;
                    textInputEvent.text.timestamp = SDL_GetTicksNS();
                    textInputEvent.text.windowID = SDL_GetWindowID(pWindow.get());
                    textInputEvent.text.text = SDL_strdup(typed->c_str());

                    if (textInputEvent.text.text == nullptr || !SDL_PushEvent(&textInputEvent))
                    {
                        std::cout << "[ime] push failed" << std::endl;

                        if (textInputEvent.text.text != nullptr)
                        {
                            SDL_free(const_cast<char *>(textInputEvent.text.text));
                        }
                    }
                }
            }
            else
            {
#if OPENYAMM_SWITCH_TRACE
                std::cout << "[ime] cancelled" << std::endl;
#endif
            }
        }
        else if (!textInputRequested)
        {
            // One prompt per request: the flag clears when the screen stops asking, so the next field opens again.
            m_switchKeyboardOpen = false;
        }
#else
        const bool textInputActive = SDL_TextInputActive(pWindow.get());

        if (textInputRequested && !textInputActive)
        {
            startManagedTextInput(pWindow.get());
        }
        else if (!textInputRequested && textInputActive)
        {
            SDL_StopTextInput(pWindow.get());
        }
#endif
    };

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
    // A save that stops moving leaves nothing behind: the game is inside one call and the console shows the frame it
    // was drawing. This thread sits outside that call and prints the step the main thread has not come back from, so
    // a hang names itself instead of costing a build and a run on the console.
    std::atomic<bool> saveWatchdogStop{false};
    std::thread saveWatchdog(
        [&saveWatchdogStop]()
        {
            const char *pLastPhase = nullptr;
            uint64_t phaseSinceMilliseconds = 0;
            uint64_t lastReportMilliseconds = 0;

            while (!saveWatchdogStop)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));

                const char *pPhase = SaveTrace::phase();
                const uint64_t nowMilliseconds = SaveTrace::nowMilliseconds();

                if (pPhase != pLastPhase)
                {
                    pLastPhase = pPhase;
                    phaseSinceMilliseconds = nowMilliseconds;
                    lastReportMilliseconds = 0;
                }

                // Long enough that an ordinary save never reaches it: writing a save file is milliseconds, and the
                // one step that can take real time is the frame readback.
                if (pPhase != nullptr
                    && nowMilliseconds - phaseSinceMilliseconds >= 6000
                    && (lastReportMilliseconds == 0 || nowMilliseconds - lastReportMilliseconds >= 5000))
                {
                    lastReportMilliseconds = nowMilliseconds;
                    std::cout << "[save] STUCK step=" << pPhase
                              << " for=" << (nowMilliseconds - phaseSinceMilliseconds) << "ms"
                              << std::endl;
                }
            }
        });
#endif

#if defined(OPENYAMM_SWITCH)
    // A frame that never returns leaves the console on its last presented picture and the log on whatever the last
    // stage printed. This thread reads the phase the main thread last named (engine/MainThreadWatchdog.h) and says
    // which call it has not come back from. Near-silent while the game runs: a phase only reaches the threshold when
    // the main thread has been inside one call for three seconds.
    std::atomic<bool> watchdogStop{false};
    std::thread mainThreadWatchdog(
        [&watchdogStop]()
        {
            constexpr uint64_t StuckMilliseconds = 3000;
            constexpr uint64_t ReportIntervalMilliseconds = 5000;
            const char *pLastPhase = nullptr;
            uint64_t lastReportMilliseconds = 0;

            while (!watchdogStop.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));

                const char *pPhase = Watchdog::phase().load(std::memory_order_acquire);
                const uint64_t now = Watchdog::nowMilliseconds();

                if (pPhase != pLastPhase)
                {
                    pLastPhase = pPhase;
                    lastReportMilliseconds = 0;
                }

                if (pPhase == nullptr || Watchdog::waiting().load(std::memory_order_relaxed))
                {
                    continue;
                }

                const uint64_t started = Watchdog::phaseStartedMilliseconds().load(std::memory_order_relaxed);

                if (started == 0 || now <= started || now - started < StuckMilliseconds)
                {
                    continue;
                }

                if (lastReportMilliseconds != 0 && now - lastReportMilliseconds < ReportIntervalMilliseconds)
                {
                    continue;
                }

                lastReportMilliseconds = now;
                const char *pPrevious = Watchdog::previousPhase().load(std::memory_order_relaxed);
                const uint64_t previousFor = Watchdog::previousDurationMilliseconds().load(std::memory_order_relaxed);
                const uint64_t frame = Watchdog::frameCounter().load(std::memory_order_relaxed);
                std::cout << "[watch] STUCK phase=" << pPhase
                          << " for=" << (now - started) << "ms"
                          << " frame=" << frame
                          << " prev=" << (pPrevious != nullptr ? pPrevious : "none")
                          << " prev_for=" << previousFor << "ms"
                          << std::endl;
            }
        });
#endif

    while (isRunning)
    {
        Watchdog::setPhase("engine:frame");
        const uint64_t currentFrameTickCount = SDL_GetTicksNS();
        const uint64_t loopBeginTickCount = collectFrameTimings ? currentFrameTickCount : 0;
        uint64_t frameDeltaNanoseconds = 16666667ULL;
        float deltaSeconds = 1.0f / 60.0f;

        if (currentFrameTickCount > lastFrameTickCount)
        {
            frameDeltaNanoseconds = currentFrameTickCount - lastFrameTickCount;
            deltaSeconds = static_cast<float>(frameDeltaNanoseconds) / 1000000000.0f;
        }

        lastFrameTickCount = currentFrameTickCount;

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
        if (0 == (switchTraceFrame % 60))
        {
            const bgfx::Stats *pSwitchStats = bgfx::getStats();
            std::string switchTextureTrace;

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
            const uint64_t switchDriverTextureBytes = pSwitchStats != nullptr
                ? static_cast<uint64_t>(pSwitchStats->textureMemoryUsed) : 0;
            switchTextureTrace = " texcount=" + std::to_string(SwitchProbe::uploadedTextureCount())
                + " texbytes=" + std::to_string(SwitchProbe::uploadedTextureBytes())
                + " driver_texmb=" + std::to_string(switchDriverTextureBytes / (1024 * 1024))
                + " used_mb=" + std::to_string(SwitchProbe::processMemoryUsed() / (1024 * 1024))
                + " total_mb=" + std::to_string(SwitchProbe::processMemoryTotal() / (1024 * 1024));
#endif

            std::cout << "[loop] frame=" << switchTraceFrame
                      << " delta_ms=" << (static_cast<double>(frameDeltaNanoseconds) / 1000000.0)
                      << " draw=" << (pSwitchStats != nullptr ? pSwitchStats->numDraw : 0)
                      << " prims=" << (pSwitchStats != nullptr ? pSwitchStats->numPrims : 0)
                      << " events=" << switchTraceEventCount
                      << " gpbtn=" << switchTraceGamepadButtonEvents
                      << " gpaxis=" << switchTraceGamepadAxisEvents
                      << " joybtn=" << switchTraceJoystickButtonEvents
                      << " finger=" << switchTraceFingerEvents
                      << " key=" << switchTraceKeyEvents
                      << " mouse=" << switchTraceMouseEvents
                      << switchTextureTrace
                      << std::endl;
        }
#endif

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        // Hand the breadcrumbs the driver's texture reading once per frame. bgfx publishes it on submit, so a stage
        // report inside a load frame prints the pool as that frame found it, and the frame after the load prints what
        // the load left behind - which is how "the old world let go" is told apart from "the old world held on".
        if (const bgfx::Stats *pMemoryStats = bgfx::getStats(); pMemoryStats != nullptr)
        {
            SwitchProbe::driverTextureBytes() = pMemoryStats->textureMemoryUsed;
        }
#endif

        float mouseWheelDelta = 0.0f;
        SDL_Event event;
        Watchdog::setPhase("engine:events");
        const uint64_t eventBeginTickCount = collectFrameTimings ? SDL_GetTicksNS() : 0;
        uint64_t frameEventCount = 0;

        while (SDL_PollEvent(&event))
        {
            ++frameEventCount;

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
            ++switchTraceEventCount;

            // SDL only tells us about the types it actually produces, so record the distinct set: a Switch driver
            // that emits raw joystick events instead of gamepad events looks exactly like "no input" otherwise.
            {
                bool typeSeen = false;

                for (int seenIndex = 0; seenIndex < switchTraceSeenTypeCount; ++seenIndex)
                {
                    if (switchTraceSeenTypes[seenIndex] == event.type)
                    {
                        typeSeen = true;
                        break;
                    }
                }

                if (!typeSeen && switchTraceSeenTypeCount < 32)
                {
                    switchTraceSeenTypes[switchTraceSeenTypeCount++] = event.type;
                    std::cout << "[event] new type=0x" << std::hex << event.type << std::dec
                              << " first_frame=" << switchTraceFrame << std::endl;
                }
            }

            switch (event.type)
            {
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
                std::cout << "[event] gamepad " << (event.type == SDL_EVENT_GAMEPAD_ADDED ? "added" : "removed")
                          << " id=" << static_cast<int>(event.gdevice.which) << std::endl;
                break;

            case SDL_EVENT_JOYSTICK_ADDED:
            case SDL_EVENT_JOYSTICK_REMOVED:
                std::cout << "[event] joystick " << (event.type == SDL_EVENT_JOYSTICK_ADDED ? "added" : "removed")
                          << " id=" << static_cast<int>(event.jdevice.which) << std::endl;
                break;

            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                ++switchTraceGamepadButtonEvents;
                std::cout << "[event] gamepad button "
                          << (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? "down" : "up")
                          << " btn=" << static_cast<int>(event.gbutton.button)
                          << " id=" << static_cast<int>(event.gbutton.which)
                          << std::endl;
                break;

            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                ++switchTraceGamepadAxisEvents;

                if ((event.gaxis.value > 8000 || event.gaxis.value < -8000)
                    && switchTraceGamepadAxisEvents < 200)
                {
                    std::cout << "[event] gamepad axis " << static_cast<int>(event.gaxis.axis)
                              << " value=" << event.gaxis.value
                              << " id=" << static_cast<int>(event.gaxis.which)
                              << std::endl;
                }
                break;

            case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
                ++switchTraceJoystickButtonEvents;
                std::cout << "[event] joystick button down btn=" << static_cast<int>(event.jbutton.button)
                          << " id=" << static_cast<int>(event.jbutton.which) << std::endl;
                break;

            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_UP:
                ++switchTraceFingerEvents;

                if (event.type != SDL_EVENT_FINGER_MOTION || switchTraceFingerEvents < 120)
                {
                    std::cout << "[event] finger " << static_cast<int>(event.type) << " x=" << event.tfinger.x
                              << " y=" << event.tfinger.y << std::endl;
                }
                break;

            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                ++switchTraceKeyEvents;
                std::cout << "[event] key " << (event.type == SDL_EVENT_KEY_DOWN ? "down" : "up")
                          << " scancode=" << static_cast<int>(event.key.scancode) << std::endl;
                break;

            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                ++switchTraceMouseEvents;
                std::cout << "[event] mouse button " << (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "down" : "up")
                          << " btn=" << static_cast<int>(event.button.button)
                          << " which=" << static_cast<int>(event.button.which)
                          << " x=" << event.button.x << " y=" << event.button.y << std::endl;
                break;

            case SDL_EVENT_MOUSE_MOTION:
                ++switchTraceMouseEvents;
                break;

            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                std::cout << "[event] window focus "
                          << (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED ? "gained" : "lost") << std::endl;
                break;

            default:
                break;
            }
#endif

            if (event.type == SDL_EVENT_QUIT)
            {
                isRunning = false;
            }

            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            {
                isRunning = false;
            }

            if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
            {
                enforceMinimumWindowAspect(pWindow.get());
                refreshRenderWindow = true;
            }

            if (event.type == SDL_EVENT_MOUSE_WHEEL)
            {
                mouseWheelDelta += event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            }

            if (m_eventCallback)
            {
                m_eventCallback(event);
            }
        }

        if (!isRunning)
        {
            break;
        }

        if (foregroundWatch.consumeForegroundTransition())
        {
            frameDeltaNanoseconds = 16666667ULL;
            deltaSeconds = 1.0f / 60.0f;
            lastFrameTickCount = SDL_GetTicksNS();
            refreshRenderWindow = true;
        }

        if (m_fixedFrameSeconds > 0.0f)
        {
            deltaSeconds = m_fixedFrameSeconds;
        }

        uint64_t frameEventNanoseconds = 0;

        if (collectFrameTimings)
        {
            frameEventNanoseconds = SDL_GetTicksNS() - eventBeginTickCount;

            if (collectPerformanceDiagnostics)
            {
                fpsEventNanoseconds += frameEventNanoseconds;
                fpsSampleEventCount += frameEventCount;
            }
        }

        syncManagedTextInput();

        const uint64_t windowSizeBeginTickCount = collectFrameTimings ? SDL_GetTicksNS() : 0;
        int drawableWidth = 0;
        int drawableHeight = 0;
        SDL_GetWindowSizeInPixels(pWindow.get(), &drawableWidth, &drawableHeight);

        uint64_t frameWindowSizeNanoseconds = 0;

        if (collectFrameTimings)
        {
            frameWindowSizeNanoseconds = SDL_GetTicksNS() - windowSizeBeginTickCount;

            if (collectPerformanceDiagnostics)
            {
                fpsWindowSizeNanoseconds += frameWindowSizeNanoseconds;
            }
        }

        const uint64_t renderCallbackBeginTickCount = collectFrameTimings ? SDL_GetTicksNS() : 0;

        if (drawableWidth <= 0 || drawableHeight <= 0)
        {
            // Retain the pending surface refresh until Android has a valid drawable.
            refreshRenderWindow = true;
            Watchdog::setWaitPhase("engine:no-drawable");

            if (m_undrawnFrameCallback)
            {
                m_undrawnFrameCallback(deltaSeconds);
            }

            SDL_Delay(10);
            continue;
        }

        if (refreshRenderWindow)
        {
            Watchdog::setPhase("engine:resize");
            bgfxContext.resize(pWindow.get(), drawableWidth, drawableHeight);
            refreshRenderWindow = false;
        }

        Watchdog::setPhase("engine:render-callback");
        if (m_renderFrameCallback)
        {
            m_renderFrameCallback(drawableWidth, drawableHeight, mouseWheelDelta, deltaSeconds);
        }
        else
        {
            bgfx::setViewRect(0, 0, 0, static_cast<uint16_t>(drawableWidth), static_cast<uint16_t>(drawableHeight));
            bgfx::touch(0);
        }

        Watchdog::setPhase("engine:text-input");
        syncManagedTextInput();

        uint64_t frameRenderCallbackNanoseconds = 0;

        if (collectFrameTimings)
        {
            frameRenderCallbackNanoseconds = SDL_GetTicksNS() - renderCallbackBeginTickCount;

            if (collectPerformanceDiagnostics)
            {
                fpsRenderCallbackNanoseconds += frameRenderCallbackNanoseconds;
            }
        }

        const uint64_t bgfxFrameBeginTickCount = collectFrameTimings ? SDL_GetTicksNS() : 0;

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
        const uint64_t switchSwapBeginTickCount = SDL_GetTicksNS();

        // Every frame for the first two seconds, then every 60: a map load blocks inside one frame, so the frame
        // number that stops advancing is what tells a stall apart from a crash inside bgfx::frame(). A window opened
        // by the outdoor view also traces every frame, because the crash sits in one of the frames right after it.
        bool switchTraceSwap = switchTraceFrame < 120 || 0 == (switchTraceFrame % 60);
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        if (SwitchProbe::frameTraceFramesLeft() > 0)
        {
            switchTraceSwap = true;
            --SwitchProbe::frameTraceFramesLeft();
        }
#endif
        if (switchTraceSwap)
        {
            std::cout << "[swap] begin frame=" << switchTraceFrame << std::endl;
        }
#endif

        Watchdog::setPhase("engine:bgfx-frame");
        bgfx::frame();

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
        // Every frame for the first two seconds, then every 60: a map load blocks inside one frame, so the frame
        // number that stops advancing is what tells a stall apart from a crash inside bgfx::frame().
        if (switchTraceSwap)
        {
            std::cout << "[swap] end frame=" << switchTraceFrame
                      << " ms=" << (static_cast<double>(SDL_GetTicksNS() - switchSwapBeginTickCount) / 1000000.0)
                      << std::endl;
        }

        ++switchTraceFrame;
#endif

        if (collectFrameTimings)
        {
            const uint64_t frameBgfxFrameNanoseconds = SDL_GetTicksNS() - bgfxFrameBeginTickCount;
            const uint64_t frameLoopNanoseconds = SDL_GetTicksNS() - loopBeginTickCount;

            if (collectPerformanceDiagnostics)
            {
                fpsBgfxFrameNanoseconds += frameBgfxFrameNanoseconds;
                fpsLoopNanoseconds += frameLoopNanoseconds;
                cpuFrameTimes.push_back(frameLoopNanoseconds);
                const bgfx::Stats *pStats = bgfx::getStats();
                // GPU results arrive asynchronously. Metal leaves gpuFrameNum at zero, so count each completed
                // timestamp pair once.
                if (pStats != nullptr && pStats->gpuTimerFreq > 0 && pStats->gpuTimeEnd > pStats->gpuTimeBegin
                    && (pStats->gpuTimeBegin != lastGpuTimeBegin || pStats->gpuTimeEnd != lastGpuTimeEnd))
                {
                    gpuFrameTimes.push_back(uint64_t(double(pStats->gpuTimeEnd - pStats->gpuTimeBegin)
                        / double(pStats->gpuTimerFreq) * 1000000000.0));
                    lastGpuTimeBegin = pStats->gpuTimeBegin;
                    lastGpuTimeEnd = pStats->gpuTimeEnd;
                }
            }

            if (logFrameHitches && frameLoopNanoseconds >= hitchThresholdNanoseconds)
            {
                const uint64_t measuredNanoseconds =
                    frameEventNanoseconds
                    + frameWindowSizeNanoseconds
                    + frameRenderCallbackNanoseconds
                    + frameBgfxFrameNanoseconds;
                const uint64_t untrackedNanoseconds =
                    frameLoopNanoseconds > measuredNanoseconds
                        ? frameLoopNanoseconds - measuredNanoseconds
                        : 0;
                std::cout << "[FrameHitch]"
                          << " frame_us=" << nanosecondsToMicroseconds(frameLoopNanoseconds)
                          << " delta_us=" << nanosecondsToMicroseconds(frameDeltaNanoseconds)
                          << " threshold_us=" << nanosecondsToMicroseconds(hitchThresholdNanoseconds)
                          << " events=" << frameEventCount
                          << " events_us=" << nanosecondsToMicroseconds(frameEventNanoseconds)
                          << " window_size_us=" << nanosecondsToMicroseconds(frameWindowSizeNanoseconds)
                          << " render_callback_us=" << nanosecondsToMicroseconds(frameRenderCallbackNanoseconds)
                          << " bgfx_frame_us=" << nanosecondsToMicroseconds(frameBgfxFrameNanoseconds)
                          << " untracked_us=" << nanosecondsToMicroseconds(untrackedNanoseconds)
                          << '\n';
            }
        }

        Watchdog::setPhase("engine:frame-end");
        Watchdog::advanceFrame();

        if (sampleFrames)
        {
            fpsSampleSeconds += deltaSeconds;
            ++fpsSampleFrameCount;

            if (fpsSampleSeconds >= 1.0f)
            {
                const float averageFps = fpsSampleSeconds > 0.0f
                    ? static_cast<float>(fpsSampleFrameCount) / fpsSampleSeconds
                    : 0.0f;

                if (logFps)
                {
                    std::cout << "Average FPS (last second): " << averageFps << '\n';
                }

                if (collectPerformanceDiagnostics)
                {
                    const uint64_t measuredNanoseconds =
                        fpsEventNanoseconds
                        + fpsWindowSizeNanoseconds
                        + fpsRenderCallbackNanoseconds
                        + fpsBgfxFrameNanoseconds;
                    const uint64_t untrackedNanoseconds =
                        fpsLoopNanoseconds > measuredNanoseconds
                            ? fpsLoopNanoseconds - measuredNanoseconds
                            : 0;
                    std::cout << "[FramePerf]"
                              << " frames=" << fpsSampleFrameCount
                              << " events=" << fpsSampleEventCount
                              << " avg_loop_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  fpsLoopNanoseconds,
                                  fpsSampleFrameCount))
                              << " avg_untracked_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  untrackedNanoseconds,
                                  fpsSampleFrameCount))
                              << " avg_events_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  fpsEventNanoseconds,
                                  fpsSampleFrameCount))
                              << " avg_window_size_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  fpsWindowSizeNanoseconds,
                                  fpsSampleFrameCount))
                              << " avg_render_callback_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  fpsRenderCallbackNanoseconds,
                                  fpsSampleFrameCount))
                              << " avg_bgfx_frame_us=" << nanosecondsToMicroseconds(averageNanoseconds(
                                  fpsBgfxFrameNanoseconds,
                                  fpsSampleFrameCount))
                              << " cpu_p50_us=" << framePercentileMicroseconds(cpuFrameTimes, 50)
                              << " cpu_p95_us=" << framePercentileMicroseconds(cpuFrameTimes, 95)
                              << " gpu_samples=" << gpuFrameTimes.size()
                              << " gpu_p50_us=" << framePercentileMicroseconds(gpuFrameTimes, 50)
                              << " gpu_p95_us=" << framePercentileMicroseconds(gpuFrameTimes, 95)
                              << '\n';
                    const bgfx::Stats *pStats = bgfx::getStats();
                    if (pStats != nullptr)
                    {
                        std::cout << "[GpuFrameResources] draws=" << pStats->numDraw
                                  << " triangles=" << pStats->numPrims[bgfx::Topology::TriList]
                                  << " texture_bytes=" << pStats->textureMemoryUsed
                                  << " target_bytes=" << pStats->rtMemoryUsed
                                  << " transient_vb_bytes=" << pStats->transientVbUsed << '\n';
                    }
                    cpuFrameTimes.clear();
                    gpuFrameTimes.clear();
                }

                fpsSampleSeconds = 0.0f;
                fpsSampleFrameCount = 0;
                fpsSampleEventCount = 0;
                fpsLoopNanoseconds = 0;
                fpsEventNanoseconds = 0;
                fpsWindowSizeNanoseconds = 0;
                fpsRenderCallbackNanoseconds = 0;
                fpsBgfxFrameNanoseconds = 0;
            }
        }
    }

    if (m_textInputActiveCallback && SDL_TextInputActive(pWindow.get()))
    {
        SDL_StopTextInput(pWindow.get());
    }

#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
    saveWatchdogStop = true;
    SaveTrace::clear();

    if (saveWatchdog.joinable())
    {
        saveWatchdog.join();
    }
#endif

#if defined(OPENYAMM_SWITCH)
    watchdogStop = true;

    if (mainThreadWatchdog.joinable())
    {
        mainThreadWatchdog.join();
    }

    Watchdog::clear();
#endif

    invokeShutdownCallback(m_shutdownCallback);

    m_pRunningWindow = nullptr;
    m_pRunningContext = nullptr;
    return 0;
}

bool EngineApplication::applyDisplaySettings(WindowMode mode, int width, int height, bool verticalSync,
                                             std::string &error)
{
    if (m_pRunningWindow == nullptr || m_pRunningContext == nullptr)
    {
        error = "The display is not initialized.";
        return false;
    }
#if defined(OPENYAMM_IOS)
    // iOS windows always fill the screen; only the presentation settings apply.
    static_cast<void>(mode);
    static_cast<void>(width);
    static_cast<void>(height);
    m_config.verticalSync = verticalSync;
    int pixelWidth = 0;
    int pixelHeight = 0;
    SDL_GetWindowSizeInPixels(m_pRunningWindow, &pixelWidth, &pixelHeight);
    m_pRunningContext->setVerticalSync(verticalSync);
    m_pRunningContext->resize(m_pRunningWindow, pixelWidth, pixelHeight);
    return true;
#else
    if (!SDL_SetWindowFullscreen(m_pRunningWindow, false) || !SDL_SetWindowFullscreenMode(m_pRunningWindow, nullptr) ||
        !SDL_SetWindowBordered(m_pRunningWindow, mode != WindowMode::WindowedFullscreen))
    {
        error = SDL_GetError();
        return false;
    }
    bool success = true;
    if (mode == WindowMode::Windowed)
    {
        success = SDL_SetWindowSize(m_pRunningWindow, width, height);
    }
    else if (mode == WindowMode::Fullscreen)
    {
        success = setExclusiveFullscreenMode(m_pRunningWindow, width, height) &&
                  SDL_SetWindowFullscreen(m_pRunningWindow, true);
    }
    else
    {
        success = SDL_SetWindowFullscreen(m_pRunningWindow, true);
    }
    if (!success)
    {
        error = SDL_GetError();
        return false;
    }
    m_config.windowMode = mode;
    m_config.windowWidth = width;
    m_config.windowHeight = height;
    m_config.verticalSync = verticalSync;
    int pixelWidth = 0, pixelHeight = 0;
    SDL_GetWindowSizeInPixels(m_pRunningWindow, &pixelWidth, &pixelHeight);
    m_pRunningContext->setVerticalSync(verticalSync);
    m_pRunningContext->resize(m_pRunningWindow, pixelWidth, pixelHeight);
    return true;
#endif
}

void EngineApplication::setFixedFrameSeconds(float seconds)
{
    m_fixedFrameSeconds = std::max(0.0f, seconds);
}

void EngineApplication::setUndrawnFrameCallback(UndrawnFrameCallback callback)
{
    m_undrawnFrameCallback = std::move(callback);
}

void EngineApplication::setMaxAnisotropy(uint8_t level)
{
    m_config.maxAnisotropy = level;
    if (m_pRunningWindow == nullptr || m_pRunningContext == nullptr)
    {
        return;
    }
    int pixelWidth = 0, pixelHeight = 0;
    SDL_GetWindowSizeInPixels(m_pRunningWindow, &pixelWidth, &pixelHeight);
    m_pRunningContext->setMaxAnisotropy(level);
    m_pRunningContext->resize(m_pRunningWindow, pixelWidth, pixelHeight);
}

void EngineApplication::setConfiguration(const ApplicationConfig &config)
{
    m_config = config;
}

bool EngineApplication::validateConfiguration() const
{
#if defined(__ANDROID__)
    const bool androidApkAssetRoot = m_config.assetRoot == "assets"
        || std::filesystem::path(m_config.assetRoot).filename() == "assets";

    if (!androidApkAssetRoot && !std::filesystem::exists(m_config.assetRoot))
#else
    if (!std::filesystem::exists(m_config.assetRoot))
#endif
    {
        std::cerr << "Asset root does not exist: " << m_config.assetRoot << '\n';
        return false;
    }

    if (m_config.windowWidth <= 0 || m_config.windowHeight <= 0)
    {
        std::cerr << "Invalid window size: " << m_config.windowWidth << "x" << m_config.windowHeight << '\n';
        return false;
    }

    return true;
}

bool EngineApplication::initializeAssetFileSystem(AssetFileSystem &assetFileSystem) const
{
    const char *pBasePathChars = SDL_GetBasePath();
    std::filesystem::path basePath = std::filesystem::current_path();

    if (pBasePathChars != nullptr)
    {
        basePath = pBasePathChars;
    }

    return assetFileSystem.initialize(
        basePath,
        m_config.assetRoot,
        m_config.assetScaleTier,
        m_config.assetScaleProfile,
        m_config.activeWorldId,
        m_config.installedContent);
}
}
