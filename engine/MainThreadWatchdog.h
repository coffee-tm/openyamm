#pragma once

// A map of where the main thread is right now, for the watchdog thread in EngineApplication.
//
// A frame that stops moving leaves nothing behind: the console keeps showing the last picture the GPU presented and
// the log ends wherever the code happened to be. Every phase below is an atomic store of a string literal's address,
// which a thread outside the call can read at any time, so the watchdog can print the call the main thread never
// came back from while the main thread is still inside it.
//
// Always compiled in (a store of an atomic pointer costs nothing next to a frame); the thread that reads it lives in
// EngineApplication behind OPENYAMM_SWITCH, next to the save watchdog.

#include <atomic>
#include <chrono>
#include <cstdint>

namespace OpenYAMM::Engine::Watchdog
{
inline uint64_t nowMilliseconds()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Only string literals (or statics with static storage duration): the watchdog reads the pointer from another thread
// at any later time, when a temporary's buffer would be gone.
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

// The phase that led into the current one, and how long it lasted. A stall that happens right after a long
// transition (a map load, a texture upload) reads differently from one in the middle of steady play.
inline std::atomic<const char *> &previousPhase()
{
    static std::atomic<const char *> value{nullptr};
    return value;
}

inline std::atomic<uint64_t> &previousDurationMilliseconds()
{
    static std::atomic<uint64_t> value{0};
    return value;
}

inline std::atomic<uint64_t> &frameCounter()
{
    static std::atomic<uint64_t> value{0};
    return value;
}

// True while the main thread is in a wait the player controls (the console keyboard, a window with no drawable):
// being there for longer than the stall threshold is not a hang and must not print.
inline std::atomic<bool> &waiting()
{
    static std::atomic<bool> value{false};
    return value;
}

inline void setPhase(const char *pPhase)
{
    const uint64_t now = nowMilliseconds();
    const char *pCurrent = phase().load(std::memory_order_relaxed);

    if (pCurrent != pPhase)
    {
        const uint64_t started = phaseStartedMilliseconds().load(std::memory_order_relaxed);
        previousPhase().store(pCurrent, std::memory_order_relaxed);
        previousDurationMilliseconds().store(started != 0 && now > started ? now - started : 0,
            std::memory_order_relaxed);
        phase().store(pPhase, std::memory_order_release);
    }

    phaseStartedMilliseconds().store(now, std::memory_order_relaxed);
    waiting().store(false, std::memory_order_relaxed);
}

// A blocking wait the player controls: the watchdog leaves it alone instead of calling it stuck.
inline void setWaitPhase(const char *pPhase)
{
    phase().store(pPhase, std::memory_order_release);
    phaseStartedMilliseconds().store(nowMilliseconds(), std::memory_order_relaxed);
    waiting().store(true, std::memory_order_relaxed);
}

inline void restorePhase(const char *pPhase, bool wasWaiting)
{
    if (pPhase != nullptr)
    {
        phase().store(pPhase, std::memory_order_release);
        phaseStartedMilliseconds().store(nowMilliseconds(), std::memory_order_relaxed);
    }
    else
    {
        phase().store(nullptr, std::memory_order_release);
        phaseStartedMilliseconds().store(0, std::memory_order_relaxed);
    }

    waiting().store(wasWaiting, std::memory_order_relaxed);
}

inline void clear()
{
    phase().store(nullptr, std::memory_order_release);
    phaseStartedMilliseconds().store(0, std::memory_order_relaxed);
    waiting().store(false, std::memory_order_relaxed);
}

inline void advanceFrame()
{
    frameCounter().fetch_add(1, std::memory_order_relaxed);
}

// Names an inner step without losing the enclosing phase: when the scope ends the previous name is put back, so the
// log names the outer call again if the stall is after the inner step returned.
class ScopedPhase
{
  public:
    explicit ScopedPhase(const char *pPhase)
        : m_previous(phase().load(std::memory_order_relaxed))
        , m_wasWaiting(waiting().load(std::memory_order_relaxed))
    {
        setPhase(pPhase);
    }

    ~ScopedPhase()
    {
        restorePhase(m_previous, m_wasWaiting);
    }

    ScopedPhase(const ScopedPhase &) = delete;
    ScopedPhase &operator=(const ScopedPhase &) = delete;

  private:
    const char *m_previous;
    bool m_wasWaiting;
};
} // namespace OpenYAMM::Engine::Watchdog
