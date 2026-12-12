#include "engine/SwitchLargePool.h"

// For OPENYAMM_SWITCH_HAS_MALLINFO only: the failure line below has to report what the arena had left, and the probe
// header is where the platform's mallinfo availability is decided.
#include "engine/SwitchMemoryProbe.h"

#if defined(OPENYAMM_SWITCH_LARGE_POOL)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

// The libc entry points the link wraps (see the --wrap options in game/CMakeLists.txt). Declaring them here is what
// lets the region take its chunks from the real allocator instead of from itself.
extern "C"
{
void *__real_malloc(std::size_t bytes);
void __real_free(void *p);
void *__real_calloc(std::size_t count, std::size_t size);
void *__real_realloc(void *p, std::size_t bytes);
void *__real_memalign(std::size_t alignment, std::size_t bytes);
// Weak because newlib may not export it at all: a build without it links with the reference resolving to null, and
// only the path that asks libc for a size that is not ours ever notices.
std::size_t __real_malloc_usable_size(void *p) __attribute__((weak));
}

namespace
{
    // A page of bookkeeping in front of every block keeps the caller's pointer page aligned - what the driver, the
    // decoders' SIMD paths and any DMA want - and leaves the header out of the caller's bytes.
    constexpr std::size_t kHeaderBytes = 4096;

    // Power of two, so a block never has to be split and an address never has to move. The waste is small in
    // practice because the things that reach this size are mostly power-of-two already (a 2048x2048 RGBA texture is
    // exactly 16 MB); the odd ones, like a 4096x1455 surface at 23.8 MB, round up to 32 MB.
    constexpr std::size_t kBlockSizes[] = {
        1u << 20, 2u << 20, 4u << 20, 8u << 20, 16u << 20, 32u << 20, 64u << 20,
    };
    constexpr std::size_t kBlockClassCount = sizeof(kBlockSizes) / sizeof(kBlockSizes[0]);

    // Taken on demand, not up front: a chunk that is never needed is memory the rest of the game could have used.
    // Each chunk is one contiguous sbrk extension, so taking it early is what keeps its blocks contiguous.
    constexpr std::size_t kChunkBytes = 256u << 20;
    // The ceiling is a budget in the strict sense: this region is carved out of the one arena the whole process
    // shares, so every chunk it holds is a chunk libc cannot hand out. It was six (1.5 GB) and that is what made the
    // console freeze on the first world frame - the arena read used=3185 total=3189 with four megabytes left while
    // half a gigabyte sat idle in blocks this region had already carved and could not put back. Four chunks (1 GB)
    // is below the live peak this pool has ever needed plus the spare the libc side keeps: the request that no
    // longer fits here falls back to libc, which is the old behaviour, not a new failure.
    constexpr std::size_t kMaxChunks = 4;

    struct BlockHeader
    {
        std::uint32_t magic;
        std::uint32_t blockClass;
        std::size_t usable;
    };

    constexpr std::uint32_t kBlockMagic = 0x4F4C5047u; // "OLPG"
    constexpr std::uint32_t kBlockReleased = 0x52454C53u; // "RELS"

    struct Chunk
    {
        unsigned char *base;
        std::size_t bytes;
        std::size_t carved;
    };

    std::mutex g_mutex;
    Chunk g_chunks[kMaxChunks] = {};
    std::size_t g_chunkCount = 0;
    // Published for owns(), which runs on every free and therefore cannot take the lock.
    std::atomic<std::size_t> g_publishedChunks{0};
    void *g_freeList[kBlockClassCount] = {};
    std::size_t g_blockCount[kBlockClassCount] = {};
    // Per class, what has ever been carved and what is live in it. The gap is memory this region holds that no
    // request can use: blocks are never reused across classes, so a class that spiked and went quiet keeps its
    // space for the life of the process. That gap is what the [pool] line reports as idle_mb, and it is the number
    // to watch when the total has to be argued down again.
    std::size_t g_carvedBytes[kBlockClassCount] = {};
    std::size_t g_liveBytes[kBlockClassCount] = {};
    std::size_t g_used = 0;
    std::size_t g_peak = 0;
    std::size_t g_reportedPeak = 0;
    std::size_t g_acquisitions = 0;
    std::size_t g_prefetchAttempts = 0;
    std::size_t g_fallbacks = 0;
    std::size_t g_fallbackBytes = 0;

