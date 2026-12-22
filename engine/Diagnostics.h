#pragma once

#include <atomic>

namespace OpenYAMM::Engine
{
// One switch for every diagnostic this port writes: the [logging] probes, the per-layer and per-actor lines, and the
// hand-written ones that exist only to explain a console build. It is flipped once at startup from settings.ini
// ([logging] enabled) and read by every probe site, so a player who turns logging off gets the cost of the probes
// back as well as the writes: the check is a bool load, and each site returns before it formats anything.
//
// The flag lives in a function-local static rather than a namespace-scope variable so this header stays safe to
// include from both the engine library and the Switch entry point, which link separately. It is atomic because a
// render thread and the loading thread both read it while the main thread flips it once.
inline std::atomic<bool> &diagnosticsEnabledFlag()
{
    static std::atomic<bool> enabled{true};
    return enabled;
}

inline bool diagnosticsEnabled()
{
    return diagnosticsEnabledFlag().load(std::memory_order_relaxed);
}

inline void setDiagnosticsEnabled(bool enabled)
{
    diagnosticsEnabledFlag().store(enabled, std::memory_order_relaxed);
}
}
