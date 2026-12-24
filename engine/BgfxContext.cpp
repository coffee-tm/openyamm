#include "engine/BgfxContext.h"

#include "engine/CrashLog.h"
#include "engine/NativeWindowResolver.h"
#include "engine/SwitchMemoryProbe.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#if defined(__APPLE__)
#include <SDL3/SDL_metal.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace OpenYAMM::Engine
{
namespace
{
std::mutex g_screenshotMutex;
// Finished captures not yet consumed, oldest first. A video capture keeps a few frames in flight; an abandoned capture
// (timed out) is dropped once the list is full.
constexpr size_t ScreenshotCaptureLimit = 8;
std::vector<BgfxContext::ScreenshotCapture> g_screenshotCaptures;
bool g_bgfxInitialized = false;
NativeWindowResolver g_nativeWindowResolver = nullptr;
// Program handles owned by the game's shader cache (registered with retainProgramHandle). Their owner releasing them
// during a view shutdown must not destroy the GPU object, because the next map load hands the same handle out again.
std::unordered_set<uint16_t> g_retainedPrograms;
void (*g_retainedProgramReleaseHook)() = nullptr;
void (*g_retainedTextureReleaseHook)() = nullptr;

#if defined(OPENYAMM_SWITCH)
// Written from the renderer thread when a GL call fails, read from the game thread right after it submits the call.
// Relaxed ordering is enough: the caller only asks whether the count moved while its own call was on the wire, and
// the counter is a diagnostic, not a synchronisation point.
std::atomic<uint64_t> g_glErrorCount{0};
std::atomic<unsigned int> g_lastGlErrorCode{0};
#endif

bgfx::RendererType::Enum selectRendererType(bool useNoopRenderer)
{
    if (useNoopRenderer)
    {
        return bgfx::RendererType::Noop;
    }

#if defined(__ANDROID__) || defined(OPENYAMM_SWITCH)
    // Both compile out bgfx's OpenGL backend and ship the ESSL 300 shaders (cmake/BgfxRuntime.cmake), so OpenGLES is
    // the only renderer here: asking for OpenGL falls through to Noop and renders nothing.
    return bgfx::RendererType::OpenGLES;
#elif defined(OPENYAMM_USE_VULKAN)
    return bgfx::RendererType::Vulkan;
#elif defined(__APPLE__)
    return bgfx::RendererType::Metal;
#else
    return bgfx::RendererType::OpenGL;
#endif
}

#if defined(__linux__) && !defined(__ANDROID__)
// NVIDIA's EGL for Wayland (seen with egl-wayland 1.1.21 and driver 580) gives the Wayland objects it makes on the
// game's connection interface descriptions from libwayland-server, and libglvnd unloads both when bgfx shuts EGL down.
// The objects outlive them, so the next dispatch on the connection (SDL's roundtrip when it destroys the window) read
// unmapped memory and crashed on exit. RTLD_NODELETE keeps the library mapped until the process ends; no handle is
// needed. Drop this once fixed drivers are common.
void keepWaylandServerLoaded()
{
    dlopen("libwayland-server.so.0", RTLD_LAZY | RTLD_NODELETE);
}
#endif

#if defined(OPENYAMM_SWITCH)
// Route A experiment (bgfx-program-binary patch): bgfx already calls cacheReadSize/cacheRead/cacheWrite around
// glGetProgramBinary/glProgramBinary. Keep the blobs on the SD card beside Mesa's own cache directory so the next
// launch can load a program binary instead of running Mesa's full GLSL -> TGSI compile again. The key is the shader
// pair hash already mixed with the driver's GL vendor/renderer/version strings by bgfx; the header carries a magic,
// format version and checksum so a torn write or a foreign file is a miss, not a crash. Bump the version whenever a
// Mesa/driver change alters the binary stream (normally the version string in the key already changes it).
constexpr uint32_t ProgramBinaryCacheMagic = 0x4F595047u; // "OYPG"
constexpr uint32_t ProgramBinaryCacheVersion = 1;
constexpr uint32_t ProgramBinaryCacheMaxBytes = 32u * 1024u * 1024u;

uint32_t programBinaryChecksum(const uint8_t *pData, size_t size)
{
    uint32_t hash = 2166136261u;
    for (size_t index = 0; index < size; ++index)
    {
        hash ^= pData[index];
        hash *= 16777619u;
    }
    return hash;
}

std::filesystem::path programBinaryCachePath(uint64_t key)
{
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.bin", static_cast<unsigned long long>(key));
    return std::filesystem::path("sdmc:/switch/openyamm/cache/programs") / name;
}

bool readProgramBinaryFile(uint64_t key, std::vector<uint8_t> &bytes)
{
    std::error_code error;
    const std::filesystem::path path = programBinaryCachePath(key);
    if (!std::filesystem::exists(path, error))
    {
        return false;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        return false;
    }
    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t payloadSize;
        uint32_t checksum;
    };
    Header header = {};
    stream.read(reinterpret_cast<char *>(&header), sizeof(header));
    if (!stream || header.magic != ProgramBinaryCacheMagic || header.version != ProgramBinaryCacheVersion
        || header.payloadSize == 0 || header.payloadSize > ProgramBinaryCacheMaxBytes)
    {
        return false;
    }
    bytes.resize(header.payloadSize);
    stream.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!stream || static_cast<size_t>(stream.gcount()) != bytes.size()
        || programBinaryChecksum(bytes.data(), bytes.size()) != header.checksum)
    {
        bytes.clear();
        return false;
    }
    return true;
}

