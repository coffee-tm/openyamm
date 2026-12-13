#include "engine/CrashLog.h"

#include <atomic>
#include <cstring>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace OpenYAMM::Engine::CrashLog
{
namespace
{
// Two of the console's diagnostic blocks, or the last few hundred plain lines. Big enough for the frame that dies to
// be in there with the lines before it, small enough that it costs nothing in a heap that reports 4 MB of headroom.
constexpr size_t RingBytes = 32 * 1024;

char g_ring[RingBytes];

// Where the failure lines go. One place, because two callers need the same name now: the writer, and the counter that
// numbers the runs already in the file.
const char *failurePath()
{
#if defined(OPENYAMM_SWITCH_USER_DATA_DIR)
    return OPENYAMM_SWITCH_USER_DATA_DIR "/fail.log";
#else
    return "fail.log";
#endif
}

// Bytes ever appended, not the position: the tail is the last RingBytes of it, and the wrap is one subtraction.
std::atomic<size_t> g_written{0};

#if !defined(_WIN32)
bool writeAll(int descriptor, const char *pData, size_t count)
{
    while (count > 0)
    {
        const ssize_t written = ::write(descriptor, pData, count);

        if (written <= 0)
        {
            return false;
        }

        pData += written;
        count -= size_t(written);
    }

    return true;
}

// fail.log, opened once and never closed: the lines written here are written on the way out of a failed load, so the
// process may not reach a shutdown that would close it. O_APPEND because the file is the history of the run, not one
// event. The absolute path, because a failure can be recorded before the game has made the user data folder its
// working directory - a relative name then lands beside the NRO, which is how exit-trace.log once ended up as two
// files in two places.
int failureDescriptor()
{
    static int descriptor = -1;
    static bool opened = false;

    if (!opened)
    {
        opened = true;
        // The absolute path when the game target defines it, because a failure can be recorded before the game has made
        // the user data folder its working directory - a relative name then lands beside the NRO, which is how
        // exit-trace.log once ended up as two files in two places. The engine target falls back to the relative name,
        // which resolves inside the user data folder because the game makes it the working directory.
        descriptor = ::open(failurePath(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    }

    return descriptor;
}
#endif
} // namespace

void append(const char *pText, size_t count)
{
    if (pText == nullptr || count == 0)
    {
        return;
    }

    // A line longer than the whole ring would erase everything else in it; the end of it is the part worth keeping.
    if (count > RingBytes)
    {
        pText += count - RingBytes;
        count = RingBytes;
    }

    const size_t start = g_written.fetch_add(count, std::memory_order_relaxed) % RingBytes;
    const size_t first = RingBytes - start < count ? RingBytes - start : count;

    std::memcpy(g_ring + start, pText, first);

    if (first < count)
    {
        std::memcpy(g_ring, pText + first, count - first);
    }
}

size_t writeTo(int descriptor)
{
    if (descriptor < 0)
    {
        return 0;
    }

    const size_t total = g_written.load(std::memory_order_relaxed);
    const size_t held = total < RingBytes ? total : RingBytes;

    if (held == 0)
    {
        return 0;
    }

    // The oldest byte is the one just past the newest, once the ring has wrapped.
    const size_t start = (total - held) % RingBytes;
    const size_t first = RingBytes - start < held ? RingBytes - start : held;

#if defined(_WIN32)
    // The console is the only place that dumps this; the desktop builds write their own crash dumps.
    static_cast<void>(first);
    return 0;
#else
    if (!writeAll(descriptor, g_ring + start, first))
    {
        return 0;
    }

    if (first < held && !writeAll(descriptor, g_ring, held - first))
    {
        return first;
    }

    return held;
#endif
}

void noteFailure(const char *pText)
{
    if (pText == nullptr)
    {
        return;
    }

#if defined(_WIN32)
    // The desktop builds have a log and a crash handler of their own; nothing on this path is console-only.
    static_cast<void>(pText);
#else
    const int descriptor = failureDescriptor();

    if (descriptor < 0)
    {
        return;
    }

    // fsync per line on purpose: the caller is about to end the run or to leave the game in a state that draws
    // nothing, and a buffered byte at that point is a byte lost. These lines are rare - one per failure, not per frame.
    static_cast<void>(writeAll(descriptor, pText, std::strlen(pText)));
    static_cast<void>(::fsync(descriptor));
#endif
}

int nextRunNumber()
{
#if defined(_WIN32)
    // The desktop builds write their own logs; this numbering exists for the card.
    return 1;
#else
    // fail.log appends, so a tester who keeps the file collects several runs in one, and the only thing that told them
    // apart was an anchor address nobody can count. Counting the line this module writes at the start of every run
    // turns the file into "run 1, run 2, run 3" without asking anyone to delete it first, and without depending on a
    // clock the console may never have had set.
    const int descriptor = ::open(failurePath(), O_RDONLY);

    if (descriptor < 0)
    {
        return 1;
    }

    // A few KB of lines in practice. This reads the first 64 KB - several hundred runs - into a static buffer instead
    // of allocating, because the caller runs before the game owns its heap and the counter is not worth a failure.
    constexpr size_t Capacity = 64 * 1024;
    static char buffer[Capacity];
    const ssize_t got = ::read(descriptor, buffer, Capacity);
    static_cast<void>(::close(descriptor));

    if (got <= 0)
    {
        return 1;
    }

    int runs = 0;
    bool atLineStart = true;

    for (size_t i = 0; i < size_t(got); ++i)
    {
        if (atLineStart && size_t(got) - i >= 7 && std::memcmp(buffer + i, "[build]", 7) == 0)
        {
            ++runs;
            atLineStart = false;
            i += 6;
            continue;
        }

        atLineStart = buffer[i] == '\n';
    }

    return runs + 1;
#endif
}
} // namespace OpenYAMM::Engine::CrashLog
