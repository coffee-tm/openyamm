// Diagnostic build 188: where the CPU heap goes, by call site.
//
// 189 ran with the pool on and still died with ~2.9 GB of live heap, so before touching any allocator or guard again
// the question that has to be answered is who holds the 1.6-2.4 GB and which call sites grow it during a session.
// Every allocation >= 512 bytes is entered into a fixed open-chained table below (no allocation of its own) and
// removed on free, so each call site carries a live byte count. A light histogram is printed whenever the tracked
// live total rises another 128 MB, plus on the first allocation failures and on operator new failure, with the
// call site as an offset from openyammAllocTraceAnchor so the addresses can be resolved against the built ELF.

#if defined(OPENYAMM_SWITCH_ALLOC_TRACE)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>

extern "C"
{
void *__real_malloc(std::size_t bytes);
void __real_free(void *p);
void *__real_calloc(std::size_t count, std::size_t size);
void *__real_realloc(void *p, std::size_t bytes);
void *__real_memalign(std::size_t alignment, std::size_t bytes);
std::size_t __real_malloc_usable_size(void *p) __attribute__((weak));
}

// Never inlined, kept in the symbol table: the dump prints caller addresses relative to this function, so a log line
// maps to an ELF address with anchor_address + off without needing the runtime load address.
extern "C" __attribute__((noinline, used)) void openyammAllocTraceAnchor()
{
#if defined(__aarch64__)
    __asm__ __volatile__("" ::: "memory");
#endif
}

namespace
{
    // Allocations below half a kilobyte are the vast majority by count and a tiny fraction of the bytes a world holds,
    // so they are only counted in total_bytes; the live map is for the blocks that can add up to gigabytes.
    constexpr std::size_t kTrackMinBytes = 512;
    constexpr std::size_t kBucketCount = 1u << 16;
    constexpr std::size_t kNodeCount = 1u << 19;
    constexpr std::size_t kSiteCount = 1u << 14;
    constexpr std::uint64_t kDumpStepBytes = 128ull << 20;
    constexpr int kTopDelta = 12;
    constexpr int kTopLive = 8;

    struct AllocSite
    {
        std::uintptr_t pc;
        std::uint64_t liveBytes;
        std::uint64_t lastDumpBytes;
        std::uint64_t totalBytes;
        std::uint64_t totalBlocks;
        std::uint64_t failures;
        std::uint32_t liveBlocks;
        std::uint32_t reserved;
    };

    AllocSite g_sites[kSiteCount] = {};

    // Separate arrays rather than a struct: this is ~10 MB of BSS whose every byte is walked by the linker and the
    // runtime before main, and keeping the hot pointer array dense keeps the probe's own cost down.
    std::uint32_t g_bucket[kBucketCount] = {};
    std::uintptr_t g_nodePtr[kNodeCount] = {};
    std::uint32_t g_nodeSite[kNodeCount] = {};
    std::uint32_t g_nodeBytes[kNodeCount] = {};
    std::uint32_t g_nodeNext[kNodeCount] = {};

    std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
    std::uint32_t g_freeHead = 0;
    std::uint32_t g_nodesUsed = 0;
    std::uint64_t g_liveBytes = 0;
    std::uint64_t g_totalBytes = 0;
    std::uint64_t g_trackedBlocks = 0;
    std::uint64_t g_droppedBlocks = 0;
    std::uint64_t g_nextDumpBytes = kDumpStepBytes;
    std::uint64_t g_dumpCount = 0;
    std::uint64_t g_failureDumps = 0;

    thread_local bool t_inside = false;
    thread_local std::uintptr_t t_newCaller = 0;

    inline void lockProbe()
    {
        while (g_lock.test_and_set(std::memory_order_acquire))
        {
        }
    }

    inline void unlockProbe()
    {
        g_lock.clear(std::memory_order_release);
    }

    inline std::size_t siteSlot(std::uintptr_t pc)
    {
        return static_cast<std::size_t>(((pc >> 2) * 0x9E3779B97F4A7C15ull) >> 50) & (kSiteCount - 1);
    }

    inline std::size_t ptrSlot(std::uintptr_t p)
    {
        return static_cast<std::size_t>(((p >> 4) * 0x9E3779B97F4A7C15ull) >> 48) & (kBucketCount - 1);
    }

