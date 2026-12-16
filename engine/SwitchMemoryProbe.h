#pragma once

#include "engine/StallWatchdog.h"
#include "engine/SwitchTrace.h"

// Switch bring-up diagnostics. Remove together with OPENYAMM_SWITCH_TRACE.
//
// The console has no swap file and the driver hands out one shared pool of RAM for both the CPU heap and every
// texture it uploads, so a map that fits on a desktop can starve the GPU here. These helpers count what the engine
// asks the driver to hold and report which applet the game is running in, because that decides the ceiling: a
// library applet (hbmenu started from the album) gets a few hundred megabytes, a title-takeover launch gets several
// gigabytes.
//
// Everything here is behind OPENYAMM_SWITCH, which the build sets for the whole tree, and behind OPENYAMM_SWITCH_TRACE,
// which is off in a shipping build (see SwitchTrace.h). Only the applet query needs libnx, and it is optional: the
// counters must report even if <switch.h> is unreachable from this translation unit.

#if defined(OPENYAMM_SWITCH) && (OPENYAMM_SWITCH_TRACE || OPENYAMM_SWITCH_MEMORY_REPORT)

#define OPENYAMM_SWITCH_MEMORY_PROBE 1

#if defined(__has_include)
#if __has_include(<switch.h>)
#include <switch.h>
#include <pthread.h>
#define OPENYAMM_SWITCH_APPLET_KIND 1
#endif
#endif

#endif

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <unistd.h>

// The break, read without moving it. sbrk lives in <unistd.h>, but newlib only declares it when the feature-test
// macros it is guarded by are visible, and this tree defines none of them - the include is there and the name still
// is not, which is a compile error rather than a link error. Naming it here with newlib's own signature keeps the
// probe from depending on that: sbrk(0) returns the current break and changes nothing.
extern "C" void *sbrk(ptrdiff_t);

// The allocator's own accounting, for the half of the pool that is not textures. The console gives one pool to the
// CPU heap and to every mapping the driver makes, so "how much is left" is a question about their sum, and only the
// texture half was being reported. mallinfo is newlib's (devkitA64's) and is present on every Switch build.
#if defined(__has_include)
#if __has_include(<malloc.h>)
#include <malloc.h>
#define OPENYAMM_SWITCH_HAS_MALLINFO 1
#endif
#endif