bool writeProgramBinaryFile(uint64_t key, const void *pData, uint32_t size)
{
    if (pData == nullptr || size == 0 || size > ProgramBinaryCacheMaxBytes)
    {
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path("sdmc:/switch/openyamm/cache/programs"), error);
    const std::filesystem::path finalPath = programBinaryCachePath(key);
    std::filesystem::path tempPath = finalPath;
    tempPath += ".tmp";
    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t payloadSize;
        uint32_t checksum;
    };
    const Header header{ProgramBinaryCacheMagic, ProgramBinaryCacheVersion, size,
        programBinaryChecksum(static_cast<const uint8_t *>(pData), size)};
    {
        std::ofstream stream(tempPath, std::ios::binary | std::ios::trunc);
        if (!stream)
        {
            return false;
        }
        stream.write(reinterpret_cast<const char *>(&header), sizeof(header));
        stream.write(static_cast<const char *>(pData), static_cast<std::streamsize>(size));
        stream.flush();
        if (!stream)
        {
            return false;
        }
    }
    std::filesystem::rename(tempPath, finalPath, error);
    if (error)
    {
        // FAT rename over an existing file can fail; replace it instead.
        std::error_code removeError;
        std::filesystem::remove(finalPath, removeError);
        error.clear();
        std::filesystem::rename(tempPath, finalPath, error);
        if (error)
        {
            std::filesystem::remove(tempPath, error);
            return false;
        }
    }
    return true;
}
#endif
}

void setNativeWindowResolver(NativeWindowResolver resolver)
{
    g_nativeWindowResolver = resolver;
}

class BgfxContext::Callback final : public bgfx::CallbackI
{
public:
    void fatal(const char *pFilePath, uint16_t line, bgfx::Fatal::Enum code, const char *pMessage) override
    {
        std::cerr
            << "bgfx fatal"
            << " [" << (pFilePath != nullptr ? pFilePath : "?") << ":" << line << "] "
            << (pMessage != nullptr ? pMessage : "")
            << '\n';

#if defined(OPENYAMM_BGFX_ABORT_ON_CHECK)
        std::abort();
#else
        if (code != bgfx::Fatal::DebugCheck)
        {
            std::abort();
        }
#endif
    }

    // bgfx traces only in diagnostic builds (OPENYAMM_BGFX_DEBUG): the GL driver's strings, shader link logs, warnings.
    // They go through std::cerr, which openyamm.log copies: C stderr reaches no file on Windows.
    void traceVargs(const char *pFilePath, uint16_t line, const char *pFormat, va_list argList) override
    {
        char message[4096] = {};
        std::vsnprintf(message, sizeof(message), pFormat, argList);
        std::string text = "bgfx trace [" + std::string(pFilePath != nullptr ? pFilePath : "?") + ":"
            + std::to_string(line) + "] " + message;

        if (text.back() != '\n')
        {
            text += '\n';
        }

        // The card as well as the colouring: the renderer's last GL call is the one worth having when a frame dies.
        CrashLog::append(text.data(), text.size());
        std::fprintf(stderr, "%s", text.c_str());
    }

