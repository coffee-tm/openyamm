// Diagnostic build 189 (next Switch diagnostic): where the CPU heap goes, by call site, and what the 4K-aligned
// nouveau buffer objects belong to.
//
// 190 (the 188 build) showed nouveau_bo_new holding ~1.24 GB live while spending 16 MB / 21.8 MB memaligns; those
// failures were the ones in front of glTexImage2D 2048x2048 0x505. Three things in the 188 probe were blind:
//   * operator new called std::malloc, but the compiler treats malloc as a builtin that cannot read program state,
//     so it dropped the t_newCaller store around the linker-wrapped call. Every `new` was attributed to _Znwm.
//     operator new now calls __real_malloc and records with its own caller directly.
//   * __wrap_memalign now captures the caller of the caller (viaPc) for 4K-aligned requests (the page-aligned BO
//     allocator path) and keeps a size histogram and live bytes per viaPc, so BO users can be told apart.
//   * allocation failures print their own call site (fail_off) and a per-site failure summary instead of only
//     appearing when they happen to reach the top-of-live table.
// Every allocation >= 512 bytes is still tracked live by caller address in a fixed static table (no allocation of
// its own); a light histogram is printed whenever tracked live bytes rise another 128 MB, on the first failures and
// on operator new failure, with call sites as offsets from openyammAllocTraceAnchor.

