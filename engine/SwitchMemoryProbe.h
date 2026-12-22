#pragma once

#include "engine/Diagnostics.h"
#include "engine/SwitchTrace.h"

// Switch bring-up diagnostics. Remove together with OPENYAMM_SWITCH_TRACE.
//
// The console has no swap file and the driver hands out one shared pool of RAM for both the CPU heap and every
// texture it uploads, so a map that fits on a desktop can starve the GPU here. These helpers count what the engine
// asks the driver to hold and report which applet the game is running in, because that decides the ceiling: a
// library applet (hbmenu started from the album) gets a few hundred megabytes, a title-takeover launch gets several
// gigabytes.
//
// Everything here is behind OPENYAMM_SWITCH, which the build sets for the whole tree, and behind OPENYAMM_SWITCH_TRACE,
// which is off in a shipping build (see SwitchTrace.h). Only the applet query needs libnx, and it is optional: the
// counters must report even if <switch.h> is unreachable from this translation unit.

#if defined(OPENYAMM_SWITCH) && (OPENYAMM_SWITCH_TRACE || OPENYAMM_SWITCH_MEMORY_REPORT)

#define OPENYAMM_SWITCH_MEMORY_PROBE 1

#if defined(__has_include)
#if __has_include(<switch.h>)
#include <switch.h>
#include <pthread.h>
#define OPENYAMM_SWITCH_APPLET_KIND 1
#endif
#endif

#endif

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>

namespace OpenYAMM::Engine::SwitchProbe
{
// Bytes of texture data handed to bgfx since startup. Not a driver reading: it counts what the engine asked for,
// which is what a budget would have to cap.
inline uint64_t &uploadedTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline uint64_t &uploadedTextureCount()
{
    static uint64_t count = 0;
    return count;
}

// What the driver is still holding, as bgfx counts it (textures created minus destroyed, a compressed texture charged
// at its uncompressed equivalent). It is copied here once per frame instead of being read through bgfx::getStats() at
// every report, because <bgfx/bgfx.h> is pulled into half the tree and a breadcrumb must not need it. The pool matters
// because the console gives the CPU heap and every texture the same memory, and a load that dies with
// GL_OUT_OF_MEMORY dies because this number had nowhere to go - see [world] lines around a world switch.
inline uint64_t &driverTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline void noteTextureUpload(uint64_t bytes)
{
    uploadedTextureBytes() += bytes;
    ++uploadedTextureCount();
}

// One line per upload, so the last line before a GL_OUT_OF_MEMORY abort names the texture that did not fit and how
// much was already resident. Printing lives here rather than at the call sites: they do not all include <iostream>.
//
// dt_ms is the time since the previous upload, which is the price of that one texture: read, decode and the driver's
// upload all happen between two of these lines, so the interval attributes a load's textures without a timer at every
// call site. A load that spends its time uploading says so here; one that does not leaves the intervals small.
inline void reportTexture(const char *pWhat, uint64_t width, uint64_t height, uint64_t levels, uint64_t bytes)
{
    // [logging] enabled=false switches the probe off, not just its write: a player who turns logging off does not pay
    // for the clock read or the formatting either.
    if (!diagnosticsEnabled())
    {
        return;
    }

    static uint64_t lastUploadNanoseconds = 0;
    const uint64_t nowNanoseconds =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t sincePreviousMilliseconds =
        lastUploadNanoseconds == 0 ? 0 : (nowNanoseconds - lastUploadNanoseconds) / 1000000;
    lastUploadNanoseconds = nowNanoseconds;

    noteTextureUpload(bytes);
    std::cout << "[tex] " << pWhat << ' ' << width << 'x' << height
              << " levels=" << levels << " bytes=" << bytes
              << " dt_ms=" << sincePreviousMilliseconds
              << " texbytes=" << uploadedTextureBytes() << std::endl;
}

// What the console charges this process right now, and the ceiling it was given. Texture data handed to bgfx counts
// against the same pool as the CPU heap, so reading this at each load stage says whether the map is brushing the
// ceiling or has room to spare.
inline uint64_t processMemoryUsed()
{
    if (!diagnosticsEnabled())
    {
        return 0;
    }
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    uint64_t value = 0;
    if (R_SUCCEEDED(svcGetInfo(&value, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)))
    {
        return value;
    }
#endif
    return 0;
}

inline uint64_t processMemoryTotal()
{
    if (!diagnosticsEnabled())
    {
        return 0;
    }
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    uint64_t value = 0;
    if (R_SUCCEEDED(svcGetInfo(&value, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)))
    {
        return value;
    }
#endif
    return 0;
}

// The stack pointer, so a stage that reports "before" and "after" also shows how deep the call chain already sat. A
// stack that has run into its guard page jumps to zero; a 0x4 program counter with nothing mapped around SP is the
// same failure, and only the number says which of the two it was.
inline uintptr_t stackPointer()
{
#if defined(__aarch64__)
    uintptr_t pointer = 0;
    __asm__ volatile("mov %0, sp" : "=r"(pointer));
    return pointer;
#else
    return 0;
#endif
}

// One breadcrumb per load stage: memory in use, textures resident, and where the stack sits. The load of a map
// happens inside a single frame, so when it dies there is no "[swap]" line to fall back on and the last breadcrumb
// is the only thing that names the stage.
// Per-pass breadcrumbs cost a line each, and the passes run every frame; a map load is the one frame worth
// tracing. OutdoorGameView opens this for the frames it spends loading and the passes report only then.
inline bool &passTraceEnabled()
{
    static bool enabled = false;
    return enabled;
}

// A crash whose stack pointer is nowhere near the one the breadcrumbs printed happened on another thread, and that is
// the difference between "the game's own call chain is too deep" and "a helper thread died while the game waited on
// it". The id is printed with every stage so the two can be compared.
inline uintptr_t threadId()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    // A C-style cast on purpose: which <pthread.h> wins depends on include order, and the two ports disagree on
    // whether pthread_t is a struct pointer or an integer. static_cast compiles for only one of them.
    return (uintptr_t)pthread_self();
#else
    return 0;
#endif
}

