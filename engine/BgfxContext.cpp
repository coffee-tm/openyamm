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
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <optional>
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

#if defined(OPENYAMM_SWITCH)
// Written from the renderer thread when a GL call fails, read from the game thread right after it submits the call.
// Relaxed ordering is enough: the caller only asks whether the count moved while its own call was on the wire, and
// the counter is a diagnostic, not a synchronisation point.
std::atomic<uint64_t> g_glErrorCount{0};
std::atomic<unsigned int> g_lastGlErrorCode{0};
// How many create calls reported a failure, and how many of those were printed. A pool with no room fails every
// allocation in the frame; the first dozen say what the shape of the failure is, the rest are the same line again.
std::atomic<uint64_t> g_allocFailureReports{0};
// The create calls that failed with GL_OUT_OF_MEMORY specifically. The upload path reads this after a frame to learn
// that the pool refused something, and stops asking for blocks that size - a texture upload cannot ask synchronously,
// because bgfx runs the GL call on its own thread.
std::atomic<uint64_t> g_allocOutOfMemoryReports{0};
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

    void traceVargs(const char *pFilePath, uint16_t line, const char *pFormat, va_list argList) override
    {
        // One line, one write. This used to be two - the prefix, then the body - and bgfx traces the renderer from its
        // own thread while the game logs from the main one: the two writes could have another thread's line between
        // them, and the last log came back with a texture line whose prefix had been overwritten by the line that
        // followed it, and one truncated to "src/renderer_gl.cpp:6161]". A single call into stdio on an unbuffered
        // stream is a single write, so a line can no longer be split.
        char text[768];
        const int prefix = std::snprintf(text, sizeof(text), "bgfx trace [%s:%u] ",
                                         pFilePath != nullptr ? pFilePath : "?", line);

        if (prefix <= 0)
        {
            return;
        }

        size_t length = size_t(prefix) < sizeof(text) ? size_t(prefix) : sizeof(text) - 1;

        if (length + 1 < sizeof(text))
        {
            const int body = std::vsnprintf(text + length, sizeof(text) - length, pFormat, argList);

            if (body > 0)
            {
                const size_t room = sizeof(text) - length - 1;
                length += size_t(body) < room ? size_t(body) : room;
            }
        }

        // The card as well as the colouring: the renderer's last GL call is the one worth having when a frame dies.
        CrashLog::append(text, length);
        std::fprintf(stderr, "%s", text);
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

    uint32_t cacheReadSize(uint64_t) override
    {
        return 0;
    }

    bool cacheRead(uint64_t, void *, uint32_t) override
    {
        return false;
    }

    void cacheWrite(uint64_t, const void *, uint32_t) override
    {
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
// Per-phase GL timings from bgfx's render thread (see bgfx-gl-phase-trace.patch and OPENYAMM_SWITCH_GL_PHASE_TRACE).
// The render thread fills this fixed table and the game thread reads it after bgfx::frame() returns, so attributing
// a slow loading frame costs eight slots of five uint64_t and two clock reads per create/update - no allocation, no
// growing log. Slot order matches openyamm_gl_phase::Enum in renderer_gl.h:
// texc, texu, bufc, bufu, shd, prg, sub, flip.
// The allocation trace's anchor is in SwitchAllocTrace.cpp. Declared weak so builds without it still link; the
// offsets printed by the trace hooks below are compatible with [alloc]'s because both subtract the same anchor.
extern "C" __attribute__((weak)) void openyammAllocTraceAnchor();

namespace
{
struct GlPhaseSlot
{
    uint64_t nanoseconds;
    uint64_t count;
    uint64_t bytes;
    uint64_t maxNanoseconds;
    uint64_t maxBytes;
};

GlPhaseSlot g_glPhaseSlots[8] = {};
// The same fields for one frame only: cleared at the top of bgfx's render loop (bgfx.cpp) and copied to
// g_glPhaseLastFrame when that iteration ends, so the game thread reads what this frame did instead of the delta
// between two prints (which also counted every play frame in between).
GlPhaseSlot g_glPhaseFrame[8] = {};
GlPhaseSlot g_glPhaseLastFrame[8] = {};
std::atomic<uint32_t> g_glPhaseFrameSeq{0};

// Last known caller of bgfx's createTexture* API, keyed by texture handle index: the GL object is created later on
// the render thread, where the game call site is no longer on the stack. Fixed ring, no allocation; a miss only
// prints caller 0.
constexpr size_t kTexTraceSlots = 1024;
uint16_t g_texTraceIdx[kTexTraceSlots] = {};
uintptr_t g_texTraceCaller[kTexTraceSlots] = {};

// Per-call-site totals for the vertex/index buffer API, which is what keeps creating and destroying 4-8 MB dynamic
// buffers each frame. Small linear table: there are only a handful of call sites, and 46k lookups over minutes cost
// nothing next to a GL call.
constexpr size_t kBufTraceSlots = 64;
struct BufTraceSlot
{
    uintptr_t caller;
    uint64_t createCount;
    uint64_t createBytes;
    uint64_t maxBytes;
    uint64_t destroyCount;
    uint32_t kind;
    uint32_t reserved;
};
BufTraceSlot g_bufTraceSlots[kBufTraceSlots] = {};

// 194: texture lifecycle per creating call site. The game-thread table above already remembers which createTexture
// call owns each handle index; these two fixed tables add the dimensions the GL backend settled on and count each
// destroy, so the log can say whether the big HUD textures are still resident or are rebuilt on every UI open.
constexpr size_t kTexHandleSlots = 4096;
struct TexHandleSlot
{
    uint32_t kb;
    uint16_t idx;
    uint8_t callerSlot;
    uint8_t used;
};
TexHandleSlot g_texHandleSlots[kTexHandleSlots] = {};

constexpr size_t kTexCallerSlots = 32;
struct TexCallerSlot
{
    uintptr_t caller;
    uint64_t created;
    uint64_t destroyed;
    uint64_t liveKb;
    uint64_t createdKb;
    uint32_t maxDim;
    uint32_t reserved;
};
TexCallerSlot g_texCallerSlots[kTexCallerSlots] = {};

// 194: transient vertex/index buffers. bgfx's GL backend rebuilds the whole transient buffer (glBufferData with NULL
// on a fresh GL buffer) each submit when the frame used it, and the capacity is fixed (6 MB / 2 MB by default), so
// every rendered frame frees and allocates a 6 MB driver BO even when a frame uses 150 KB. These counters measure
// the churn per frame, the capacity, and which game call sites put data into the transient buffer.
struct TransientFrameSlot
{
    uint64_t calls;
    uint64_t usedBytes;
    uint64_t capacityBytes;
    uint64_t maxUsedBytes;
};
TransientFrameSlot g_transientFrame[2] = {};
TransientFrameSlot g_transientLastFrame[2] = {};
uint64_t g_discardCount[2] = {};
uint64_t g_discardBytes[2] = {};
uint64_t g_transientFrameCount = 0;

constexpr size_t kTransientCallerSlots = 32;
struct TransientCallerSlot
{
    uintptr_t caller;
    uint64_t count;
    uint64_t bytes;
    uint64_t maxBytes;
    uint32_t kind;
    uint32_t reserved;
};
TransientCallerSlot g_transientCallerSlots[kTransientCallerSlots] = {};

constexpr size_t kUpdateCallerSlots = 32;
struct UpdateCallerSlot
{
    uintptr_t caller;
    uint64_t count;
    uint64_t bytes;
    uint64_t maxBytes;
    uint32_t kind;
    uint32_t reserved;
};
UpdateCallerSlot g_updateCallerSlots[kUpdateCallerSlots] = {};

} // namespace

extern "C" void openyammSwitchGlPhaseFrameBegin()
{
    for (int ii = 0; ii < 8; ++ii)
    {
        g_glPhaseFrame[ii] = GlPhaseSlot{};
    }
    for (int ii = 0; ii < 2; ++ii)
    {
        g_transientFrame[ii] = TransientFrameSlot{};
    }
}

extern "C" void openyammSwitchGlPhaseFrameEnd()
{
    const uint32_t seq = g_glPhaseFrameSeq.load(std::memory_order_relaxed);
    g_glPhaseFrameSeq.store(seq + 1, std::memory_order_release);
    for (int ii = 0; ii < 8; ++ii)
    {
        g_glPhaseLastFrame[ii] = g_glPhaseFrame[ii];
    }
    g_glPhaseFrameSeq.store(seq + 2, std::memory_order_release);

    for (int ii = 0; ii < 2; ++ii)
    {
        g_transientLastFrame[ii] = g_transientFrame[ii];
    }
    ++g_transientFrameCount;
    if (0 == (g_transientFrameCount & 511u))
    {
        // One line per 512 rendered frames: enough to see the steady-state transient footprint and the
        // destroy/recreate count that keeps the 6 MB BO on the move.
        std::fprintf(stdout,
            "[transient] frames=%llu vb_kb=%llu vb_cap_kb=%llu ib_kb=%llu ib_cap_kb=%llu "
            "discard_vb=%llu discard_ib=%llu discard_mb=%llu\n",
            static_cast<unsigned long long>(g_transientFrameCount),
            static_cast<unsigned long long>(g_transientFrame[0].usedBytes >> 10),
            static_cast<unsigned long long>(g_transientFrame[0].capacityBytes >> 10),
            static_cast<unsigned long long>(g_transientFrame[1].usedBytes >> 10),
            static_cast<unsigned long long>(g_transientFrame[1].capacityBytes >> 10),
            static_cast<unsigned long long>(g_discardCount[0]),
            static_cast<unsigned long long>(g_discardCount[1]),
            static_cast<unsigned long long>((g_discardBytes[0] + g_discardBytes[1]) >> 20));
        std::fflush(stdout);
    }
}

extern "C" uintptr_t openyammSwitchTraceOff(uintptr_t pc)
{
    const uintptr_t anchor = reinterpret_cast<uintptr_t>(&openyammAllocTraceAnchor);
    if (anchor == 0)
    {
        return pc;
    }
    return pc - anchor;
}

extern "C" void openyammSwitchTraceTextureApi(uint16_t idx, uintptr_t caller)
{
    const size_t slot = static_cast<size_t>(idx) & (kTexTraceSlots - 1);
    g_texTraceIdx[slot] = idx;
    g_texTraceCaller[slot] = caller;
}

extern "C" uintptr_t openyammSwitchTraceTextureCaller(uint16_t idx)
{
    const size_t slot = static_cast<size_t>(idx) & (kTexTraceSlots - 1);
    return g_texTraceIdx[slot] == idx ? g_texTraceCaller[slot] : 0;
}

extern "C" void openyammSwitchTraceBufferApi(uintptr_t caller, unsigned int kind, unsigned int isDestroy, uint64_t bytes)
{
    if (caller == 0)
    {
        return;
    }
    BufTraceSlot *pSlot = nullptr;
    for (size_t ii = 0; ii < kBufTraceSlots; ++ii)
    {
        if (g_bufTraceSlots[ii].caller == caller)
        {
            pSlot = &g_bufTraceSlots[ii];
            break;
        }
        if (pSlot == nullptr && g_bufTraceSlots[ii].caller == 0)
        {
            pSlot = &g_bufTraceSlots[ii];
        }
    }
    if (pSlot == nullptr)
    {
        return;
    }
    if (pSlot->caller == 0)
    {
        pSlot->caller = caller;
    }
    if (isDestroy != 0)
    {
        ++pSlot->destroyCount;
    }
    else
    {
        ++pSlot->createCount;
        pSlot->createBytes += bytes;
        if (bytes > pSlot->maxBytes)
        {
            pSlot->maxBytes = bytes;
        }
        pSlot->kind = kind;
    }
}

// Rows of six uint64_t: off, createCount, createKb, maxKb, destroyCount, kind; returns the number written.
extern "C" int openyammSwitchTraceBufferRead(uint64_t *pOut, int capacity)
{
    bool used[kBufTraceSlots] = {};
    if (capacity > 12)
    {
        capacity = 12;
    }
    int written = 0;
    while (written < capacity)
    {
        int best = -1;
        for (size_t ii = 0; ii < kBufTraceSlots; ++ii)
        {
            if (used[ii])
            {
                continue;
            }
            const BufTraceSlot &slot = g_bufTraceSlots[ii];
            if (slot.caller == 0 || (slot.createCount == 0 && slot.destroyCount == 0))
            {
                continue;
            }
            if (best < 0
            ||  slot.createBytes > g_bufTraceSlots[best].createBytes
            || (slot.createBytes == g_bufTraceSlots[best].createBytes
                && slot.createCount > g_bufTraceSlots[best].createCount))
            {
                best = static_cast<int>(ii);
            }
        }
        if (best < 0)
        {
            break;
        }
        used[best] = true;
        const BufTraceSlot &slot = g_bufTraceSlots[best];
        pOut[written * 6 + 0] = static_cast<uint64_t>(openyammSwitchTraceOff(slot.caller));
        pOut[written * 6 + 1] = slot.createCount;
        pOut[written * 6 + 2] = slot.createBytes >> 10;
        pOut[written * 6 + 3] = slot.maxBytes >> 10;
        pOut[written * 6 + 4] = slot.destroyCount;
        pOut[written * 6 + 5] = slot.kind;
        ++written;
    }
    return written;
}


// ---- 194 probes: transient buffers, buffer updates, texture lifecycle ----

extern "C" void openyammSwitchTraceTransientAlloc(uintptr_t caller, unsigned int kind, uint64_t bytes)
{
    if (caller == 0 || kind > 1)
    {
        return;
    }
    TransientCallerSlot *pSlot = nullptr;
    for (size_t ii = 0; ii < kTransientCallerSlots; ++ii)
    {
        if (g_transientCallerSlots[ii].caller == caller)
        {
            pSlot = &g_transientCallerSlots[ii];
            break;
        }
        if (pSlot == nullptr && g_transientCallerSlots[ii].caller == 0)
        {
            pSlot = &g_transientCallerSlots[ii];
        }
    }
    if (pSlot == nullptr)
    {
        return;
    }
    if (pSlot->caller == 0)
    {
        pSlot->caller = caller;
        pSlot->kind = kind;
    }
    ++pSlot->count;
    pSlot->bytes += bytes;
    if (bytes > pSlot->maxBytes)
    {
        pSlot->maxBytes = bytes;
    }
}

// Rows of five uint64_t: off, kind (0 tvb, 1 tib), count, total KB, max KB.
extern "C" int openyammSwitchTraceTransientCallerRead(uint64_t *pOut, int capacity)
{
    bool used[kTransientCallerSlots] = {};
    if (capacity > 8)
    {
        capacity = 8;
    }
    int written = 0;
    while (written < capacity)
    {
        int best = -1;
        for (size_t ii = 0; ii < kTransientCallerSlots; ++ii)
        {
            if (used[ii])
            {
                continue;
            }
            const TransientCallerSlot &slot = g_transientCallerSlots[ii];
            if (slot.caller == 0 || slot.count == 0)
            {
                continue;
            }
            if (best < 0 || slot.bytes > g_transientCallerSlots[best].bytes
            || (slot.bytes == g_transientCallerSlots[best].bytes
                && slot.count > g_transientCallerSlots[best].count))
            {
                best = static_cast<int>(ii);
            }
        }
        if (best < 0)
        {
            break;
        }
        used[best] = true;
        const TransientCallerSlot &slot = g_transientCallerSlots[best];
        pOut[written * 5 + 0] = static_cast<uint64_t>(openyammSwitchTraceOff(slot.caller));
        pOut[written * 5 + 1] = slot.kind;
        pOut[written * 5 + 2] = slot.count;
        pOut[written * 5 + 3] = slot.bytes >> 10;
        pOut[written * 5 + 4] = slot.maxBytes >> 10;
        ++written;
    }
    return written;
}

extern "C" void openyammSwitchTraceBufferUpdateApi(uintptr_t caller, unsigned int kind, uint64_t bytes)
{
    if (caller == 0)
    {
        return;
    }
    UpdateCallerSlot *pSlot = nullptr;
    for (size_t ii = 0; ii < kUpdateCallerSlots; ++ii)
    {
        if (g_updateCallerSlots[ii].caller == caller)
        {
            pSlot = &g_updateCallerSlots[ii];
            break;
        }
        if (pSlot == nullptr && g_updateCallerSlots[ii].caller == 0)
        {
            pSlot = &g_updateCallerSlots[ii];
        }
    }
    if (pSlot == nullptr)
    {
        return;
    }
    if (pSlot->caller == 0)
    {
        pSlot->caller = caller;
        pSlot->kind = kind;
    }
    ++pSlot->count;
    pSlot->bytes += bytes;
    if (bytes > pSlot->maxBytes)
    {
        pSlot->maxBytes = bytes;
    }
}

// Rows of five uint64_t: off, kind (0 vb, 1 ib, 2 dvb, 3 dib), count, total KB, max KB.
extern "C" int openyammSwitchTraceBufferUpdateRead(uint64_t *pOut, int capacity)
{
    bool used[kUpdateCallerSlots] = {};
    if (capacity > 8)
    {
        capacity = 8;
    }
    int written = 0;
    while (written < capacity)
    {
        int best = -1;
        for (size_t ii = 0; ii < kUpdateCallerSlots; ++ii)
        {
            if (used[ii])
            {
                continue;
            }
            const UpdateCallerSlot &slot = g_updateCallerSlots[ii];
            if (slot.caller == 0 || slot.count == 0)
            {
                continue;
            }
            if (best < 0 || slot.bytes > g_updateCallerSlots[best].bytes
            || (slot.bytes == g_updateCallerSlots[best].bytes
                && slot.count > g_updateCallerSlots[best].count))
            {
                best = static_cast<int>(ii);
            }
        }
        if (best < 0)
        {
            break;
        }
        used[best] = true;
        const UpdateCallerSlot &slot = g_updateCallerSlots[best];
        pOut[written * 5 + 0] = static_cast<uint64_t>(openyammSwitchTraceOff(slot.caller));
        pOut[written * 5 + 1] = slot.kind;
        pOut[written * 5 + 2] = slot.count;
        pOut[written * 5 + 3] = slot.bytes >> 10;
        pOut[written * 5 + 4] = slot.maxBytes >> 10;
        ++written;
    }
    return written;
}

// Called from RendererContextGL::submit for each transient upload it is about to do.
extern "C" void openyammSwitchTraceTransientFrame(unsigned int kind, uint32_t usedBytes, uint32_t capacityBytes)
{
    if (kind > 1)
    {
        return;
    }
    TransientFrameSlot &slot = g_transientFrame[kind];
    ++slot.calls;
    slot.usedBytes += usedBytes;
    if (usedBytes > slot.maxUsedBytes)
    {
        slot.maxUsedBytes = usedBytes;
    }
    if (capacityBytes > slot.capacityBytes)
    {
        slot.capacityBytes = capacityBytes;
    }
}

// Called from the discard path of VertexBufferGL/IndexBufferGL::update: that is where the GL buffer is destroyed
// and recreated at full capacity.
extern "C" void openyammSwitchTraceBufferDiscard(unsigned int kind, uint32_t bytes)
{
    if (kind > 1)
    {
        return;
    }
    ++g_discardCount[kind];
    g_discardBytes[kind] += bytes;
}

// Twelve uint64_t: for kind 0/1 (vb, ib) of the last frame: calls, used KB, capacity KB, max used KB; then discard
// totals: vb count, vb KB, ib count, ib KB.
extern "C" void openyammSwitchTraceTransientRead(uint64_t *pOut)
{
    for (int ii = 0; ii < 2; ++ii)
    {
        const TransientFrameSlot &slot = g_transientLastFrame[ii];
        pOut[ii * 4 + 0] = slot.calls;
        pOut[ii * 4 + 1] = slot.usedBytes >> 10;
        pOut[ii * 4 + 2] = slot.capacityBytes >> 10;
        pOut[ii * 4 + 3] = slot.maxUsedBytes >> 10;
    }
    pOut[8] = g_discardCount[0];
    pOut[9] = g_discardBytes[0] >> 10;
    pOut[10] = g_discardCount[1];
    pOut[11] = g_discardBytes[1] >> 10;
}

// Called from RendererContextGL::createTexture after the GL texture was built: dimensions are the ones bgfx
// actually allocated, caller is the game call site that asked for it.
extern "C" void openyammSwitchTraceTextureCreated(uint16_t idx, uintptr_t caller, uint32_t width, uint32_t height,
    uint32_t layers, uint32_t mips)
{
    int callerSlot = -1;
    if (caller != 0)
    {
        for (size_t ii = 0; ii < kTexCallerSlots; ++ii)
        {
            if (g_texCallerSlots[ii].caller == caller)
            {
                callerSlot = static_cast<int>(ii);
                break;
            }
        }
        if (callerSlot < 0)
        {
            for (size_t ii = 0; ii < kTexCallerSlots; ++ii)
            {
                if (g_texCallerSlots[ii].caller == 0)
                {
                    g_texCallerSlots[ii].caller = caller;
                    callerSlot = static_cast<int>(ii);
                    break;
                }
            }
        }
    }

    uint64_t bytes = uint64_t(width) * uint64_t(height) * uint64_t(layers != 0 ? layers : 1u) * 4u;
    if (mips > 1u)
    {
        bytes += bytes / 3u;
    }
    const uint32_t kb = static_cast<uint32_t>(bytes >> 10);

    const size_t slotIndex = static_cast<size_t>(idx) & (kTexHandleSlots - 1);
    TexHandleSlot &handle = g_texHandleSlots[slotIndex];
    if (handle.used && handle.idx == idx && handle.callerSlot != 0)
    {
        // Same handle index created again without a matching destroy: retract it from the old call site.
        TexCallerSlot &old = g_texCallerSlots[handle.callerSlot - 1];
        ++old.destroyed;
        old.liveKb = old.liveKb >= handle.kb ? old.liveKb - handle.kb : 0;
    }
    handle.kb = kb;
    handle.idx = idx;
    handle.callerSlot = static_cast<uint8_t>(callerSlot >= 0 ? callerSlot + 1 : 0);
    handle.used = 1;

    if (callerSlot >= 0)
    {
        TexCallerSlot &slot = g_texCallerSlots[callerSlot];
        ++slot.created;
        slot.liveKb += kb;
        slot.createdKb += kb;
        const uint32_t dim = width > height ? width : height;
        if (dim > slot.maxDim)
        {
            slot.maxDim = dim;
        }
    }
}

extern "C" void openyammSwitchTraceTextureDestroyed(uint16_t idx)
{
    TexHandleSlot &handle = g_texHandleSlots[static_cast<size_t>(idx) & (kTexHandleSlots - 1)];
    if (!handle.used || handle.idx != idx)
    {
        return;
    }
    handle.used = 0;
    if (handle.callerSlot != 0)
    {
        TexCallerSlot &slot = g_texCallerSlots[handle.callerSlot - 1];
        ++slot.destroyed;
        slot.liveKb = slot.liveKb >= handle.kb ? slot.liveKb - handle.kb : 0;
    }
}

// Rows of seven uint64_t: off, created, destroyed, live, live KB, created KB, max dimension. Sorted by live KB.
extern "C" int openyammSwitchTraceTextureCallerRead(uint64_t *pOut, int capacity)
{
    bool used[kTexCallerSlots] = {};
    if (capacity > 8)
    {
        capacity = 8;
    }
    int written = 0;
    while (written < capacity)
    {
        int best = -1;
        for (size_t ii = 0; ii < kTexCallerSlots; ++ii)
        {
            if (used[ii])
            {
                continue;
            }
            const TexCallerSlot &slot = g_texCallerSlots[ii];
            if (slot.caller == 0 || (slot.created == 0 && slot.destroyed == 0))
            {
                continue;
            }
            if (best < 0 || slot.liveKb > g_texCallerSlots[best].liveKb
            || (slot.liveKb == g_texCallerSlots[best].liveKb && slot.createdKb > g_texCallerSlots[best].createdKb))
            {
                best = static_cast<int>(ii);
            }
        }
        if (best < 0)
        {
            break;
        }
        used[best] = true;
        const TexCallerSlot &slot = g_texCallerSlots[best];
        const uint64_t live = slot.created >= slot.destroyed ? slot.created - slot.destroyed : 0;
        pOut[written * 7 + 0] = static_cast<uint64_t>(openyammSwitchTraceOff(slot.caller));
        pOut[written * 7 + 1] = slot.created;
        pOut[written * 7 + 2] = slot.destroyed;
        pOut[written * 7 + 3] = live;
        pOut[written * 7 + 4] = slot.liveKb;
        pOut[written * 7 + 5] = slot.createdKb;
        pOut[written * 7 + 6] = slot.maxDim;
        ++written;
    }
    return written;
}

// The monotonic tick SDL already maintains for the game thread's own timestamps; one clock for both sides.
extern "C" uint64_t openyammSwitchGlPhaseNowNs()
{
    return static_cast<uint64_t>(SDL_GetTicksNS());
}

extern "C" void openyammSwitchGlPhaseAdd(int phase, uint64_t nanoseconds, uint64_t bytes)
{
    if (phase < 0 || phase >= 8)
    {
        return;
    }

    GlPhaseSlot &slot = g_glPhaseSlots[phase];
    slot.nanoseconds += nanoseconds;
    ++slot.count;
    slot.bytes += bytes;

    if (nanoseconds > slot.maxNanoseconds)
    {
        slot.maxNanoseconds = nanoseconds;
        slot.maxBytes = bytes;
    }

    GlPhaseSlot &frame = g_glPhaseFrame[phase];
    frame.nanoseconds += nanoseconds;
    ++frame.count;
    frame.bytes += bytes;
    if (nanoseconds > frame.maxNanoseconds)
    {
        frame.maxNanoseconds = nanoseconds;
        frame.maxBytes = bytes;
    }
}

// Five uint64_t per phase: total ns, calls, bytes, and the worst single call's ns and bytes.
extern "C" void openyammSwitchGlPhaseRead(uint64_t *pOut)
{
    for (int ii = 0; ii < 8; ++ii)
    {
        pOut[ii * 5 + 0] = g_glPhaseSlots[ii].nanoseconds;
        pOut[ii * 5 + 1] = g_glPhaseSlots[ii].count;
        pOut[ii * 5 + 2] = g_glPhaseSlots[ii].bytes;
        pOut[ii * 5 + 3] = g_glPhaseSlots[ii].maxNanoseconds;
        pOut[ii * 5 + 4] = g_glPhaseSlots[ii].maxBytes;
    }
}

// Same layout, but only the most recently completed render-loop iteration.
extern "C" void openyammSwitchGlPhaseFrameRead(uint64_t *pOut)
{
    for (int ii = 0; ii < 40; ++ii)
    {
        pOut[ii] = 0;
    }
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const uint32_t seq = g_glPhaseFrameSeq.load(std::memory_order_acquire);
        if (0 != (seq & 1u))
        {
            continue;
        }
        for (int ii = 0; ii < 8; ++ii)
        {
            pOut[ii * 5 + 0] = g_glPhaseLastFrame[ii].nanoseconds;
            pOut[ii * 5 + 1] = g_glPhaseLastFrame[ii].count;
            pOut[ii * 5 + 2] = g_glPhaseLastFrame[ii].bytes;
            pOut[ii * 5 + 3] = g_glPhaseLastFrame[ii].maxNanoseconds;
            pOut[ii * 5 + 4] = g_glPhaseLastFrame[ii].maxBytes;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_glPhaseFrameSeq.load(std::memory_order_acquire) == seq)
        {
            return;
        }
    }
}

// Called from bgfx's GL_CHECK macro (see the patch): one call per failed GL call, at the point the error is read.
extern "C" void openyammSwitchGlErrorRecord(unsigned int error, const char *pCall)
{
    g_glErrorCount.fetch_add(1, std::memory_order_relaxed);
    g_lastGlErrorCode.store(error, std::memory_order_relaxed);
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    // 0x505 is the only GL error that poisons everything after it: the driver keeps answering it for later allocations,
    // so the count alone cannot tell one failed texture from a load that never recovered. Recording the first one with
    // both halves of the pool is what separates "the pool was full" from "one allocation was too large".
    //
    // pCall is the GL call bgfx ran, and it is what says which of the two happened: a 4096x4096 upload failing means
    // the pool had no room for that one, a glBufferData of a few hundred bytes failing means it had no room at all.
    if (error == 0x505u)
    {
        SwitchProbe::noteGlOutOfMemory(pCall);
    }
#endif
}

// Called from the guards the bgfx-switch-alloc-guard patch puts around the create calls: one call per create that came
// back with an error, at the only place that still knows what was asked for. It counts as a GL error for the frame (the
// caller sees one too), but it is reported on its own line because it carries the size and the pool readings.
extern "C" void openyammSwitchAllocFailure(const char *pWhat, unsigned int a, unsigned int b, unsigned int error)
{
    g_glErrorCount.fetch_add(1, std::memory_order_relaxed);
    g_lastGlErrorCode.store(error, std::memory_order_relaxed);
    if (error == 0x505u)
    {
        g_allocOutOfMemoryReports.fetch_add(1, std::memory_order_relaxed);
    }
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    if (error == 0x505u)
    {
        // This is the report that knows which allocation failed, so the one-shot [gl-oom] line gets a real call name
        // instead of the "sampled" the release build's 256-call probe can only offer.
        SwitchProbe::noteGlOutOfMemory(pWhat);
    }
#endif
    if (g_allocFailureReports.fetch_add(1, std::memory_order_relaxed) < 12)
    {
        std::cout << "[gl-alloc] what=" << (pWhat != nullptr ? pWhat : "?")
                  << " a=" << a << " b=" << b
                  << " err=0x" << std::hex << error << std::dec;
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        // The allocator's own ledger next to the size that failed is the reading that separates "no room at all" from
        // "1.8 GB free, in pieces too small": the fractional free space is what a fragmented pool looks like, and the
        // fix for it is not the one a full pool needs.
        SwitchProbe::printHeapLedger();
        std::cout << " heap_mb=" << (SwitchProbe::cpuHeapBytes() >> 20)
                  << " gputex_mb=" << (SwitchProbe::driverTextureBytes() >> 20);

        // The same failure into fail.log: with [logging] off the stdout above goes nowhere, and this is the one place
        // that still knows what was asked for. The size is what tells a pool with no room at all apart from a request
        // larger than any free block - the two need different fixes, and telling them apart from totals is impossible.
        char allocationFailure[256];
        std::snprintf(allocationFailure, sizeof(allocationFailure),
            "[fail] gl alloc %s failed: a=%u b=%u err=0x%x gputex_mb=%llu heap_mb=%llu\n",
            pWhat != nullptr ? pWhat : "?", a, b, error,
            static_cast<unsigned long long>(SwitchProbe::driverTextureBytes() >> 20),
            static_cast<unsigned long long>(SwitchProbe::cpuHeapBytes() >> 20));
        OpenYAMM::Engine::CrashLog::noteFailure(allocationFailure);
#endif
        std::cout << '\n' << std::flush;
    }
}

uint64_t glErrorCount()
{
    return g_glErrorCount.load(std::memory_order_relaxed);
}

unsigned int lastGlErrorCode()
{
    return g_lastGlErrorCode.load(std::memory_order_relaxed);
}

uint64_t glAllocOutOfMemoryCount()
{
#if defined(OPENYAMM_SWITCH)
    return g_allocOutOfMemoryReports.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

void reportGlErrors(const char *pContext)
{
    std::cerr << "[gl] " << (pContext != nullptr ? pContext : "?")
              << " errors=" << glErrorCount()
              << " last=0x" << std::hex << lastGlErrorCode() << std::dec;
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    // Split out of the total: a run that reports 30 000 errors is a run where the first 0x505 took the driver with it,
    // and how many of them were that one code says so.
    if (SwitchProbe::glOutOfMemoryCount() != 0)
    {
        std::cerr << " oom=" << SwitchProbe::glOutOfMemoryCount()
                  << " oom_first_ms=" << SwitchProbe::firstGlOutOfMemoryMilliseconds()
                  << " oom_gputex_mb=" << (SwitchProbe::firstGlOutOfMemoryTextureBytes() >> 20);
    }
    if (g_allocFailureReports.load(std::memory_order_relaxed) != 0)
    {
        std::cerr << " alloc_fail=" << g_allocFailureReports.load(std::memory_order_relaxed);
    }
#endif
    std::cerr << '\n';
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