namespace OpenYAMM::Engine::SwitchProbe
{
// Bytes of texture data handed to bgfx since startup. Not a driver reading: it counts what the engine asked for,
// which is what a budget would have to cap.
inline uint64_t &uploadedTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline uint64_t &uploadedTextureCount()
{
    static uint64_t count = 0;
    return count;
}

// What the driver is still holding, as bgfx counts it (textures created minus destroyed, a compressed texture charged
// at its uncompressed equivalent). It is copied here once per frame instead of being read through bgfx::getStats() at
// every report, because <bgfx/bgfx.h> is pulled into half the tree and a breadcrumb must not need it. It is a live
// count (created minus destroyed), not a cumulative upload total, and it is tracked next to the CPU heap only to show
// which side grew around a world switch. It is NOT one accounting pool with the CPU heap: 189 measured mallinfo arena
// 3088 MB while this read 491 MB, which already exceeds the fixed used_mb=3185/total_mb=3189 quota pair and proves
// that pair is not a live sum of the two - see readHeap() below.
inline uint64_t &driverTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline void noteTextureUpload(uint64_t bytes)
{
    uploadedTextureBytes() += bytes;
    ++uploadedTextureCount();
}

// The CPU side: bytes the libc allocator has handed out and not got back (mallinfo.uordblks). It is read next to the
// driver texture bytes so a GL_OUT_OF_MEMORY can be attributed to the CPU side or the texture side; the two counters
// do not share an accounting pool (see the note above). Reading it at every stage is what makes growth visible.
inline uint64_t cpuHeapBytes()
{
#if defined(OPENYAMM_SWITCH_HAS_MALLINFO)
    const struct mallinfo info = mallinfo();
    return static_cast<uint64_t>(info.uordblks);
#else
    return 0;
#endif
}

// The three numbers that have to be read together. uordblks alone says how much is allocated and never says whether a
// request the size of the one that just failed could still be found: the console reported used_mb=3185 of total_mb=3189
// for the whole run, because that pair is the applet's committed quota and not a live reading at all, so a "the pool is
// full" conclusion drawn from it was wrong. fordblks against ordblks is what separates "no memory" from "no contiguous
// memory", and a [stage] line without them cannot answer the only question that matters.
//
// One mallinfo() call, shared: newlib's walks the free list, and at a quarter of a million fragments that walk is not
// free - three separate calls per breadcrumb would cost more than the breadcrumb.
struct HeapReading
{
    uint64_t used = 0;
    uint64_t free = 0;
    // The part of fordblks that sits at the top of the arena and can be handed back to the system by malloc_trim.
    // fordblks alone cannot say whether the free space is recoverable or trapped between live blocks, and only the
    // recoverable part is any use to the driver.
    uint64_t releasable = 0;
    int fragments = 0;
};

inline HeapReading readHeap()
{
    HeapReading reading;
#if defined(OPENYAMM_SWITCH_HAS_MALLINFO)
    const struct mallinfo info = mallinfo();
    reading.used = static_cast<uint64_t>(info.uordblks);
    reading.free = static_cast<uint64_t>(info.fordblks);
    reading.releasable = static_cast<uint64_t>(info.keepcost);
    reading.fragments = info.ordblks;
#endif
    return reading;
}

// One mallinfo() call per eight breadcrumbs. The walk is not free: newlib walks the whole chunk list under malloc's
// lock, and on this port the [stage] interval floor follows its cost linearly - 0.19-0.21 us per chunk, so 66 ms at
// 300k fragments and 94 ms at 400k (185: 1071 lines, sum(ordblks) * 0.2 us = 67.3 s of a 767 s session spent inside
// the breadcrumb itself). Sampled lines (reportStage, the crash trail) still read live. A cached reading is at most
// eight passes old, and a pass does not allocate megabytes.
inline HeapReading readHeapBatched(bool pSample)
{
    static HeapReading sCached;
    static bool sHasReading = false;
    static int sLinesSinceReading = 0;

    if (pSample || !sHasReading || ++sLinesSinceReading >= 8)
    {
        sCached = readHeap();
        sHasReading = true;
        sLinesSinceReading = 0;
    }

    return sCached;
}

// How much trim can actually take back, and where the heap is allowed to stop.
//
// keepcost is chunksize(top): the one free run that sits against the break, and the only run
// malloc_trim is able to hand back (see _malloc_trim_r - it computes extra from chunksize(top) and
// calls sbrk(-extra), nothing else). The [stage] line prints it shifted to megabytes, which is 0 on
// every line of a session and reads like "the top is occupied" when it only says "under a megabyte".
// The byte count is what separates those two, and it is what settles whether the gigabytes a world
// switch releases can ever leave the process or whether they are all stranded mid-arena.
//
// The ceiling is not a constant and not the applet quota. libgloss's _sbrk rejects any increment that
// would put the break past the stack pointer *at the moment of the call*:
//     register char * stack_ptr asm ("sp");
//     if (heap_end + incr > stack_ptr) { errno = ENOMEM; return (caddr_t)-1; }
// so the heap grows until it meets the stack, and a deeper call chain leaves it less room. Reading the
// live SP next to the break is what says whether the arena stopped because of the quota or because the
// stack was in the way.
inline uint64_t heapBreakAddress()
{
    // sbrk(0) returns the current break without moving it.
    return reinterpret_cast<uint64_t>(sbrk(0));
}

// The only form of defragmentation this port can actually perform, and it is a partial one: no API moves a live block,
// so nothing can compact the arena the way a hand-written allocator could. What can be done is to give back the free
// run at the top of it. Until that happens those pages are committed to this process and unusable by the driver, even
// though the engine never touches them again - which is how a request of a few megabytes can fail while fordblks says
// there is a gigabyte free.
//
// malloc_trim coalesces the free chunks and sbrk-shrinks the arena by whatever the top-most run allows (newlib
// declares it in <malloc.h>, next to the mallinfo that keepcost comes from). keepcost is that run, so it is read on
// both sides of the call: what trim was allowed to take, and what it managed to take.
//
// Called once per session, at the first allocation the driver could not back. The upload that failed is retried by
// its caller every frame, so the error counter that follows the call is the measurement: it stops climbing if what
// came back was enough, and it keeps climbing if it was not.
inline void reclaimHeapForDriver(const char *pCall)
{
#if defined(OPENYAMM_SWITCH_HAS_MALLINFO)
    const struct mallinfo before = mallinfo();
    const int released = malloc_trim(0);
    const struct mallinfo after = mallinfo();
    std::cout << "[reclaim] call=" << (pCall != nullptr ? pCall : "?")
              << " trim=" << released
              << " arena_mb=" << (static_cast<uint64_t>(before.arena) >> 20)
              << " free_mb=" << (static_cast<uint64_t>(before.fordblks) >> 20)
              << " keepcost_mb=" << (static_cast<uint64_t>(before.keepcost) >> 20)
              << " ordblks=" << before.ordblks
              << " -> arena_mb=" << (static_cast<uint64_t>(after.arena) >> 20)
              << " free_mb=" << (static_cast<uint64_t>(after.fordblks) >> 20)
              << " keepcost_mb=" << (static_cast<uint64_t>(after.keepcost) >> 20)
              << '\n' << std::flush;
#else
    (void)pCall;
#endif
}

// High-water marks, so one line at the end of a load says what the peak was even if the peak was two stages earlier.
// The texture peak is fed by every stage and world-switch report; the heap peak is sampled at the same places, which is
// where a load grows.
inline uint64_t &peakDriverTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline uint64_t &peakCpuHeapBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

inline void noteWatermarks(uint64_t textureBytes, uint64_t heapBytes)
{
    if (textureBytes > peakDriverTextureBytes())
    {
        peakDriverTextureBytes() = textureBytes;
    }
    if (heapBytes > peakCpuHeapBytes())
    {
        peakCpuHeapBytes() = heapBytes;
    }
}

// One line per upload, so the last line before a GL_OUT_OF_MEMORY abort names the texture that did not fit and how
// much was already resident. Printing lives here rather than at the call sites: they do not all include <iostream>.
//
// dt_ms is the time since the previous upload, which is the price of that one texture: read, decode and the driver's
// upload all happen between two of these lines, so the interval attributes a load's textures without a timer at every
// call site. A load that spends its time uploading says so here; one that does not leaves the intervals small.
inline void reportTexture(const char *pWhat, uint64_t width, uint64_t height, uint64_t levels, uint64_t bytes)
{
    static uint64_t lastUploadNanoseconds = 0;
    const uint64_t nowNanoseconds =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t sincePreviousMilliseconds =
        lastUploadNanoseconds == 0 ? 0 : (nowNanoseconds - lastUploadNanoseconds) / 1000000;
    lastUploadNanoseconds = nowNanoseconds;

    noteTextureUpload(bytes);
    std::cout << "[tex] " << pWhat << ' ' << width << 'x' << height
              << " levels=" << levels << " bytes=" << bytes
              << " dt_ms=" << sincePreviousMilliseconds
              << " texbytes=" << uploadedTextureBytes() << '\n';
    // One flush per eight uploads, not per upload: a card write here measures ~100 ms, and a map uploads a few
    // hundred textures - flushing each one put most of the load's wall clock into the log rather than the load.
    // Losing up to seven names still brackets the texture that hit GL_OUT_OF_MEMORY, and [gl-oom] is flushed.
    static uint64_t sSinceFlush = 0;
    if (++sSinceFlush >= 8)
    {
        sSinceFlush = 0;
        std::fflush(stdout);
    }
}

// What the console charges this process right now, and the ceiling it was given. Texture data handed to bgfx counts
// against the same pool as the CPU heap, so reading this at each load stage says whether the map is brushing the
// ceiling or has room to spare.
inline uint64_t processMemoryUsed()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    uint64_t value = 0;
    if (R_SUCCEEDED(svcGetInfo(&value, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)))
    {
        return value;
    }
#endif
    return 0;
}

