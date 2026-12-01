#pragma once

// Diagnostics for the save path.
//
// A save that stops moving has nothing to report: the game is inside one call and the console shows the frame it was
// drawing. Every step here prints the time since the save began, so the line with no successor names the call that
// never returned. A step that blocks hard enough cannot print anything afterwards at all, which is what the phase and
// the watchdog (EngineApplication) are for: the watchdog sits on another thread, reads the phase, and prints it while
// the main thread is still inside it.
//
// Cheap enough to leave in: a save runs a handful of these, and only when the player saves.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>

namespace OpenYAMM::Engine::SaveTrace
{
inline uint64_t nowMilliseconds()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The step the main thread is in, and the moment it got there.
inline std::atomic<const char *> &phase()
{
    static std::atomic<const char *> value{nullptr};
    return value;
}

inline std::atomic<uint64_t> &phaseStartedMilliseconds()
{
    static std::atomic<uint64_t> value{0};
    return value;
}

inline uint64_t &saveStartedMilliseconds()
{
    static uint64_t value = 0;
    return value;
}

// Only string literals: the watchdog reads this pointer from another thread at any later time.
inline void setPhase(const char *pStep)
{
    phase() = pStep;
    phaseStartedMilliseconds() = nowMilliseconds();
}

inline void print(const char *pStep, const char *pDetail, long long detailValue)
{
    const uint64_t elapsed = nowMilliseconds() - saveStartedMilliseconds();
    std::cout << "[save] " << pStep;

    if (pDetail != nullptr)
    {
        std::cout << ' ' << pDetail << '=' << detailValue;
    }

    std::cout << " +" << elapsed << "ms" << std::endl;
}

// The first step of a save, and the one that resets the stopwatch.
inline void begin(const char *pStep)
{
    saveStartedMilliseconds() = nowMilliseconds();
    setPhase(pStep);
    print(pStep, nullptr, 0);
}

inline void step(const char *pStep)
{
    setPhase(pStep);
    print(pStep, nullptr, 0);
}

// A step with one number worth keeping: a byte count, a slot index, a duration.
inline void stepCount(const char *pStep, long long value)
{
    setPhase(pStep);
    print(pStep, "value", value);
}

// A step whose detail is text: the file that is being written, or the error that came back.
inline void stepText(const char *pStep, const char *pText)
{
    setPhase(pStep);
    const uint64_t elapsed = nowMilliseconds() - saveStartedMilliseconds();
    std::cout << "[save] " << pStep << " detail=" << (pText != nullptr ? pText : "")
              << " +" << elapsed << "ms" << std::endl;
}

// Clears the phase so the watchdog stops reporting a save that finished.
inline void finish(const char *pStep)
{
    print(pStep, nullptr, 0);
    phase() = nullptr;
    phaseStartedMilliseconds() = 0;
}

inline void clear()
{
    phase() = nullptr;
    phaseStartedMilliseconds() = 0;
}
} // namespace OpenYAMM::Engine::SaveTrace
