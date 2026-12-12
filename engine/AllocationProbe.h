#pragma once

#include <cstddef>

// One line, written at the moment an allocation is refused, naming the request.
//
// The failure a Switch port has to explain is a single request that did not fit, and almost every other number in the
// log is a total: heap_mb is uordblks, gputex_mb is the driver's texture pool, used_mb is the applet's committed quota.
// None of them can say whether the request that failed was 4 MB into a fragmented arena or 200 MB into a small one,
// and those two want opposite fixes. This is the line that says which.
//
// Safe to call when the heap has just refused: no allocation, no iostream chain, no lock beyond a fixed counter.
namespace OpenYAMM::Engine
{
    void reportFailedAllocation(const char *what, std::size_t bytes);
}