    // Called with g_lock held.
    std::uint32_t siteForLocked(std::uintptr_t pc)
    {
        if (pc == 0)
        {
            pc = 1;
        }
        const std::size_t slot = siteSlot(pc);
        for (std::size_t probe = 0; probe < kSiteCount; ++probe)
        {
            const std::size_t at = (slot + probe) & (kSiteCount - 1);
            if (g_sites[at].pc == pc)
            {
                return static_cast<std::uint32_t>(at);
            }
            if (g_sites[at].pc == 0)
            {
                g_sites[at].pc = pc;
                return static_cast<std::uint32_t>(at);
            }
        }
        return 0;
    }

    // Called with g_lock held.
    void insertLocked(void *p, std::size_t bytes, std::uint32_t site)
    {
        std::uint32_t link = 0;
        if (g_freeHead != 0)
        {
            link = g_freeHead;
            g_freeHead = g_nodeNext[link - 1];
        }
        else if (g_nodesUsed < kNodeCount)
        {
            link = ++g_nodesUsed;
        }
        else
        {
            ++g_droppedBlocks;
            return;
        }

        const std::uint32_t index = link - 1;
        const std::size_t bucket = ptrSlot(reinterpret_cast<std::uintptr_t>(p));
        g_nodePtr[index] = reinterpret_cast<std::uintptr_t>(p);
        g_nodeSite[index] = site;
        g_nodeBytes[index] = static_cast<std::uint32_t>(bytes > 0xFFFFFFFFull ? 0xFFFFFFFFull : bytes);
        g_nodeNext[index] = g_bucket[bucket];
        g_bucket[bucket] = link;
        g_liveBytes += bytes;
        ++g_trackedBlocks;
    }

    // Called with g_lock held. Returns true when the pointer was one of the tracked blocks.
    bool removeLocked(void *p, std::size_t &bytesOut, std::uint32_t &siteOut)
    {
        if (p == nullptr)
        {
            return false;
        }
        const std::size_t bucket = ptrSlot(reinterpret_cast<std::uintptr_t>(p));
        std::uint32_t link = g_bucket[bucket];
        std::uint32_t previous = 0;
        while (link != 0)
        {
            const std::uint32_t index = link - 1;
            if (g_nodePtr[index] == reinterpret_cast<std::uintptr_t>(p))
            {
                if (previous == 0)
                {
                    g_bucket[bucket] = g_nodeNext[index];
                }
                else
                {
                    g_nodeNext[previous - 1] = g_nodeNext[index];
                }
                g_nodeNext[index] = g_freeHead;
                g_freeHead = link;
                bytesOut = g_nodeBytes[index];
                siteOut = g_nodeSite[index];
                g_liveBytes -= bytesOut;
                --g_trackedBlocks;
                return true;
            }
            previous = link;
            link = g_nodeNext[index];
        }
        return false;
    }

    inline std::uintptr_t callerPc()
    {
        if (t_newCaller != 0)
        {
            return t_newCaller;
        }
        return reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    }

    struct TopEntry
    {
        std::uint64_t metric;
        std::uint64_t live;
        std::uint64_t delta;
        std::uint64_t total;
        std::uint64_t blocks;
        std::uint64_t failures;
        std::uintptr_t pc;
    };

    void dumpAllocations(const char *pReason, std::size_t pRequestBytes);

    void recordAllocation(void *p, std::size_t bytes, std::uintptr_t pc)
    {
        if (t_inside)
        {
            return;
        }

        bool wantDump = false;
        const char *reason = nullptr;
        std::size_t requestBytes = 0;

        lockProbe();
        const std::uint32_t siteIndex = siteForLocked(pc);
        AllocSite &site = g_sites[siteIndex];
        ++site.totalBlocks;
        site.totalBytes += bytes;
        if (p == nullptr)
        {
            ++site.failures;
            if (g_failureDumps < 4)
            {
                ++g_failureDumps;
                wantDump = true;
                reason = "alloc_fail";
                requestBytes = bytes;
            }
        }
        else
        {
            if (bytes >= kTrackMinBytes)
            {
                site.liveBytes += bytes;
                ++site.liveBlocks;
                insertLocked(p, bytes, siteIndex);
                g_totalBytes += bytes;
                if (g_liveBytes >= g_nextDumpBytes)
                {
                    g_nextDumpBytes = g_liveBytes + kDumpStepBytes;
                    wantDump = true;
                    reason = "grow";
                }
            }
        }
        unlockProbe();

        if (wantDump)
        {
            dumpAllocations(reason != nullptr ? reason : "grow", requestBytes);
        }
    }

