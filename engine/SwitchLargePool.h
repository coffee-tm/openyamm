#pragma once

#include <cstddef>

// Switch: where an allocation that has to be contiguous comes from.
//
// The console's libc grows one arena with sbrk and never gives a page back, and it has no mmap fallback for a large
// request the way a desktop libc does. So after a load has shredded the arena, a 16 MB request fails while a gigabyte
// is still free inside it - which is what the texture uploads and the load's large vectors were hitting (the
// [gl-alloc] lines: a=2048 b=2048 err=0x505 with fordblks=1208 MB in 264 281 fragments).
//
// This region is taken at startup, before a load has had a chance to fragment the heap, and divided into
// power-of-two blocks. A block keeps its address for the life of the process, so the region never fragments and never
// needs compacting - the two things a general-purpose arena on this platform cannot promise.
//
// Only requests big enough to need contiguity come from here. Smaller ones stay in libc on purpose: a small request
// always fits in whatever holes the arena has, and routing them here would just grow a second arena with the same
// problem.

#if defined(OPENYAMM_SWITCH_LARGE_POOL)

namespace OpenYAMM::Engine::SwitchLargePool
{
    // The size a request has to reach to come from the region. Below it the libc arena is a fine allocator.
    inline constexpr std::size_t SmallestBlock = 1u << 20;

    // Reserves the first chunk. Called before the game allocates anything it keeps; safe to call more than once.
    void initialize();

    // A null return means the caller falls back to libc: the request is below SmallestBlock, the region cannot grow
    // any further, or initialize() could not reserve it. Falling back is not an error, it is the old behaviour.
    void *allocate(std::size_t bytes);

    // Release only ever sees a pointer owns() accepted; a stale or foreign one is ignored rather than corrupting
    // the free list.
    void release(void *p);
    bool owns(const void *p);

    // The block a live pointer was given, or 0 when p is not one of them. realloc uses it to decide whether the
    // existing block is already big enough.
    std::size_t usableSize(const void *p);

    // Counts a request this region could not serve so the log says how far off the chunk sizing is.
    void noteFallback(std::size_t bytes);
}

#else

namespace OpenYAMM::Engine::SwitchLargePool
{
    inline constexpr std::size_t SmallestBlock = static_cast<std::size_t>(-1);

    inline void initialize() {}
    inline void *allocate(std::size_t) { return nullptr; }
    inline void release(void *) {}
    inline bool owns(const void *) { return false; }
    inline std::size_t usableSize(const void *) { return 0; }
    inline void noteFallback(std::size_t) {}
}

#endif
