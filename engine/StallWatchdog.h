#pragma once

// A heartbeat the main loop stamps at every named phase, and a thread that says when the stamps stop.
//
// A hang leaves nothing behind: no fault, so no crash.log and no system dialog; no [exit] line, so no way to tell it
// from a slow load; and the pass trace that would name it sits behind an eight-line stdio buffer, so the last line on
// the card is not the last thing the frame did. A frame that stops inside the world pass and a frame that stops inside
// the driver look identical from outside, which is why the stall at frame 5 in mm6 could not be read at all.
//
// So the phases stamp a counter and a timestamp as they are named - the same names the frame diagnostics already use,
// at the one place they are already called - and one detached thread watches the stamp. When it stops moving the
// watcher writes a [stall] line with the phase the loop was in and what the heap looked like, then keeps repeating it
// while the loop stays stopped. A single [stall] line with no repeats says something else: the watcher itself stopped,
// so the whole process was taken away rather than one thread waiting.
namespace OpenYAMM::Engine::StallWatchdog
{
// Stamps "the loop is now working on this phase". Cheap enough for every phase of every frame: two atomic stores and
// one clock read. The clock is SDL's, the same one the frame's own diagnostics use, so a stamp and a phase duration can
// never disagree about how long something took.
//
// The watcher starts on the first stamp rather than from main: that is the first moment SDL's clock is known to be up,
// and it is also the first moment there is a loop to watch.
void enter(const char *pPhase);
} // namespace OpenYAMM::Engine::StallWatchdog
