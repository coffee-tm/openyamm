#include "engine/StallWatchdog.h"

#if defined(OPENYAMM_SWITCH)

#include "engine/CrashLog.h"
#include "engine/SwitchMemoryProbe.h"

#include <SDL3/SDL_timer.h>

#include <atomic>
#include <cstdio>
#include <pthread.h>

namespace
{
// Longer than the slowest phase the card has produced (the world entry has taken 156 s in one phase, and one texture
// upload 30 s), because a false [stall] line is noise in the only file a player is asked to send. Short enough that a
// real hang is reported while the player is still looking at a frozen picture.
constexpr uint64_t kStallMilliseconds = 10000;
constexpr uint64_t kRepeatMilliseconds = 2000;
constexpr int kMaxRepeats = 6;

std::atomic<const char *> g_phase{"startup"};
std::atomic<uint64_t> g_sequence{0};
std::atomic<uint64_t> g_tickNanoseconds{0};
std::atomic<bool> g_started{false};

uint64_t nowMilliseconds()
{
    return static_cast<uint64_t>(SDL_GetTicksNS()) / 1000000u;
}

void writeStall(const char *pKind, const char *pPhase, uint64_t heldMilliseconds, uint64_t stampMilliseconds,
    bool readHeapNow)
{
    char line[224];

    if (readHeapNow)
    {
        // mallinfo walks the free list, so it is asked once, on the first report, while the loop is stopped and is not
        // itself allocating. The repeats leave it alone: they exist to prove this thread is still running.
        const OpenYAMM::Engine::SwitchProbe::HeapReading heap = OpenYAMM::Engine::SwitchProbe::readHeap();
        std::snprintf(line, sizeof(line),
            "[stall] %s phase=%s held_ms=%llu last_phase_end_ms=%llu gputex_mb=%llu heap_mb=%llu free_mb=%llu"
            " ordblks=%d\n",
            pKind, pPhase, static_cast<unsigned long long>(heldMilliseconds),
            static_cast<unsigned long long>(stampMilliseconds),
            static_cast<unsigned long long>(OpenYAMM::Engine::SwitchProbe::driverTextureBytes() >> 20),
            static_cast<unsigned long long>(heap.used >> 20), static_cast<unsigned long long>(heap.free >> 20),
            heap.fragments);
    }
    else
    {
        std::snprintf(line, sizeof(line), "[stall] %s phase=%s held_ms=%llu last_phase_end_ms=%llu gputex_mb=%llu\n",
            pKind, pPhase, static_cast<unsigned long long>(heldMilliseconds),
            static_cast<unsigned long long>(stampMilliseconds),
            static_cast<unsigned long long>(OpenYAMM::Engine::SwitchProbe::driverTextureBytes() >> 20));
    }

    // One unbuffered write per line, straight past stdio: the buffer this instrument was added for is the one that eats
    // the last lines of a frame that never returns.
    OpenYAMM::Engine::CrashLog::noteFailure(line);
}

void *watch(void *)
{
    uint64_t reportedSequence = 0;
    uint64_t lastRepeatMilliseconds = 0;
    int repeats = 0;

    for (;;)
    {
        SDL_Delay(500);

        const uint64_t now = nowMilliseconds();
        const uint64_t sequence = g_sequence.load(std::memory_order_relaxed);
        const uint64_t stampMilliseconds = g_tickNanoseconds.load(std::memory_order_relaxed) / 1000000u;
        const uint64_t held = now > stampMilliseconds ? now - stampMilliseconds : 0;

        if (held < kStallMilliseconds)
        {
            repeats = 0;
            continue;
        }

        const char *pPhase = g_phase.load(std::memory_order_relaxed);

        if (sequence != reportedSequence)
        {
            // The loop moved since the last report and has now stopped again: a new hang, not the one already reported.
            reportedSequence = sequence;
            repeats = 0;
            lastRepeatMilliseconds = now;
            writeStall("first", pPhase, held, stampMilliseconds, true);
            continue;
        }

        if (now - lastRepeatMilliseconds >= kRepeatMilliseconds && repeats < kMaxRepeats)
        {
            ++repeats;
            lastRepeatMilliseconds = now;
            writeStall("still", pPhase, held, stampMilliseconds, false);
        }
    }

    return nullptr;
}

void launch()
{
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 64 * 1024);

    pthread_t thread;
    const int created = pthread_create(&thread, &attributes, watch, nullptr);

    if (created == 0)
    {
        pthread_detach(thread);
    }
}
} // namespace

namespace OpenYAMM::Engine::StallWatchdog
{
void enter(const char *pPhase)
{
    if (!g_started.load(std::memory_order_relaxed) && !g_started.exchange(true, std::memory_order_relaxed))
    {
        launch();
    }

    // Order matters: the sequence first, so the watcher never pairs a new phase name with an old stamp and reports a
    // phase the loop had already left.
    g_sequence.fetch_add(1, std::memory_order_relaxed);
    g_phase.store(pPhase, std::memory_order_relaxed);
    g_tickNanoseconds.store(SDL_GetTicksNS(), std::memory_order_relaxed);
}
} // namespace OpenYAMM::Engine::StallWatchdog

#else

namespace OpenYAMM::Engine::StallWatchdog
{
void enter(const char *pPhase)
{
    static_cast<void>(pPhase);
}
} // namespace OpenYAMM::Engine::StallWatchdog

#endif