inline uint64_t processMemoryTotal()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    uint64_t value = 0;
    if (R_SUCCEEDED(svcGetInfo(&value, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)))
    {
        return value;
    }
#endif
    return 0;
}

// The stack pointer, so a stage that reports "before" and "after" also shows how deep the call chain already sat. A
// stack that has run into its guard page jumps to zero; a 0x4 program counter with nothing mapped around SP is the
// same failure, and only the number says which of the two it was.
inline uintptr_t stackPointer()
{
#if defined(__aarch64__)
    uintptr_t pointer = 0;
    __asm__ volatile("mov %0, sp" : "=r"(pointer));
    return pointer;
#else
    return 0;
#endif
}

// One breadcrumb per load stage: memory in use, textures resident, and where the stack sits. The load of a map
// happens inside a single frame, so when it dies there is no "[swap]" line to fall back on and the last breadcrumb
// is the only thing that names the stage.
// Per-pass breadcrumbs cost a line each, and the passes run every frame; a map load is the one frame worth
// tracing. OutdoorGameView opens this for the frames it spends loading and the passes report only then.
inline bool &passTraceEnabled()
{
    static bool enabled = false;
    return enabled;
}

// A crash whose stack pointer is nowhere near the one the breadcrumbs printed happened on another thread, and that is
// the difference between "the game's own call chain is too deep" and "a helper thread died while the game waited on
// it". The id is printed with every stage so the two can be compared.
inline uintptr_t threadId()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    // A C-style cast on purpose: which <pthread.h> wins depends on include order, and the two ports disagree on
    // whether pthread_t is a struct pointer or an integer. static_cast compiles for only one of them.
    return (uintptr_t)pthread_self();
