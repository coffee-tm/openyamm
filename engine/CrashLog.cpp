#include "engine/CrashLog.h"

#include <atomic>
#include <cstring>

#if !defined(_WIN32)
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
} // namespace OpenYAMM::Engine::CrashLog
