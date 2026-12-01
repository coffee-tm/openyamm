#pragma once

// Switch bring-up diagnostics. Remove together with OPENYAMM_SWITCH_TRACE.
//
// The console has no swap file and the driver hands out one shared pool of RAM for both the CPU heap and every
// texture it uploads, so a map that fits on a desktop can starve the GPU here. These helpers count what the engine
// asks the driver to hold and report which applet the game is running in, because that decides the ceiling: a
// library applet (hbmenu started from the album) gets a few hundred megabytes, a title-takeover launch gets several
// gigabytes.
//
// Everything here is behind OPENYAMM_SWITCH, which the build sets for the whole tree. Only the applet query needs
// libnx, and it is optional: the counters must report even if <switch.h> is unreachable from this translation unit.

#if defined(OPENYAMM_SWITCH)

#define OPENYAMM_SWITCH_MEMORY_PROBE 1

#if defined(__has_include)
#if __has_include(<switch.h>)
#include <switch.h>
#define OPENYAMM_SWITCH_APPLET_KIND 1
#endif
#endif

#endif

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)

#include <cstdint>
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

inline void noteTextureUpload(uint64_t bytes)
{
    uploadedTextureBytes() += bytes;
    ++uploadedTextureCount();
}

// One line per upload, so the last line before a GL_OUT_OF_MEMORY abort names the texture that did not fit and how
// much was already resident. Printing lives here rather than at the call sites: they do not all include <iostream>.
inline void reportTexture(const char *pWhat, uint64_t width, uint64_t height, uint64_t levels, uint64_t bytes)
{
    noteTextureUpload(bytes);
    std::cout << "[tex] " << pWhat << ' ' << width << 'x' << height
              << " levels=" << levels << " bytes=" << bytes
              << " texbytes=" << uploadedTextureBytes() << std::endl;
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
}

#endif