    std::size_t classFor(std::size_t bytes)
    {
        for (std::size_t index = 0; index < kBlockClassCount; ++index)
        {
            if (kBlockSizes[index] >= bytes)
            {
                return index;
            }
        }
        return kBlockClassCount;
    }

    // Called with the lock held. Prints, because a chunk is taken at most kMaxChunks times and the line is what says
    // how far the sizing is off - and the stream's own buffer is far below SmallestBlock, so writing it cannot recurse
    // back into allocate() and wait on the lock this caller already holds. One fprintf per line rather than an ostream
    // chain: the chain emits a character at a time under the stdio lock, and against the [stage] lines written from
    // the render thread that produced interleaved halves in the log (tid=0x[pool] peak_mb=e9e8153704a8).
    bool acquireChunkLocked()
    {
        if (g_chunkCount >= kMaxChunks)
        {
            return false;
        }

        // 128 MB is the floor: a chunk has to hold the largest block plus its header, or one class could never be
        // served from it.
        for (std::size_t bytes = kChunkBytes; bytes >= (128u << 20); bytes /= 2)
        {
            void *base = __real_memalign(kHeaderBytes, bytes);
            if (base == nullptr)
            {
                continue;
            }

            Chunk &chunk = g_chunks[g_chunkCount++];
            chunk.base = static_cast<unsigned char *>(base);
            chunk.bytes = bytes;
            chunk.carved = 0;
            ++g_acquisitions;
            g_publishedChunks.store(g_chunkCount, std::memory_order_release);

            fprintf(stdout, "[pool] chunk_mb=%lu chunks=%lu used_mb=%lu peak_mb=%lu\n",
                    static_cast<unsigned long>(bytes >> 20), static_cast<unsigned long>(g_chunkCount),
                    static_cast<unsigned long>(g_used >> 20), static_cast<unsigned long>(g_peak >> 20));
            fflush(stdout);
            return true;
        }

        return false;
    }

    // A block kept its address, so its header is always at the same offset. Note the header is read before the lock:
    // the caller owns the block, and the values it holds cannot change while it does.
    BlockHeader *headerOf(void *p)
    {
        return reinterpret_cast<BlockHeader *>(static_cast<unsigned char *>(p) - kHeaderBytes);
    }
}

namespace
{
    // The moment the heap says no. Until this line existed the only record of a failed allocation was the exception it
    // became, and by then the size, the arena and the fragment count were gone - [gl-alloc] only covers the GL calls.
    // "what= malloc request_kb=512 free_mb=650 ordblks=256823" says in one line whether the request was too large for
    // any hole (fragmentation) or the arena was actually empty (budget). Four lines, then silence: an out-of-memory
    // heap repeats itself and the repeats say nothing new.
    //
    // Written with fprintf through the already-open stdio buffer, never with an ostream chain and never into a string:
    // this runs at the exact moment allocating anything else will fail.
    void reportAllocationFailure(const char *pWhat, std::size_t bytes)
    {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 4)
        {
            return;
        }

#if defined(OPENYAMM_SWITCH_HAS_MALLINFO)
        const struct mallinfo info = mallinfo();
        fprintf(stdout, "[oom] what=%s request_kb=%lu arena_mb=%lu free_mb=%lu ordblks=%d hblks=%d\n",
                pWhat, static_cast<unsigned long>(bytes >> 10),
                static_cast<unsigned long>(static_cast<uint64_t>(info.arena) >> 20),
                static_cast<unsigned long>(static_cast<uint64_t>(info.fordblks) >> 20), info.ordblks,
                info.hblks);
        fflush(stdout);
#else
        fprintf(stdout, "[oom] what=%s request_kb=%lu\n", pWhat, static_cast<unsigned long>(bytes >> 10));
        fflush(stdout);
#endif
    }
}

