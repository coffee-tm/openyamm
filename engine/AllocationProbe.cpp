#include "engine/AllocationProbe.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <new>

// The allocator's own accounting, read at the moment it refused. Included directly rather than through the probe
// header so this line keeps its three numbers even in a build where the trace switch is off.
#if defined(__has_include)
#if __has_include(<malloc.h>)
#include <malloc.h>
#define OPENYAMM_ALLOCATION_HAS_MALLINFO 1
#endif
#endif

namespace OpenYAMM::Engine
{
    void reportFailedAllocation(const char *what, std::size_t bytes)
    {
        // An out-of-memory heap repeats itself and the repeats say nothing new; four lines, then silence.
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 4)
        {
            return;
        }

#if defined(OPENYAMM_ALLOCATION_HAS_MALLINFO)
        const struct mallinfo info = mallinfo();
        fprintf(stdout, "[oom] what=%s request_kb=%lu arena_mb=%lu free_mb=%lu ordblks=%d hblks=%d\n",
                what, static_cast<unsigned long>(bytes >> 10),
                static_cast<unsigned long>(static_cast<uint64_t>(info.arena) >> 20),
                static_cast<unsigned long>(static_cast<uint64_t>(info.fordblks) >> 20), info.ordblks,
                info.hblks);
#else
        fprintf(stdout, "[oom] what=%s request_kb=%lu\n", what, static_cast<unsigned long>(bytes >> 10));
#endif
        fflush(stdout);
    }
}

// operator new is where a refused allocation becomes a std::bad_alloc, and it is the last frame that still knows the
// size. libstdc++ throws from inside its own operator new, so a wrapper cannot read a return value: it catches, writes
// the size, and rethrows. Everything after that point behaves exactly as before - the exception, the message, the exit
// code - and the log now names the request the arena could not serve.
//
// --wrap rewrites this executable's references into __wrap_<mangled>, so the mangled names are spelled out here:
// operator new(size_t) and operator new[](size_t), plus the two (size_t, nothrow_t&) forms, which return null instead
// of throwing and would otherwise fail silently.
extern "C" void *__real__Znwm(std::size_t);
extern "C" void *__real__Znam(std::size_t);
extern "C" void *__real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t &);
extern "C" void *__real__ZnamRKSt9nothrow_t(std::size_t, const std::nothrow_t &);

extern "C" void *__wrap__Znwm(std::size_t bytes)
{
    try
    {
        return __real__Znwm(bytes);
    }
    catch (const std::bad_alloc &)
    {
        OpenYAMM::Engine::reportFailedAllocation("new", bytes);
        throw;
    }
}

extern "C" void *__wrap__Znam(std::size_t bytes)
{
    try
    {
        return __real__Znam(bytes);
    }
    catch (const std::bad_alloc &)
    {
        OpenYAMM::Engine::reportFailedAllocation("new[]", bytes);
        throw;
    }
}

extern "C" void *__wrap__ZnwmRKSt9nothrow_t(std::size_t bytes, const std::nothrow_t &tag)
{
    void *p = __real__ZnwmRKSt9nothrow_t(bytes, tag);
    if (p == nullptr)
    {
        OpenYAMM::Engine::reportFailedAllocation("new(nothrow)", bytes);
    }
    return p;
}

extern "C" void *__wrap__ZnamRKSt9nothrow_t(std::size_t bytes, const std::nothrow_t &tag)
{
    void *p = __real__ZnamRKSt9nothrow_t(bytes, tag);
    if (p == nullptr)
    {
        OpenYAMM::Engine::reportFailedAllocation("new[](nothrow)", bytes);
    }
    return p;
}