#if defined(OPENYAMM_SWITCH_ALLOC_TRACE)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <unwind.h>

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
    constexpr int kTopFail = 8;
    constexpr int kTopBoCallers = 12;
    constexpr std::size_t kBoCallerCount = 1u << 10;
    constexpr std::size_t kBoBucketCount = 11;
    constexpr std::uint64_t kBoBucketEdgesKb[10] = {4, 16, 64, 256, 1024, 4096, 8192, 16384, 24576, 65536};
    const char *const kBoBucketLabels[kBoBucketCount] = {"0-4KB", "4-16KB", "16-64KB", "64-256KB", "256KB-1MB",
                                                         "1-4MB", "4-8MB", "8-16MB", "16-24MB", "24-64MB", ">64MB"};
    constexpr std::size_t kBoPageAlignment = 4096;
    constexpr std::uint64_t kMaxFailLines = 512;

    // 4096-aligned BO requests come from Mesa's nouveau_bo_new, whose caller is what separates "texture upload
    // allocates a BO" from "buffer upload allocates a BO" or "audio does". __builtin_return_address(1) read the
    // frame above the wrapper with an offset that was garbage on the console (190: 0xfffffff2e8f80b71), so walk
    // the real unwind tables instead: find the frame whose return address is pc0 (the call inside nouveau_bo_new)
    // and report the next frame up as the BO's creator. No allocation; the unwinder reads .eh_frame only.
    constexpr int kBoBtFrames = 8;
    std::uintptr_t g_boBtSample[kBoBtFrames] = {};
    int g_boBtSampleCount = 0;

    struct BoUnwindState
    {
        std::uintptr_t pcs[kBoBtFrames];
        int count;
    };

    _Unwind_Reason_Code boUnwindCb(struct _Unwind_Context *pContext, void *pArg)
    {
        BoUnwindState *pState = static_cast<BoUnwindState *>(pArg);
        if (pState->count < kBoBtFrames)
        {
            pState->pcs[pState->count++] = static_cast<std::uintptr_t>(_Unwind_GetIP(pContext)) & 0x0000FFFFFFFFFFFFull;
        }
        return pState->count < kBoBtFrames ? _URC_NO_REASON : _URC_NORMAL_STOP;
    }

    std::uintptr_t captureBoVia(std::uintptr_t pc0)
    {
        BoUnwindState state = {};
        const std::uintptr_t needle = pc0 & 0x0000FFFFFFFFFFFFull;
        _Unwind_Backtrace(boUnwindCb, &state);
        if (g_boBtSampleCount == 0 && state.count > 0)
        {
            g_boBtSampleCount = state.count;
            for (int ii = 0; ii < state.count; ++ii)
            {
                g_boBtSample[ii] = state.pcs[ii];
            }
        }
        for (int ii = 0; ii + 1 < state.count; ++ii)
        {
            const std::uintptr_t pc = state.pcs[ii];
            if (pc == needle || (pc > needle && pc - needle <= 16) || (needle > pc && needle - pc <= 16))
            {
                return state.pcs[ii + 1];
            }
        }
        return 0;
    }

    struct AllocSite
    {
        std::uintptr_t pc;
        std::uint64_t liveBytes;
        std::uint64_t lastDumpBytes;
        std::uint64_t totalBytes;
        std::uint64_t totalBlocks;
        std::uint64_t failures;
        std::uint64_t failBytes;
        std::uint64_t failMaxBytes;
        std::uint32_t liveBlocks;
        std::uint32_t reserved;
    };

    AllocSite g_sites[kSiteCount] = {};

    // 4K-aligned memalign callers (page-aligned BOs) keyed by the caller of the memalign caller. Only filled for
    // alignment == 4096 so __builtin_return_address(1) is only evaluated on the Mesa/audio paths that keep frame
    // pointers (astcenc/dav1d use smaller alignments and astcenc has no frame pointer).
    struct BoCaller
    {
        std::uintptr_t pc;
        std::uint64_t liveBytes;
        std::uint64_t lastDumpBytes;
        std::uint64_t totalBytes;
        std::uint64_t blocks;
        std::uint64_t failures;
        std::uint64_t frees;
        std::uint64_t freedBytes;
        std::uint32_t liveBlocks;
        std::uint32_t reserved;
    };

    struct BoBucket
    {
        std::uint64_t liveBytes;
        std::uint64_t totalBytes;
        std::uint64_t allocs;
        std::uint64_t failures;
        std::uint64_t frees;
        std::uint64_t freedBytes;
        std::uint32_t liveBlocks;
        std::uint32_t reserved;
    };

    BoCaller g_boCallers[kBoCallerCount] = {};
    BoBucket g_boBuckets[kBoBucketCount] = {};
    std::uint64_t g_boCallerDropped = 0;

    // Separate arrays rather than a struct: this is ~10 MB of BSS whose every byte is walked by the linker and the
    // runtime before main, and keeping the hot pointer array dense keeps the probe's own cost down.
    std::uint32_t g_bucket[kBucketCount] = {};
    std::uintptr_t g_nodePtr[kNodeCount] = {};
    std::uint32_t g_nodeSite[kNodeCount] = {};
    std::uint32_t g_nodeBytes[kNodeCount] = {};
    std::uint32_t g_nodeNext[kNodeCount] = {};
    std::uint16_t g_nodeVia[kNodeCount] = {};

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
    std::uint64_t g_failLines = 0;

    thread_local bool t_inside = false;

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

    inline std::size_t boCallerSlot(std::uintptr_t pc)
    {
        return static_cast<std::size_t>(((pc >> 2) * 0x9E3779B97F4A7C15ull) >> 54) & (kBoCallerCount - 1);
    }

    inline std::size_t boBucketFor(std::size_t bytes)
    {
        const std::uint64_t kb = (static_cast<std::uint64_t>(bytes) + 1023ull) >> 10;
        for (std::size_t i = 0; i + 1 < kBoBucketCount; ++i)
        {
            if (kb <= kBoBucketEdgesKb[i])
            {
                return i;
            }
        }
        return kBoBucketCount - 1;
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

    // Called with g_lock held. Returns index+1 of the record, or 0 when the caller table is full.
    std::uint32_t boCallerForLocked(std::uintptr_t pc)
    {
        if (pc == 0)
        {
            return 0;
        }
        const std::size_t slot = boCallerSlot(pc);
        for (std::size_t probe = 0; probe < kBoCallerCount; ++probe)
        {
            const std::size_t at = (slot + probe) & (kBoCallerCount - 1);
            if (g_boCallers[at].pc == pc)
            {
                return static_cast<std::uint32_t>(at + 1);
            }
            if (g_boCallers[at].pc == 0)
            {
                g_boCallers[at].pc = pc;
                return static_cast<std::uint32_t>(at + 1);
            }
        }
        return 0;
    }

    // Called with g_lock held.
    void insertLocked(void *p, std::size_t bytes, std::uint32_t site, std::uint16_t via)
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
        g_nodeVia[index] = via;
        g_bucket[bucket] = link;
        g_liveBytes += bytes;
        ++g_trackedBlocks;
    }

    // Called with g_lock held. Returns true when the pointer was one of the tracked blocks.
    bool removeLocked(void *p, std::size_t &bytesOut, std::uint32_t &siteOut, std::uint16_t &viaOut)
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
                viaOut = g_nodeVia[index];
                g_liveBytes -= bytesOut;
                --g_trackedBlocks;
                return true;
            }
            previous = link;
            link = g_nodeNext[index];
        }
        return false;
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

    struct FailEntry
    {
        std::uint64_t failures;
        std::uint64_t failBytes;
        std::uint64_t maxBytes;
        std::uint64_t live;
        std::uintptr_t pc;
    };

    struct BoEntry
    {
        std::uint64_t live;
        std::uint64_t delta;
        std::uint64_t total;
        std::uint64_t blocks;
        std::uint64_t failures;
        std::uint64_t frees;
        std::uint64_t freedBytes;
        std::uint32_t liveBlocks;
        std::uintptr_t pc;
    };

    void dumpAllocations(const char *pReason, std::size_t pRequestBytes, std::uintptr_t pFailPc);

    void recordAllocation(void *p, std::size_t bytes, std::uintptr_t pc, std::uintptr_t pViaPc = 0,
                          const char *pFailReason = "alloc_fail")
    {
        if (t_inside)
        {
            return;
        }

        bool wantDump = false;
        bool lineFailure = false;
        const char *reason = nullptr;
        std::size_t requestBytes = 0;
        std::uintptr_t failPc = 0;
        std::uint64_t failSiteCount = 0;

        lockProbe();
        const std::uint32_t siteIndex = siteForLocked(pc);
        AllocSite &site = g_sites[siteIndex];
        ++site.totalBlocks;
        site.totalBytes += bytes;
        std::uint16_t viaSlot = 0;
        std::size_t boBucket = 0;
        if (pViaPc != 0)
        {
            viaSlot = static_cast<std::uint16_t>(boCallerForLocked(pViaPc));
            if (viaSlot == 0)
            {
                ++g_boCallerDropped;
            }
            boBucket = boBucketFor(bytes);
        }
        if (p == nullptr)
        {
            ++site.failures;
            site.failBytes += bytes;
            if (bytes > site.failMaxBytes)
            {
                site.failMaxBytes = bytes;
            }
            failPc = pc;
            failSiteCount = site.failures;
            if (pViaPc != 0)
            {
                ++g_boBuckets[boBucket].failures;
                if (viaSlot != 0)
                {
                    ++g_boCallers[viaSlot - 1].failures;
                }
            }
            if (g_failureDumps < 4)
            {
                ++g_failureDumps;
                wantDump = true;
                reason = pFailReason;
                requestBytes = bytes;
            }
            if (g_failLines < kMaxFailLines)
            {
                ++g_failLines;
                lineFailure = true;
            }
        }
        else
        {
            if (bytes >= kTrackMinBytes)
            {
                site.liveBytes += bytes;
                ++site.liveBlocks;
                insertLocked(p, bytes, siteIndex, viaSlot);
                g_totalBytes += bytes;
                if (pViaPc != 0)
                {
                    BoBucket &bucket = g_boBuckets[boBucket];
                    bucket.liveBytes += bytes;
                    bucket.totalBytes += bytes;
                    bucket.allocs += 1;
                    ++bucket.liveBlocks;
                    if (viaSlot != 0)
                    {
                        BoCaller &caller = g_boCallers[viaSlot - 1];
                        caller.liveBytes += bytes;
                        caller.totalBytes += bytes;
                        caller.blocks += 1;
                        ++caller.liveBlocks;
                    }
                }
                if (g_liveBytes >= g_nextDumpBytes)
                {
                    g_nextDumpBytes = g_liveBytes + kDumpStepBytes;
                    wantDump = true;
                    reason = "grow";
                }
            }
            else if (pViaPc != 0)
            {
                // Page-aligned memaligns are normally well above the tracking floor; count any that are not.
                BoBucket &bucket = g_boBuckets[boBucket];
                bucket.totalBytes += bytes;
                bucket.allocs += 1;
                if (viaSlot != 0)
                {
                    BoCaller &caller = g_boCallers[viaSlot - 1];
                    caller.totalBytes += bytes;
                    caller.blocks += 1;
                }
            }
        }
        unlockProbe();

        if (lineFailure)
        {
            t_inside = true;
            std::fprintf(stdout, "[alloc-fail] off=0x%llx req_kb=%lu site_fails=%llu\n",
                         static_cast<unsigned long long>(failPc - reinterpret_cast<std::uintptr_t>(&openyammAllocTraceAnchor)),
                         static_cast<unsigned long>(bytes >> 10), static_cast<unsigned long long>(failSiteCount));
            std::fflush(stdout);
            t_inside = false;
        }
        if (wantDump)
        {
            dumpAllocations(reason != nullptr ? reason : "grow", requestBytes, failPc);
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
        std::uint16_t via = 0;
        if (removeLocked(p, bytes, siteIndex, via))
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
            if (via != 0)
            {
                BoCaller &caller = g_boCallers[via - 1];
                if (caller.liveBytes >= bytes)
                {
                    caller.liveBytes -= bytes;
                }
                else
                {
                    caller.liveBytes = 0;
                }
                if (caller.liveBlocks > 0)
                {
                    --caller.liveBlocks;
                }
                ++caller.frees;
                caller.freedBytes += bytes;
                BoBucket &bucket = g_boBuckets[boBucketFor(bytes)];
                if (bucket.liveBytes >= bytes)
                {
                    bucket.liveBytes -= bytes;
                }
                else
                {
                    bucket.liveBytes = 0;
                }
                if (bucket.liveBlocks > 0)
                {
                    --bucket.liveBlocks;
                }
                ++bucket.frees;
                bucket.freedBytes += bytes;
            }
        }
        unlockProbe();
    }

    void dumpAllocations(const char *pReason, std::size_t pRequestBytes, std::uintptr_t pFailPc)
    {
        if (t_inside)
        {
            return;
        }
        t_inside = true;
        const std::uintptr_t anchor = reinterpret_cast<std::uintptr_t>(&openyammAllocTraceAnchor);

        TopEntry topDelta[kTopDelta] = {};
        TopEntry topLive[kTopLive] = {};
        FailEntry topFail[kTopFail] = {};
        BoEntry topBo[kTopBoCallers] = {};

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
            if (site.failures > 0)
            {
                FailEntry fail = {};
                fail.pc = site.pc;
                fail.failures = site.failures;
                fail.failBytes = site.failBytes;
                fail.maxBytes = site.failMaxBytes;
                fail.live = site.liveBytes;
                int freeSlot = -1;
                for (int k = 0; k < kTopFail; ++k)
                {
                    if (topFail[k].failures == 0 || fail.failures > topFail[k].failures)
                    {
                        freeSlot = k;
                        break;
                    }
                }
                if (freeSlot >= 0)
                {
                    for (int k = kTopFail - 1; k > freeSlot; --k)
                    {
                        topFail[k] = topFail[k - 1];
                    }
                    topFail[freeSlot] = fail;
                }
            }
        }

        std::uint64_t boLiveBytes = 0;
        std::uint64_t boLiveBlocks = 0;
        std::uint64_t boTotalBytes = 0;
        std::uint64_t boAllocs = 0;
        std::uint64_t boFailures = 0;
        for (std::size_t i = 0; i < kBoBucketCount; ++i)
        {
            boLiveBytes += g_boBuckets[i].liveBytes;
            boLiveBlocks += g_boBuckets[i].liveBlocks;
            boTotalBytes += g_boBuckets[i].totalBytes;
            boAllocs += g_boBuckets[i].allocs;
            boFailures += g_boBuckets[i].failures;
        }
        for (std::size_t i = 0; i < kBoCallerCount; ++i)
        {
            const BoCaller &caller = g_boCallers[i];
            if (caller.pc == 0)
            {
                continue;
            }
            BoEntry entry = {};
            entry.pc = caller.pc;
            entry.live = caller.liveBytes;
            entry.delta = caller.liveBytes > caller.lastDumpBytes ? caller.liveBytes - caller.lastDumpBytes : 0;
            entry.total = caller.totalBytes;
            entry.blocks = caller.blocks;
            entry.failures = caller.failures;
            entry.frees = caller.frees;
            entry.freedBytes = caller.freedBytes;
            entry.liveBlocks = caller.liveBlocks;
            int freeSlot = -1;
            for (int k = 0; k < kTopBoCallers; ++k)
            {
                if (topBo[k].live == 0 || entry.live > topBo[k].live)
                {
                    freeSlot = k;
                    break;
                }
            }
            if (freeSlot >= 0)
            {
                for (int k = kTopBoCallers - 1; k > freeSlot; --k)
                {
                    topBo[k] = topBo[k - 1];
                }
                topBo[freeSlot] = entry;
            }
        }

        std::fprintf(stdout,
                     "[alloc] n=%llu reason=%s req_kb=%lu fail_off=0x%llx live_mb=%lu tracked_blocks=%llu "
                     "total_mb=%llu dropped=%llu\n",
                     static_cast<unsigned long long>(g_dumpCount), pReason != nullptr ? pReason : "?",
                     static_cast<unsigned long>(pRequestBytes >> 10),
                     static_cast<unsigned long long>(pFailPc != 0 ? pFailPc - anchor : 0ull),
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
        for (int k = 0; k < kTopFail; ++k)
        {
            if (topFail[k].failures == 0)
            {
                break;
            }
            std::fprintf(stdout,
                         "[alloc-fail-site] rank=%d off=0x%llx fails=%llu req_kb_total=%lu max_kb=%lu live_kb=%lu\n",
                         k + 1, static_cast<unsigned long long>(topFail[k].pc - anchor),
                         static_cast<unsigned long long>(topFail[k].failures),
                         static_cast<unsigned long>(topFail[k].failBytes >> 10),
                         static_cast<unsigned long>(topFail[k].maxBytes >> 10),
                         static_cast<unsigned long>(topFail[k].live >> 10));
        }
        std::fprintf(stdout,
                     "[bo] live_kb=%lu live_blocks=%llu allocs=%llu total_kb=%lu fails=%llu callers_dropped=%llu\n",
                     static_cast<unsigned long>(boLiveBytes >> 10),
                     static_cast<unsigned long long>(boLiveBlocks), static_cast<unsigned long long>(boAllocs),
                     static_cast<unsigned long>(boTotalBytes >> 10), static_cast<unsigned long long>(boFailures),
                     static_cast<unsigned long long>(g_boCallerDropped));
        for (std::size_t i = 0; i < kBoBucketCount; ++i)
        {
            const BoBucket &bucket = g_boBuckets[i];
            if (bucket.allocs == 0 && bucket.failures == 0)
            {
                continue;
            }
            std::fprintf(stdout,
                         "[bo-size] range=%s live_kb=%lu live_blocks=%u allocs=%llu total_kb=%lu fails=%llu "
                         "frees=%llu freed_kb=%lu\n",
                         kBoBucketLabels[i], static_cast<unsigned long>(bucket.liveBytes >> 10), bucket.liveBlocks,
                         static_cast<unsigned long long>(bucket.allocs),
                         static_cast<unsigned long>(bucket.totalBytes >> 10),
                         static_cast<unsigned long long>(bucket.failures),
                         static_cast<unsigned long long>(bucket.frees),
                         static_cast<unsigned long>(bucket.freedBytes >> 10));
        }
        for (int k = 0; k < kTopBoCallers; ++k)
        {
            if (topBo[k].live == 0)
            {
                break;
            }
            std::fprintf(stdout,
                         "[bo-caller] rank=%d off=0x%llx live_kb=%lu delta_kb=%lu total_kb=%lu blocks=%llu "
                         "live_blocks=%u fails=%llu frees=%llu freed_kb=%lu\n",
                         k + 1, static_cast<unsigned long long>(topBo[k].pc - anchor),
                         static_cast<unsigned long>(topBo[k].live >> 10),
                         static_cast<unsigned long>(topBo[k].delta >> 10),
                         static_cast<unsigned long>(topBo[k].total >> 10),
                         static_cast<unsigned long long>(topBo[k].blocks), topBo[k].liveBlocks,
                         static_cast<unsigned long long>(topBo[k].failures),
                         static_cast<unsigned long long>(topBo[k].frees),
                         static_cast<unsigned long>(topBo[k].freedBytes >> 10));
        }
        if (g_boBtSampleCount > 0)
        {
            std::fprintf(stdout, "[bo-bt] frames=%d", g_boBtSampleCount);
            for (int k = 0; k < g_boBtSampleCount; ++k)
            {
                std::fprintf(stdout, " off=0x%llx",
                             static_cast<unsigned long long>(g_boBtSample[k] - anchor));
            }
            std::fprintf(stdout, "\n");
        }
        for (std::size_t i = 0; i < kSiteCount; ++i)
        {
            g_sites[i].lastDumpBytes = g_sites[i].liveBytes;
        }
        for (std::size_t i = 0; i < kBoCallerCount; ++i)
        {
            g_boCallers[i].lastDumpBytes = g_boCallers[i].liveBytes;
        }
        unlockProbe();

        std::fflush(stdout);
        t_inside = false;
    }

    void *newAllocation(std::size_t bytes, std::uintptr_t caller, bool pThrow)
    {
        void *p = __real_malloc(bytes);
        recordAllocation(p, bytes, caller, 0, pThrow ? "bad_alloc" : "new_nothrow");
        if (p == nullptr && pThrow)
        {
            throw std::bad_alloc();
        }
        return p;
    }
}