void OpenYAMM::Engine::SwitchLargePool::initialize()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_chunkCount != 0)
    {
        return;
    }
    if (!acquireChunkLocked())
    {
        fprintf(stdout, "[pool] unavailable; requests of %lu MB and up stay in the libc arena\n",
                static_cast<unsigned long>(SmallestBlock >> 20));
        fflush(stdout);
    }
}

void *OpenYAMM::Engine::SwitchLargePool::allocate(std::size_t bytes)
{
    const std::size_t blockClass = classFor(bytes);
    if (blockClass == kBlockClassCount)
    {
        return nullptr;
    }

    void *result = nullptr;
    bool report = false;
    std::size_t used = 0;
    std::size_t peak = 0;
    std::size_t carved = 0;
    std::size_t chunkBytes = 0;
    std::size_t blocks = 0;
    std::size_t fallbacks = 0;
    std::size_t idle = 0;
    // Live megabytes per class, in class order (1, 2, 4, 8, 16, 32, 64). Fixed buffer: this runs where an allocation
    // has just failed often enough that a std::string here would be the next failure.
    char liveText[160] = {};

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        unsigned char *payload = static_cast<unsigned char *>(g_freeList[blockClass]);
        if (payload != nullptr)
        {
            // The link of a free block lives in the caller's first eight bytes; nothing else in it is live.
            g_freeList[blockClass] = *reinterpret_cast<void **>(payload);
        }
        else
        {
            const std::size_t stride = kBlockSizes[blockClass] + kHeaderBytes;
            if (g_chunkCount == 0 || g_chunks[g_chunkCount - 1].carved + stride > g_chunks[g_chunkCount - 1].bytes)
            {
                if (!acquireChunkLocked())
                {
                    return nullptr;
                }
            }

            Chunk &chunk = g_chunks[g_chunkCount - 1];
            if (chunk.carved + stride > chunk.bytes)
            {
                return nullptr;
            }

            payload = chunk.base + chunk.carved + kHeaderBytes;
            chunk.carved += stride;
            ++g_blockCount[blockClass];
            g_carvedBytes[blockClass] += kBlockSizes[blockClass];

            // The next chunk is taken while this one still has room, not when it runs out. A chunk asked for at the
            // moment the previous one is exhausted tends to arrive after the load has already spent the headroom a
            // contiguous 256 MB needs, and a chunk that fails to arrive is the whole point of the pool lost. The
            // reserve costs at most the 64 MB of tail the rule leaves, and only while the pool is live.
            if (g_chunkCount < kMaxChunks && (chunk.bytes - chunk.carved) < kBlockSizes[kBlockClassCount - 1]
                && g_prefetchAttempts < (kMaxChunks + 2))
            {
                ++g_prefetchAttempts;
                static_cast<void>(acquireChunkLocked());
            }
        }

        BlockHeader *header = headerOf(payload);
        header->magic = kBlockMagic;
        header->blockClass = static_cast<std::uint32_t>(blockClass);
        header->usable = kBlockSizes[blockClass];

        g_used += kBlockSizes[blockClass];
        g_liveBytes[blockClass] += kBlockSizes[blockClass];
        if (g_used > g_peak)
        {
            g_peak = g_used;
        }

        // Peak is the number the chunk sizing is read from, so it has to be visible without a per-allocation line.
        if (g_peak >= g_reportedPeak + (64u << 20))
        {
            g_reportedPeak = g_peak;
            report = true;
            used = g_used;
            peak = g_peak;
            carved = g_chunks[g_chunkCount - 1].carved;
            chunkBytes = g_chunks[g_chunkCount - 1].bytes;
            blocks = g_blockCount[blockClass];
            fallbacks = g_fallbacks;

            int at = 0;
            for (std::size_t index = 0; index < kBlockClassCount && at < static_cast<int>(sizeof(liveText)) - 12; ++index)
            {
                idle += g_carvedBytes[index] - g_liveBytes[index];
                at += snprintf(liveText + at, sizeof(liveText) - static_cast<std::size_t>(at), "%s%lu",
                               index == 0 ? "" : ",", static_cast<unsigned long>(g_liveBytes[index] >> 20));
            }
        }

        result = payload;
    }

    if (report)
    {
        fprintf(stdout,
                "[pool] peak_mb=%lu used_mb=%lu idle_mb=%lu chunk_mb=%lu carved_mb=%lu blocks=%lu fallback=%lu live_mb=%s\n",
                static_cast<unsigned long>(peak >> 20), static_cast<unsigned long>(used >> 20),
                static_cast<unsigned long>(idle >> 20), static_cast<unsigned long>(chunkBytes >> 20),
                static_cast<unsigned long>(carved >> 20), static_cast<unsigned long>(blocks),
                static_cast<unsigned long>(fallbacks), liveText);
        fflush(stdout);
    }

    return result;
}