    void profilerBegin(const char *, uint32_t, const char *, uint16_t) override
    {
    }

    void profilerBeginLiteral(const char *, uint32_t, const char *, uint16_t) override
    {
    }

    void profilerEnd() override
    {
    }

    uint32_t cacheReadSize(uint64_t _id) override
    {
#if defined(OPENYAMM_SWITCH)
        m_pendingBinaryKey = _id;
        m_pendingBinary.clear();
        const bool found = readProgramBinaryFile(_id, m_pendingBinary);
        if (diagnosticsEnabled())
        {
            std::fprintf(stderr, "[prog-binary] %s key=0x%016llx bytes=%u\n", found ? "hit" : "miss",
                static_cast<unsigned long long>(_id), static_cast<unsigned int>(m_pendingBinary.size()));
        }
        return found ? static_cast<uint32_t>(m_pendingBinary.size()) : 0;
#else
        (void)_id;
        return 0;
#endif
    }

    bool cacheRead(uint64_t _id, void *_pData, uint32_t _size) override
    {
#if defined(OPENYAMM_SWITCH)
        if (_id != m_pendingBinaryKey || _pData == nullptr || _size != m_pendingBinary.size())
        {
            return false;
        }
        std::memcpy(_pData, m_pendingBinary.data(), _size);
        return true;
#else
        (void)_id;
        (void)_pData;
        (void)_size;
        return false;
#endif
    }

    void cacheWrite(uint64_t _id, const void *_pData, uint32_t _size) override
    {
#if defined(OPENYAMM_SWITCH)
        if (_pData == nullptr || _size == 0)
        {
            return;
        }
        const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        const bool written = writeProgramBinaryFile(_id, _pData, _size);
        if (diagnosticsEnabled())
        {
            const double milliseconds = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - begin).count();
            std::fprintf(stderr, "[prog-binary] %s key=0x%016llx bytes=%u ms=%.1f\n",
                written ? "store" : "store-failed", static_cast<unsigned long long>(_id),
                _size, milliseconds);
        }
#else
        (void)_id;
        (void)_pData;
        (void)_size;
#endif
    }

    void screenShot(
        const char *pFilePath,
        uint32_t width,
        uint32_t height,
        uint32_t pitch,
        bgfx::TextureFormat::Enum format,
        const void *pData,
        uint32_t size,
        bool yFlip) override
    {
        if (pFilePath == nullptr || pData == nullptr || width == 0 || height == 0 || pitch < width * 4)
        {
            return;
        }

        const size_t expectedSize = static_cast<size_t>(pitch) * static_cast<size_t>(height);

        if (size < expectedSize)
        {
            return;
        }

        ScreenshotCapture capture = {};
        capture.token = pFilePath;
        capture.width = width;
        capture.height = height;
        capture.bgraPixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);

        const uint8_t *pSourceBytes = static_cast<const uint8_t *>(pData);

        for (uint32_t y = 0; y < height; ++y)
        {
            const uint32_t sourceY = yFlip ? (height - 1 - y) : y;
            const uint8_t *pSourceRow = pSourceBytes + static_cast<size_t>(sourceY) * pitch;
            uint8_t *pDestinationRow = capture.bgraPixels.data() + static_cast<size_t>(y) * width * 4;

            if (format == bgfx::TextureFormat::RGBA8)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    const size_t sourceIndex = static_cast<size_t>(x) * 4;
                    const size_t destinationIndex = static_cast<size_t>(x) * 4;
                    pDestinationRow[destinationIndex + 0] = pSourceRow[sourceIndex + 2];
                    pDestinationRow[destinationIndex + 1] = pSourceRow[sourceIndex + 1];
                    pDestinationRow[destinationIndex + 2] = pSourceRow[sourceIndex + 0];
                }
            }
            else
            {
                std::memcpy(pDestinationRow, pSourceRow, static_cast<size_t>(width) * 4);
            }

            // The backbuffer's alpha is whatever UI blending left there; a captured frame is always opaque.
            for (uint32_t x = 0; x < width; ++x)
            {
                pDestinationRow[static_cast<size_t>(x) * 4 + 3] = 255;
            }
        }

        std::scoped_lock lock(g_screenshotMutex);

        if (g_screenshotCaptures.size() >= ScreenshotCaptureLimit)
        {
            g_screenshotCaptures.erase(g_screenshotCaptures.begin());
        }

        g_screenshotCaptures.push_back(std::move(capture));
    }

    void captureBegin(uint32_t, uint32_t, uint32_t, bgfx::TextureFormat::Enum, bool) override
    {
    }

    void captureEnd() override
    {
    }

    void captureFrame(const void *, uint32_t) override
    {
    }