#else
    return 0;
#endif
}

// Frames to keep the "[swap] begin/end" trace open for. Set when the outdoor view finishes initializing: the crash
// comes after that point, so the frame that never prints its "end" is the frame that died.
inline int &frameTraceFramesLeft()
{
    static int frames = 0;
    return frames;
}

// Milliseconds since this counter was first touched. The log has more than one writer - bgfx traces from its own
// thread, the breadcrumbs here from the main thread - so the order two lines appear in says nothing about when they
// happened; against the card's block-buffered stdio it says even less. The number does, and it is what turns a wall of
// lines into a timeline. Relative, not wall clock: the origin is the first line that asked, which is early in startup.
inline uint64_t elapsedMilliseconds()
{
    static const auto origin = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - origin).count());
}

// GL_OUT_OF_MEMORY is the one GL error that does not stop at the call that caused it: the driver keeps answering
// 0x505 for everything it is asked for afterwards, so a single failed allocation turns into a log full of them and a
// screen missing half its textures. Counting them separately, and printing the first one with both sides of the pool,
// is what says whether the pool was full or whether one allocation was too large - the two call for opposite fixes.
inline uint64_t &glOutOfMemoryCount()
{
    static uint64_t count = 0;
    return count;
}

inline uint64_t &firstGlOutOfMemoryMilliseconds()
{
    static uint64_t milliseconds = 0;
    return milliseconds;
}

inline uint64_t &firstGlOutOfMemoryTextureBytes()
{
    static uint64_t bytes = 0;
    return bytes;
}