    void releaseAllocation(void *p)
    {
        if (t_inside || p == nullptr)
        {
            return;
        }
        lockProbe();
        std::size_t bytes = 0;
        std::uint32_t siteIndex = 0;
        if (removeLocked(p, bytes, siteIndex))
        {
            AllocSite &site = g_sites[siteIndex];
            if (site.liveBytes >= bytes)
            {
                site.liveBytes -= bytes;
            }
            else
            {
                site.liveBytes = 0;
            }
            if (site.liveBlocks > 0)
            {
                --site.liveBlocks;
            }
        }
        unlockProbe();
    }

    void dumpAllocations(const char *pReason, std::size_t pRequestBytes)
    {
        if (t_inside)
        {
            return;
        }
        t_inside = true;
        const std::uintptr_t anchor = reinterpret_cast<std::uintptr_t>(&openyammAllocTraceAnchor);

        TopEntry topDelta[kTopDelta] = {};
        TopEntry topLive[kTopLive] = {};

        lockProbe();
        ++g_dumpCount;
        for (std::size_t i = 0; i < kSiteCount; ++i)
        {
            const AllocSite &site = g_sites[i];
            if (site.pc == 0)
            {
                continue;
            }
            TopEntry entry = {};
            entry.pc = site.pc;
            entry.live = site.liveBytes;
            entry.delta = site.liveBytes > site.lastDumpBytes ? site.liveBytes - site.lastDumpBytes : 0;
            entry.total = site.totalBytes;
            entry.blocks = site.totalBlocks;
            entry.failures = site.failures;
            if (entry.delta > 0)
            {
                int freeSlot = -1;
                for (int k = 0; k < kTopDelta; ++k)
                {
                    if (topDelta[k].metric == 0 || entry.delta > topDelta[k].delta)
                    {
                        freeSlot = k;
                        break;
                    }
                }
                if (freeSlot >= 0)
                {
                    for (int k = kTopDelta - 1; k > freeSlot; --k)
                    {
                        topDelta[k] = topDelta[k - 1];
                    }
                    entry.metric = entry.delta;
                    topDelta[freeSlot] = entry;
                }
            }
            if (entry.live > 0)
            {
                int freeSlot = -1;
                for (int k = 0; k < kTopLive; ++k)
                {
                    if (topLive[k].metric == 0 || entry.live > topLive[k].live)
                    {
                        freeSlot = k;
                        break;
                    }
                }
                if (freeSlot >= 0)
                {
                    for (int k = kTopLive - 1; k > freeSlot; --k)
                    {
                        topLive[k] = topLive[k - 1];
                    }
                    entry.metric = entry.live;
                    topLive[freeSlot] = entry;
                }
            }
        }

        std::fprintf(stdout,
                     "[alloc] n=%llu reason=%s req_kb=%lu live_mb=%lu tracked_blocks=%llu total_mb=%llu dropped=%llu\n",
                     static_cast<unsigned long long>(g_dumpCount), pReason != nullptr ? pReason : "?",
                     static_cast<unsigned long>(pRequestBytes >> 10),
                     static_cast<unsigned long>(g_liveBytes >> 20),
                     static_cast<unsigned long long>(g_trackedBlocks),
                     static_cast<unsigned long>(g_totalBytes >> 20),
                     static_cast<unsigned long long>(g_droppedBlocks));
        for (int k = 0; k < kTopDelta; ++k)
        {
            if (topDelta[k].metric == 0)
            {
                break;
            }
            std::fprintf(stdout,
                         "[alloc-top] rank=%d off=0x%llx delta_kb=%lu live_kb=%lu total_kb=%lu allocs=%llu fails=%llu\n",
                         k + 1, static_cast<unsigned long long>(topDelta[k].pc - anchor),
                         static_cast<unsigned long>(topDelta[k].delta >> 10),
                         static_cast<unsigned long>(topDelta[k].live >> 10),
                         static_cast<unsigned long>(topDelta[k].total >> 10),
                         static_cast<unsigned long long>(topDelta[k].blocks),
                         static_cast<unsigned long long>(topDelta[k].failures));
        }
        for (int k = 0; k < kTopLive; ++k)
        {
            if (topLive[k].metric == 0)
            {
                break;
            }
            std::fprintf(stdout,
                         "[alloc-live] rank=%d off=0x%llx live_kb=%lu delta_kb=%lu total_kb=%lu allocs=%llu fails=%llu\n",
                         k + 1, static_cast<unsigned long long>(topLive[k].pc - anchor),
                         static_cast<unsigned long>(topLive[k].live >> 10),
                         static_cast<unsigned long>(topLive[k].delta >> 10),
                         static_cast<unsigned long>(topLive[k].total >> 10),
                         static_cast<unsigned long long>(topLive[k].blocks),
                         static_cast<unsigned long long>(topLive[k].failures));
        }
        for (std::size_t i = 0; i < kSiteCount; ++i)
        {
            g_sites[i].lastDumpBytes = g_sites[i].liveBytes;
        }
        unlockProbe();

        std::fflush(stdout);
        t_inside = false;
    }