void OpenYAMM::Engine::SwitchLargePool::release(void *p)
{
    if (p == nullptr)
    {
        return;
    }

    BlockHeader *header = headerOf(p);
    if (header->magic != kBlockMagic)
    {
        // A second free of the same block, or a pointer that arrived through one of the unwrapped entry points. Doing
        // nothing keeps the free list intact; the old behaviour here was corrupting the heap.
        return;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    header->magic = kBlockReleased;
    g_used -= header->usable;
    g_liveBytes[header->blockClass] -= header->usable;
    *reinterpret_cast<void **>(p) = g_freeList[header->blockClass];
    g_freeList[header->blockClass] = p;
}

bool OpenYAMM::Engine::SwitchLargePool::owns(const void *p)
{
    const std::size_t chunks = g_publishedChunks.load(std::memory_order_acquire);
    const unsigned char *address = static_cast<const unsigned char *>(p);
    for (std::size_t index = 0; index < chunks; ++index)
    {
        const Chunk &chunk = g_chunks[index];
        if (address >= chunk.base && address < chunk.base + chunk.bytes)
        {
            return true;
        }
    }
    return false;
}

std::size_t OpenYAMM::Engine::SwitchLargePool::usableSize(const void *p)
{
    if (p == nullptr || !owns(p))
    {
        return 0;
    }
    const BlockHeader *header = reinterpret_cast<const BlockHeader *>(static_cast<const unsigned char *>(p) - kHeaderBytes);
    return header->magic == kBlockMagic ? header->usable : 0;
}

void OpenYAMM::Engine::SwitchLargePool::noteFallback(std::size_t bytes)
{
    bool report = false;
    std::size_t count = 0;
    std::size_t total = 0;
    std::size_t chunks = 0;
    std::size_t used = 0;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_fallbackBytes += bytes;
        count = ++g_fallbacks;
        // The first few say what the shape of the shortfall is; the rest are the same line again.
        report = count <= 8;
        total = g_fallbackBytes;
        chunks = g_chunkCount;
        used = g_used;
    }

    if (report)
    {
        fprintf(stdout, "[pool] fell_back request_kb=%lu count=%lu total_mb=%lu chunks=%lu used_mb=%lu\n",
                static_cast<unsigned long>(bytes >> 10), static_cast<unsigned long>(count),
                static_cast<unsigned long>(total >> 20), static_cast<unsigned long>(chunks),
                static_cast<unsigned long>(used >> 20));
        fflush(stdout);
    }
}