private:
#if defined(OPENYAMM_SWITCH)
    uint64_t m_pendingBinaryKey = 0;
    std::vector<uint8_t> m_pendingBinary;
#endif
};

BgfxContext::BgfxContext()
    : m_isInitialized(false)
    , m_verticalSync(false)
    , m_maxAnisotropy(1)
    , m_rendererType(bgfx::RendererType::Noop)
    , m_pCallback(std::make_unique<Callback>())
{
}

BgfxContext::~BgfxContext()
{
    shutdown();
}

uint32_t bgfxResetFlags(bool verticalSync, uint8_t maxAnisotropy)
{
    uint32_t flags = BGFX_RESET_NONE;

    // Anisotropic samplers filter up to this level (the device maximum clamps it); without the flag they are trilinear.
    if (maxAnisotropy > 1)
    {
        flags |= BGFX_RESET_MAXANISOTROPY | BGFX_RESET_MAXANISOTROPY_LEVEL(maxAnisotropy);
    }

    if (verticalSync)
    {
        flags |= BGFX_RESET_VSYNC;
    }

    return flags;
}

bool BgfxContext::initialize(
    SDL_Window *pWindow, int windowWidth, int windowHeight, bool verticalSync, uint8_t maxAnisotropy)
{
    shutdown();

    bgfx::Init init = {};
    const char *pVideoDriver = SDL_GetCurrentVideoDriver();
    const bool useNoopRenderer = (pVideoDriver != nullptr) && (SDL_strcmp(pVideoDriver, "dummy") == 0);

    init.type = selectRendererType(useNoopRenderer);
    init.vendorId = BGFX_PCI_ID_NONE;
    init.platformData = resolvePlatformData(pWindow);
#if defined(__linux__) && !defined(__ANDROID__)
    if (init.platformData.type == bgfx::NativeWindowHandleType::Wayland)
    {
        keepWaylandServerLoaded();
    }
#endif
#if defined(__APPLE__)
    if (!useNoopRenderer)
    {
        m_pMetalView = SDL_Metal_CreateView(pWindow);
        if (m_pMetalView == nullptr)
        {
            std::cerr << "SDL_Metal_CreateView failed: " << SDL_GetError() << '\n';
            return false;
        }
        init.platformData.nwh = SDL_Metal_GetLayer(m_pMetalView);
    }
#endif
    init.resolution.width = static_cast<uint32_t>(windowWidth);
    init.resolution.height = static_cast<uint32_t>(windowHeight);
    init.resolution.reset = bgfxResetFlags(verticalSync, maxAnisotropy);
    init.callback = m_pCallback.get();

#if defined(OPENYAMM_SWITCH)
    // SDL's Switch video driver only creates a window once its EGL is loaded, so it may already hold a GL context for
    // the NWindow bgfx is about to draw into. Two EGL surfaces on one NWindow is not supported: report what is there.
    std::cout << "Stage: SDL GL current context=" << SDL_GL_GetCurrentContext() << '\n';
    std::cout.flush();
#endif

    std::cout << "Stage: bgfx init type=" << bgfx::getRendererName(init.type)
              << " size=" << init.resolution.width << 'x' << init.resolution.height
              << " nwh=" << init.platformData.nwh << " ndt=" << init.platformData.ndt
              << " handleType=" << static_cast<int>(init.platformData.type) << '\n';
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    // What the console charges this process against the ceiling it gave it. bgfx reports a failed allocation as
    // "Out of memory!" whether the pool is exhausted or the request was larger than the pool, and the two need
    // different fixes: these numbers say which one it is.
    SwitchProbe::reportStage("bgfx init: before");
#endif
    std::cout.flush();

    if (!bgfx::init(init))
    {
        std::cerr << "bgfx::init failed.\n";
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        SwitchProbe::reportStage("bgfx init: failed");
#endif
#if defined(__APPLE__)
        SDL_Metal_DestroyView(m_pMetalView);
        m_pMetalView = nullptr;
#endif
        return false;
    }

    g_bgfxInitialized = true;
    m_isInitialized = true;
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    SwitchProbe::reportStage("bgfx init: ok");
#endif
    std::cout << "Stage: bgfx init ok, renderer=" << bgfx::getRendererName(bgfx::getRendererType()) << '\n';
    std::cout.flush();
    m_verticalSync = verticalSync;
    m_maxAnisotropy = maxAnisotropy;
    m_rendererType = bgfx::getRendererType();

    bgfx::setDebug(BGFX_DEBUG_NONE);
    bgfx::setViewClear(0, BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH, 0x000000ff, 1.0f, 0);

    return true;
}