// Which GL call ran out. The counter alone says a frame's submission failed; naming the call separates "a texture
// this size will never fit" from "a vertex buffer of a few hundred bytes failed, so the pool has no room left at all".
inline const char *&firstGlOutOfMemoryCall()
{
    static const char *call = "unknown";
    return call;
}

// What the allocator thinks of itself at that moment. uordblks is what mallinfo counts as allocated (the number
// [stage] prints as heap_mb); fordblks is what is left in the arena and hblkhd is what came from the kernel in
// separate blocks. A large fordblks next to a failed allocation means fragmentation, not a full pool, and the two
// call for different fixes - which is the question this line exists to answer.
//
// Printed field by field rather than built into a string: this runs at the moment an allocation just failed, and
// asking the heap for a temporary is the one thing that must not happen here.
inline void printHeapLedger()
{
#if defined(OPENYAMM_SWITCH_HAS_MALLINFO)
    const struct mallinfo info = mallinfo();
    std::cout << " arena_mb=" << (static_cast<uint64_t>(info.arena) >> 20)
              << " ordblks=" << info.ordblks
              << " free_mb=" << (static_cast<uint64_t>(info.fordblks) >> 20)
              << " keepcost_mb=" << (static_cast<uint64_t>(info.keepcost) >> 20)
              // Bytes, for the same reason as on the stage line: the megabytes column cannot show
              // whether trim had a page to work with at the moment the upload failed.
              << " keepcost_bytes=" << static_cast<uint64_t>(info.keepcost)
              << " hblks=" << info.hblks
              << " hblkhd_mb=" << (static_cast<uint64_t>(info.hblkhd) >> 20);
#endif
}

inline void noteGlOutOfMemory(const char *pCall)
{
    if (glOutOfMemoryCount()++ != 0)
    {
        return;
    }
    firstGlOutOfMemoryMilliseconds() = elapsedMilliseconds();
    firstGlOutOfMemoryTextureBytes() = driverTextureBytes();
    firstGlOutOfMemoryCall() = pCall != nullptr ? pCall : "unknown";
    std::cout << "[gl-oom] first t_ms=" << firstGlOutOfMemoryMilliseconds()
              // driverTextureBytes() is the copy the main thread last stored, so the render thread only reads it here.
              << " gputex_at_oom_mb=" << (firstGlOutOfMemoryTextureBytes() >> 20)
              << " gputex_peak_mb=" << (peakDriverTextureBytes() >> 20)
              << " heap_mb=" << (cpuHeapBytes() >> 20)
              << " texcount=" << uploadedTextureCount()
              << " call=" << firstGlOutOfMemoryCall();
    printHeapLedger();
    std::cout << " used_mb=" << (processMemoryUsed() / (1024 * 1024))
              << " total_mb=" << (processMemoryTotal() / (1024 * 1024))
              << '\n' << std::flush;

    // The ledger above is the state the request died in; this is the attempt to change it. Handing the free run at the
    // top of the arena back to the system is the only thing this port can do about a pool the driver cannot find room
    // in, and the caller retries the upload every frame, so the [gl] oom counter right after it says whether it worked
    // without needing a second build to find out.
    reclaimHeapForDriver(firstGlOutOfMemoryCall());
}

// The reading of the previous [stage] line, so each one also says what the step before it cost. A stage that reports
// dt_ms=11000 is the stage that took the time; the ones around it are innocent.
inline uint64_t &lastStageMilliseconds()
{
    static uint64_t milliseconds = 0;
    return milliseconds;
}