// Global operator new lives here so a `new` request is attributed to the code that wrote `new`, not to the middle of
// libstdc++'s operator new. It calls __real_malloc directly: going through std::malloc let the compiler treat the
// call as a builtin that cannot observe the trace state and drop the caller around the linker-wrapped call, which is
// why 190 attributed every `new` to _Znwm+0x14.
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
        releaseAllocation(p);
        __real_free(p);
    }
}

void operator delete[](void *p) noexcept
{
    if (p != nullptr)
    {
        releaseAllocation(p);
        __real_free(p);
    }
}

void operator delete(void *p, std::size_t) noexcept
{
    if (p != nullptr)
    {
        releaseAllocation(p);
        __real_free(p);
    }
}

void operator delete[](void *p, std::size_t) noexcept
{
    if (p != nullptr)
    {
        releaseAllocation(p);
        __real_free(p);
    }
}

extern "C" void *__wrap_malloc(std::size_t bytes)
{
    if (t_inside)
    {
        return __real_malloc(bytes);
    }
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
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
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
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
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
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
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    std::uintptr_t via = 0;
    if (alignment == kBoPageAlignment)
    {
        // Only the page-aligned BO path is asked for its caller's caller: the callers that use this alignment keep
        // frame pointers, while some smaller-alignment callers (astcenc) do not and a frame-walk there could fault.
        // Unwind tables work regardless of frame pointers, and suppress the trace wrapper while reading them.
        const bool wasInside = t_inside;
        t_inside = true;
        via = captureBoVia(pc);
        t_inside = wasInside;
        if (via == 0)
        {
            via = 1;
        }
    }
    void *p = __real_memalign(alignment, bytes);
    recordAllocation(p, bytes, pc, via);
    return p;
}

extern "C" std::size_t __wrap_malloc_usable_size(void *p)
{
    return __real_malloc_usable_size != nullptr ? __real_malloc_usable_size(p) : 0;
}

// Called from the existing allocation failure paths. No-op unless a trace build compiled this file.
extern "C" void openyammAllocDump(const char *pReason)
{
    dumpAllocations(pReason != nullptr ? pReason : "external", 0, 0);
}

#else

extern "C" void openyammAllocDump(const char *)
{
}

#endif