void BgfxContext::resize(SDL_Window *pWindow, int windowWidth, int windowHeight) const
{
    if (!m_isInitialized || windowWidth <= 0 || windowHeight <= 0)
    {
        return;
    }

#if defined(__ANDROID__)
    // Foreground transitions can replace the native surface without resizing it.
    bgfx::setPlatformData(resolvePlatformData(pWindow));
#else
    static_cast<void>(pWindow);
#endif

    bgfx::reset(
        static_cast<uint32_t>(windowWidth),
        static_cast<uint32_t>(windowHeight),
        bgfxResetFlags(m_verticalSync, m_maxAnisotropy));
}

void BgfxContext::shutdown()
{
    if (!m_isInitialized)
    {
        return;
    }

    if (g_retainedTextureReleaseHook != nullptr)
    {
        void (*hook)() = g_retainedTextureReleaseHook;
        g_retainedTextureReleaseHook = nullptr;
        hook();
    }
    if (g_retainedProgramReleaseHook != nullptr)
    {
        void (*hook)() = g_retainedProgramReleaseHook;
        g_retainedProgramReleaseHook = nullptr;
        hook();
    }
    g_retainedPrograms.clear();
    bgfx::shutdown();
#if defined(__APPLE__)
    if (m_pMetalView != nullptr)
    {
        SDL_Metal_DestroyView(m_pMetalView);
        m_pMetalView = nullptr;
    }
#endif
    m_isInitialized = false;
    m_verticalSync = false;
    m_maxAnisotropy = 1;
    m_rendererType = bgfx::RendererType::Noop;
    g_bgfxInitialized = false;
}

bool BgfxContext::isInitialized() const
{
    return m_isInitialized;
}

bool BgfxContext::isBgfxInitialized()
{
    return g_bgfxInitialized;
}

void BgfxContext::retainProgramHandle(bgfx::ProgramHandle handle)
{
    if (bgfx::isValid(handle))
    {
        g_retainedPrograms.insert(handle.idx);
    }
}

bool BgfxContext::releaseProgramHandle(bgfx::ProgramHandle handle)
{
    if (!bgfx::isValid(handle))
    {
        return false;
    }
    if (g_retainedPrograms.find(handle.idx) != g_retainedPrograms.end())
    {
        // The cache still owns it; the next load looks it up by shader pair and reuses the compiled program.
        return true;
    }
    bgfx::destroy(handle);
    return false;
}

void BgfxContext::setRetainedProgramReleaseHook(void (*hook)())
{
    g_retainedProgramReleaseHook = hook;
}

void BgfxContext::setRetainedTextureReleaseHook(void (*hook)())
{
    g_retainedTextureReleaseHook = hook;
}