// Frames to keep the "[swap] begin/end" trace open for. Set when the outdoor view finishes initializing: the crash
// comes after that point, so the frame that never prints its "end" is the frame that died.
inline int &frameTraceFramesLeft()
{
    static int frames = 0;
    return frames;
}

// Milliseconds since this counter was first touched. The log has more than one writer - bgfx traces from its own
// thread, the breadcrumbs here from the main thread - so the order two lines appear in says nothing about when they
// happened; against the card's block-buffered stdio it says even less. The number does, and it is what turns a wall of
// lines into a timeline. Relative, not wall clock: the origin is the first line that asked, which is early in startup.
inline uint64_t elapsedMilliseconds()
{
    if (!diagnosticsEnabled())
    {
        return 0;
    }
    static const auto origin = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - origin).count());
}

// The reading of the previous [stage] line, so each one also says what the step before it cost. A stage that reports
// dt_ms=11000 is the stage that took the time; the ones around it are innocent.
inline uint64_t &lastStageMilliseconds()
{
    static uint64_t milliseconds = 0;
    return milliseconds;
}

inline void reportStage(const char *pWhat)
{
    if (!diagnosticsEnabled())
    {
        return;
    }
    // The ceiling is fixed for the life of the process, and asking the kernel for it costs a system call per stage.
    static const uint64_t total = processMemoryTotal();
    const uint64_t nowMilliseconds = elapsedMilliseconds();
    const uint64_t sinceLastStageMilliseconds = nowMilliseconds - lastStageMilliseconds();
    lastStageMilliseconds() = nowMilliseconds;
    std::cout << "[stage] " << pWhat
              << " t_ms=" << nowMilliseconds
              << " dt_ms=" << sinceLastStageMilliseconds;
    if (total != 0)
    {
        std::cout << " used_mb=" << (processMemoryUsed() / (1024 * 1024))
                  << " total_mb=" << (total / (1024 * 1024));
    }
    std::cout << " texcount=" << uploadedTextureCount()
              << " texbytes=" << uploadedTextureBytes()
              // The driver-side pool, in the same units bgfx's own [GpuFrameResources] line prints. A stage that reports
              // the same gputex_mb before and after a load released nothing, which is the reading a world switch needs.
              << " gputex_mb=" << (driverTextureBytes() >> 20)
              << " sp=0x" << std::hex << static_cast<uint64_t>(stackPointer())
              << " tid=0x" << threadId() << std::dec
              << '\n';
    // stdio runs a block buffer (see EngineApplication::run), so a stage report is the flush point: a crash leaves
    // the last one on the card instead of losing everything since the buffer filled.
    std::fflush(stdout);
}

// [world] bracket around AssetFileSystem::switchActiveWorld: one line before the remount and one after, both naming
// the driver-side pool. The caller passes bgfx's live reading (it already includes <bgfx/bgfx.h>); this header keeps
// no renderer dependency, so a breadcrumb can be printed from anywhere. bgfx publishes that counter on submit, so
// both lines usually read the same number inside one frame - their job is to bracket the switch in the log. Whether
// the old world was released shows up in the [stage] gputex_mb of the following frames, not in this pair. Storing
// the reading also refreshes the per-frame copy, so a [stage] later in this frame does not print a stale pool.
inline void reportWorldSwitch(const char *pEvent, const char *pFromWorld, const char *pToWorld,
                              uint64_t liveTextureBytes)
{
    if (!diagnosticsEnabled())
    {
        return;
    }
    driverTextureBytes() = liveTextureBytes;
    std::cout << "[world] " << pEvent
              << " from=" << pFromWorld << " to=" << pToWorld
              << " gputex_bytes=" << liveTextureBytes
              << " texcount=" << uploadedTextureCount()
              << " texbytes=" << uploadedTextureBytes()
              << '\n' << std::flush;
}

inline const char *appletKind()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    switch (appletGetAppletType())
    {
    case AppletType_Application: return "application";
    case AppletType_SystemApplication: return "system-application";
    case AppletType_SystemApplet: return "system-applet";
    case AppletType_LibraryApplet: return "library-applet";
    case AppletType_OverlayApplet: return "overlay-applet";
    default: return "other";
    }
#else
    return "unknown";
#endif
}

// A pass breadcrumb that stays silent unless a load is in progress; see passTraceEnabled().
inline void reportPassStage(const char *pWhat)
{
    if (passTraceEnabled() && diagnosticsEnabled())
    {
        reportStage(pWhat);
    }
}
}

#endif