// used_mb costs an svcGetInfo, and the kernel-side accounting behind InfoType_UsedMemorySize is not free either: on
// the port a breadcrumb that sampled it every line measured ~100 ms, which is why a traced frame was 1.4 s. A line
// that is being flushed for the crash trail (pSample) still takes a fresh reading; the batched ones share one, and
// nothing between two of them moves by more than a megabyte. -1 means "no reading yet".
inline uint64_t stageProcessUsed(bool pSample)
{
    static uint64_t sCached = 0;
    static int sLinesSinceSample = 0;
    if (pSample || 0 == sCached || ++sLinesSinceSample >= 8)
    {
        sCached = processMemoryUsed();
        sLinesSinceSample = 0;
    }
    return sCached;
}

// pFlushAfter decides whether this line is also a flush point. See reportStageBatched() for why that had to become
// a choice: on this card a flush is ~100 ms, and a per-pass breadcrumb that flushes every line costs more than the
// frame it describes.
inline void emitStageLine(const char *pWhat, bool pFlushAfter)
{
    // The ceiling is fixed for the life of the process, and asking the kernel for it costs a system call per stage.
    static const uint64_t total = processMemoryTotal();
    const uint64_t nowMilliseconds = elapsedMilliseconds();
    const uint64_t sinceLastStageMilliseconds = nowMilliseconds - lastStageMilliseconds();
    lastStageMilliseconds() = nowMilliseconds;
    const HeapReading heap = readHeapBatched(pFlushAfter);
    const uint64_t brk = heapBreakAddress();
    const uint64_t sp = static_cast<uint64_t>(stackPointer());
    std::cout << "[stage] " << pWhat
              << " t_ms=" << nowMilliseconds
              << " dt_ms=" << sinceLastStageMilliseconds;
    if (total != 0)
    {
        std::cout << " used_mb=" << (stageProcessUsed(pFlushAfter) / (1024 * 1024))
                  << " total_mb=" << (total / (1024 * 1024));
    }
    std::cout << " texcount=" << uploadedTextureCount()
              << " texbytes=" << uploadedTextureBytes()
              // The driver-side pool, in the same units bgfx's own [GpuFrameResources] line prints. A stage that reports
              // the same gputex_mb before and after a load released nothing, which is the reading a world switch needs.
              << " gputex_mb=" << (driverTextureBytes() >> 20)
              // The other side of the same pool, and the peak of both: a load that runs out of memory ran out of the
              // sum, and which half grew is the question the stage breakdown answers.
              << " heap_mb=" << (heap.used >> 20)
              // What is actually left, and in how many pieces. used_mb above is the applet's committed quota and reads
              // the same from the first line to the last, so these two are the only live answer to "was there room".
              << " free_mb=" << (heap.free >> 20)
              // Of that free space, the part a trim could hand back to the system. A large free_mb with a small
              // keepcost is free space trapped between live blocks, and no amount of it will ever reach the driver.
              << " keepcost_mb=" << (heap.releasable >> 20)
              // The same figure in bytes: megabytes rounded it to 0 for a whole session, which reads
              // as "the top is occupied" when it only meant "under a megabyte". trim can take back
              // exactly this much and nothing else, so this number is the ceiling on any reclaim.
              << " keepcost_bytes=" << heap.releasable
              // The break, and how far it may still move: _sbrk stops it at the live stack pointer.
              << " brk=0x" << std::hex << brk << std::dec
              << " headroom_mb=" << ((sp > brk ? sp - brk : 0) >> 20)
              << " ordblks=" << heap.fragments;
    noteWatermarks(driverTextureBytes(), heap.used);
    std::cout << " peaktex_mb=" << (peakDriverTextureBytes() >> 20)
              << " peakheap_mb=" << (peakCpuHeapBytes() >> 20)
              << " sp=0x" << std::hex << sp
              << " tid=0x" << threadId() << std::dec
              << '\n';
    // stdio runs a block buffer (see EngineApplication::run), so a stage report can be the flush point: a crash leaves
    // the last one on the card instead of losing everything since the buffer filled. Measured on the port it is also
    // the most expensive thing in a frame - see reportStageBatched().
    if (pFlushAfter)
    {
        std::fflush(stdout);
    }
}

