#pragma once

#include <cstddef>

// The tail of the log, kept in memory as well as on the card.
//
// A crash leaves whatever the player's copy of the log had already reached the card with, and on the console that is
// not the last thing the game printed: the log writes a line at a time but the file system may still be holding it, and
// a fault in another thread stops the process before the buffers drain. The last run proved the cost of that - the
// log ended inside a performance block, four lines short of the frame that died, and there was nothing left to say
// where the fault was.
//
// So every line also lands in a fixed buffer here, and the console's fault handler writes that buffer next to the
// register dump (game/app/SwitchMain.cpp). Nothing allocates and nothing takes a lock on the append path: a fault can
// arrive while the log's own mutex is held by the thread that faulted.
namespace OpenYAMM::Engine::CrashLog
{
// Appends what a log line is about to write. Older text is dropped once the buffer wraps.
void append(const char *pText, size_t count);

// Writes the held tail, oldest first, to a descriptor. Safe from a fault handler: no allocation, no locks, and it
// tolerates a descriptor that write() rejects. Returns the bytes written.
size_t writeTo(int descriptor);

// One line about a failure, appended to fail.log and fsynced before returning. Independent of [logging]: with logging
// off the game writes no openyamm.log and no exit-trace.log, which is precisely the run nobody can read afterwards.
// A failure path calls this before it gives up or rolls back, so a run that ends in a black screen still says where
// it stopped. The caller formats into a fixed buffer and passes it in: this can run on a thread whose heap is what
// just failed, so nothing here allocates.
void noteFailure(const char *pText);

// Which run this is, counting the "[build]" lines already in fail.log. The file appends across runs, so a tester who
// keeps it gets several runs in one; this makes the boundary explicit instead of asking them to delete it first.
// Returns 1 when the file is absent or empty.
int nextRunNumber();
} // namespace OpenYAMM::Engine::CrashLog