extern "C" void *__wrap_malloc(std::size_t bytes)
{
    if (bytes >= OpenYAMM::Engine::SwitchLargePool::SmallestBlock)
    {
        if (void *block = OpenYAMM::Engine::SwitchLargePool::allocate(bytes))
        {
            return block;
        }
        OpenYAMM::Engine::SwitchLargePool::noteFallback(bytes);
    }

    void *fallback = __real_malloc(bytes);
    if (fallback == nullptr)
    {
        reportAllocationFailure("malloc", bytes);
    }
    return fallback;
}

extern "C" void __wrap_free(void *p)
{
    if (p == nullptr)
    {
        return;
    }
    if (OpenYAMM::Engine::SwitchLargePool::owns(p))
    {
        OpenYAMM::Engine::SwitchLargePool::release(p);
        return;
    }
    __real_free(p);
}

extern "C" void *__wrap_calloc(std::size_t count, std::size_t size)
{
    if (size != 0 && count > (static_cast<std::size_t>(-1) / size))
    {
        return nullptr;
    }

    const std::size_t bytes = count * size;
    if (bytes >= OpenYAMM::Engine::SwitchLargePool::SmallestBlock)
    {
        if (void *block = OpenYAMM::Engine::SwitchLargePool::allocate(bytes))
        {
            std::memset(block, 0, bytes);
            return block;
        }
        OpenYAMM::Engine::SwitchLargePool::noteFallback(bytes);
    }
    return __real_calloc(count, size);
}

extern "C" void *__wrap_realloc(void *p, std::size_t bytes)
{
    if (p == nullptr)
    {
        return __wrap_malloc(bytes);
    }

    if (!OpenYAMM::Engine::SwitchLargePool::owns(p))
    {
        // A block that is not ours stays with libc, even when it grows past SmallestBlock: moving it here would need
        // its current size, and nothing in the C library reports that for a block it owns.
        return __real_realloc(p, bytes);
    }

    const std::size_t usable = OpenYAMM::Engine::SwitchLargePool::usableSize(p);
    if (bytes == 0)
    {
        OpenYAMM::Engine::SwitchLargePool::release(p);
        return nullptr;
    }
    if (bytes <= usable)
    {
        return p;
    }

    if (void *block = OpenYAMM::Engine::SwitchLargePool::allocate(bytes))
    {
        std::memcpy(block, p, usable);
        OpenYAMM::Engine::SwitchLargePool::release(p);
        return block;
    }

    void *fallback = __real_malloc(bytes);
    if (fallback != nullptr)
    {
        std::memcpy(fallback, p, usable);
        OpenYAMM::Engine::SwitchLargePool::release(p);
    }
    return fallback;
}

extern "C" void *__wrap_memalign(std::size_t alignment, std::size_t bytes)
{
    // Every payload is page aligned, so any alignment up to that is satisfied by a block of this region.
    if (alignment <= kHeaderBytes && bytes >= OpenYAMM::Engine::SwitchLargePool::SmallestBlock)
    {
        if (void *block = OpenYAMM::Engine::SwitchLargePool::allocate(bytes))
        {
            return block;
        }
        OpenYAMM::Engine::SwitchLargePool::noteFallback(bytes);
    }
    return __real_memalign(alignment, bytes);
}

// libc works this out from a header of its own immediately in front of the pointer. A block of this region has a
// different header there, so a caller asking libc about one would read it as a size of the wrong sign rather than get
// an error - and a caller that believes that number writes past the end of the block. Answer it here instead.
extern "C" std::size_t __wrap_malloc_usable_size(void *p)
{
    if (p == nullptr)
    {
        return 0;
    }
    if (OpenYAMM::Engine::SwitchLargePool::owns(p))
    {
        return OpenYAMM::Engine::SwitchLargePool::usableSize(p);
    }
    return __real_malloc_usable_size != nullptr ? __real_malloc_usable_size(p) : 0;
}

#endif