// The same line without its own filesystem write: eight of these, then one flush.
//
// Why this exists: each fflush() on the port reaches the SD card, and a write there measured ~100 ms while these
// breadcrumbs were being read back. A pass reports a dozen lines a frame, so a traced load ran at 1.4 s a frame -
// the tracing was reporting the load as slower than it was, and the frame it cost was indistinguishable from a real
// hitch in the log. Batching keeps the breadcrumbs (a crash loses at most eight, and the crash line itself is
// flushed by the crash path) at about a twentieth of the cost.
inline void reportStageBatched(const char *pWhat)
{
    static int sPending = 0;
    emitStageLine(pWhat, false);
    if (++sPending >= 8)
    {
        sPending = 0;
        std::fflush(stdout);
    }
}

inline void reportStage(const char *pWhat)
{
    emitStageLine(pWhat, true);
}

// [world] bracket around AssetFileSystem::switchActiveWorld: one line before the remount and one after, both naming
// the driver-side pool. The caller passes bgfx's live reading (it already includes <bgfx/bgfx.h>); this header keeps
// no renderer dependency, so a breadcrumb can be printed from anywhere. bgfx publishes that counter on submit, so
// both lines usually read the same number inside one frame - their job is to bracket the switch in the log. Whether
// the old world was released shows up in the [stage] gputex_mb of the following frames, not in this pair. Storing
// the reading also refreshes the per-frame copy, so a [stage] later in this frame does not print a stale pool.
inline void reportWorldSwitch(const char *pEvent, const char *pFromWorld, const char *pToWorld,
                              uint64_t liveTextureBytes)
{
    driverTextureBytes() = liveTextureBytes;
    const HeapReading heap = readHeap();
    const uint64_t brk = heapBreakAddress();
    const uint64_t sp = static_cast<uint64_t>(stackPointer());
    noteWatermarks(liveTextureBytes, heap.used);
    std::cout << "[world] " << pEvent
              << " from=" << pFromWorld << " to=" << pToWorld
              << " gputex_bytes=" << liveTextureBytes
              << " gputex_mb=" << (liveTextureBytes >> 20)
              // A world switch is where both halves of the pool jump at once: the outgoing world's CPU caches are
              // still resident while the incoming one is built. One number each side makes that comparable.
              << " heap_mb=" << (heap.used >> 20)
              << " free_mb=" << (heap.free >> 20)
              << " keepcost_mb=" << (heap.releasable >> 20)
              << " keepcost_bytes=" << heap.releasable
              << " brk=0x" << std::hex << brk << std::dec
              << " headroom_mb=" << ((sp > brk ? sp - brk : 0) >> 20)
              << " ordblks=" << heap.fragments
              << " texcount=" << uploadedTextureCount()
              << " texbytes=" << uploadedTextureBytes()
              << '\n' << std::flush;
}

inline const char *appletKind()
{
#if defined(OPENYAMM_SWITCH_APPLET_KIND)
    switch (appletGetAppletType())
    {
    case AppletType_Application: return "application";
    case AppletType_SystemApplication: return "system-application";
    case AppletType_SystemApplet: return "system-applet";
    case AppletType_LibraryApplet: return "library-applet";
    case AppletType_OverlayApplet: return "overlay-applet";
    default: return "other";
    }
#else
    return "unknown";
#endif
}

// A pass breadcrumb that stays silent unless a load is in progress; see passTraceEnabled(). Batched, because the
// passes report a dozen lines a frame for as long as the trace window is open.
//
// The heartbeat is not conditional on that window: a load that hangs is the player's, and these pass names are the
// finest thing the frame offers while a stall watchdog says nothing about what is inside a pass.
inline void reportPassStage(const char *pWhat)
{
    StallWatchdog::enter(pWhat);

    if (passTraceEnabled())
    {
        reportStageBatched(pWhat);
    }
}
}

#endif