bgfx::RendererType::Enum BgfxContext::getRendererType() const
{
    return m_rendererType;
}

std::optional<BgfxContext::ScreenshotCapture> BgfxContext::consumeScreenshot(const std::string &token)
{
    std::scoped_lock lock(g_screenshotMutex);

    const auto found = std::find_if(g_screenshotCaptures.begin(), g_screenshotCaptures.end(),
        [&token](const ScreenshotCapture &capture) { return capture.token == token; });

    if (found == g_screenshotCaptures.end())
    {
        return std::nullopt;
    }

    std::optional<ScreenshotCapture> capture = std::move(*found);
    g_screenshotCaptures.erase(found);
    return capture;
}

#if defined(OPENYAMM_SWITCH)
// Called from bgfx's GL_CHECK macro (see the patch): one call per failed GL call, at the point the error is read.
extern "C" void openyammSwitchGlErrorRecord(unsigned int error)
{
    g_glErrorCount.fetch_add(1, std::memory_order_relaxed);
    g_lastGlErrorCode.store(error, std::memory_order_relaxed);
}

uint64_t glErrorCount()
{
    return g_glErrorCount.load(std::memory_order_relaxed);
}

unsigned int lastGlErrorCode()
{
    return g_lastGlErrorCode.load(std::memory_order_relaxed);
}

void reportGlErrors(const char *pContext)
{
    std::cerr << "[gl] " << (pContext != nullptr ? pContext : "?")
              << " errors=" << glErrorCount()
              << " last=0x" << std::hex << lastGlErrorCode() << std::dec << '\n';
}
#endif

bgfx::PlatformData BgfxContext::resolvePlatformData(SDL_Window *pWindow)
{
    bgfx::PlatformData platformData = {};

    if (pWindow == nullptr)
    {
        return platformData;
    }

    // Platforms SDL cannot describe through window properties answer first: bgfx treats a null nwh as headless, and a
    // headless init with a non-zero resolution fails outright (the Switch's "bgfx::init failed." with no explanation).
    if (g_nativeWindowResolver != nullptr)
    {
        const NativeWindowHandle handle = g_nativeWindowResolver(pWindow);

        if (handle.window != nullptr)
        {
            platformData.ndt = handle.display;
            platformData.nwh = handle.window;
            platformData.type = bgfx::NativeWindowHandleType::Default;
            return platformData;
        }
    }

    const SDL_PropertiesID windowProperties = SDL_GetWindowProperties(pWindow);

    if (windowProperties == 0)
    {
        return platformData;
    }

#if defined(SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER)
    void *pAndroidWindow = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);

    if (pAndroidWindow != nullptr)
    {
        platformData.nwh = pAndroidWindow;
        platformData.type = bgfx::NativeWindowHandleType::Default;
        return platformData;
    }
#endif

    void *pWaylandDisplay = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    void *pWaylandSurface = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);

    if (pWaylandDisplay != nullptr && pWaylandSurface != nullptr)
    {
        platformData.ndt = pWaylandDisplay;
        platformData.nwh = pWaylandSurface;
        platformData.type = bgfx::NativeWindowHandleType::Wayland;
        return platformData;
    }

    void *pX11Display = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
    const Sint64 x11WindowNumber = SDL_GetNumberProperty(windowProperties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);

    if (pX11Display != nullptr && x11WindowNumber != 0)
    {
        platformData.ndt = pX11Display;
        platformData.nwh = reinterpret_cast<void *>(static_cast<uintptr_t>(x11WindowNumber));
        platformData.type = bgfx::NativeWindowHandleType::Default;
        return platformData;
    }

    void *pWin32Handle = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);

    if (pWin32Handle != nullptr)
    {
        platformData.nwh = pWin32Handle;
        platformData.type = bgfx::NativeWindowHandleType::Default;
        return platformData;
    }

    void *pCocoaWindow = SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);

    if (pCocoaWindow != nullptr)
    {
        platformData.nwh = pCocoaWindow;
        platformData.type = bgfx::NativeWindowHandleType::Default;
        return platformData;
    }

    return platformData;
}
}