    void *newAllocation(std::size_t bytes, std::uintptr_t caller, bool pThrow)
    {
        const std::uintptr_t previous = t_newCaller;
        t_newCaller = caller;
        void *p = std::malloc(bytes);
        t_newCaller = previous;
        if (p == nullptr)
        {
            dumpAllocations("bad_alloc", bytes);
            if (pThrow)
            {
                throw std::bad_alloc();
            }
        }
        return p;
    }
}

// Global operator new lives here so a `new` request is attributed to the code that wrote `new`, not to the middle of
// libstdc++'s operator new. Allocation still goes through malloc and the wraps below; t_newCaller carries the caller
// across that one hop.
void *operator new(std::size_t bytes)
{
    return newAllocation(bytes, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), true);
}

void *operator new[](std::size_t bytes)
{
    return newAllocation(bytes, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), true);
}

void *operator new(std::size_t bytes, const std::nothrow_t &) noexcept
{
    return newAllocation(bytes, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), false);
}

void *operator new[](std::size_t bytes, const std::nothrow_t &) noexcept
{
    return newAllocation(bytes, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), false);
}

void operator delete(void *p) noexcept
{
    if (p != nullptr)
    {
        std::free(p);
    }
}

void operator delete[](void *p) noexcept
{
    if (p != nullptr)
    {
        std::free(p);
    }
}

void operator delete(void *p, std::size_t) noexcept
{
    if (p != nullptr)
    {
        std::free(p);
    }
}

void operator delete[](void *p, std::size_t) noexcept
{
    if (p != nullptr)
    {
        std::free(p);
    }
}

extern "C" void *__wrap_malloc(std::size_t bytes)
{
    if (t_inside)
    {
        return __real_malloc(bytes);
    }
    const std::uintptr_t pc = callerPc();
    void *p = __real_malloc(bytes);
    recordAllocation(p, bytes, pc);
    return p;
}

extern "C" void __wrap_free(void *p)
{
    if (!t_inside)
    {
        releaseAllocation(p);
    }
    __real_free(p);
}

extern "C" void *__wrap_calloc(std::size_t count, std::size_t size)
{
    if (t_inside)
    {
        return __real_calloc(count, size);
    }
    const std::uintptr_t pc = callerPc();
    void *p = __real_calloc(count, size);
    const std::size_t bytes = (size != 0 && count > static_cast<std::size_t>(-1) / size) ? 0 : count * size;
    recordAllocation(p, bytes, pc);
    return p;
}

extern "C" void *__wrap_realloc(void *p, std::size_t bytes)
{
    if (t_inside)
    {
        return __real_realloc(p, bytes);
    }
    const std::uintptr_t pc = callerPc();
    void *result = __real_realloc(p, bytes);
    if (result == nullptr && bytes != 0)
    {
        recordAllocation(nullptr, bytes, pc);
        return nullptr;
    }
    if (p != nullptr)
    {
        releaseAllocation(p);
    }
    recordAllocation(result, bytes, pc);
    return result;
}

extern "C" void *__wrap_memalign(std::size_t alignment, std::size_t bytes)
{
    if (t_inside)
    {
        return __real_memalign(alignment, bytes);
    }
    const std::uintptr_t pc = callerPc();
    void *p = __real_memalign(alignment, bytes);
    recordAllocation(p, bytes, pc);
    return p;
}

extern "C" std::size_t __wrap_malloc_usable_size(void *p)
{
    return __real_malloc_usable_size != nullptr ? __real_malloc_usable_size(p) : 0;
}

// Called from the existing allocation failure paths. No-op unless a trace build compiled this file.
extern "C" void openyammAllocDump(const char *pReason)
{
    dumpAllocations(pReason != nullptr ? pReason : "external", 0);
}

#else

extern "C" void openyammAllocDump(const char *)
{
}

#endif
