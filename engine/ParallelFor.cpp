#include "engine/ParallelFor.h"

#include "engine/SwitchTrace.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace OpenYAMM::Engine
{
void parallelFor(size_t count, const std::function<void(size_t)> &task)
{
    const size_t hardwareThreads = std::max(1u, std::thread::hardware_concurrency());

#if defined(OPENYAMM_SWITCH)
    // libnx gives std::thread a small default stack, and this batch - decoding the outdoor model textures - is the
    // first work in the Switch build heavy enough to run past it: the emulator reports the overflow as unmapped
    // writes just below a worker's stack top and then a jump to a null return address. Keep the batch on the calling
    // thread until the worker stack size is settled; it is a one-off load and finishing beats loading faster.
    const size_t threads = 1;
#if OPENYAMM_SWITCH_TRACE
    std::cout << "[par] start count=" << count << " threads=" << threads
              << " hardware=" << hardwareThreads << std::endl;
#endif
#else
    const size_t threads = std::min({count, hardwareThreads, MaxParallelForThreads});
#endif

    if (threads <= 1)
    {
        for (size_t index = 0; index < count; ++index)
        {
            task(index);
        }
#if OPENYAMM_SWITCH_TRACE
        std::cout << "[par] done count=" << count << std::endl;
#endif
        return;
    }

    std::atomic<size_t> next = 0;
    std::exception_ptr firstException;
    std::mutex exceptionMutex;
    const auto run = [&]()
    {
        for (size_t index = next.fetch_add(1); index < count; index = next.fetch_add(1))
        {
            try
            {
                task(index);
            }
            catch (...)
            {
                const std::lock_guard lock(exceptionMutex);
                if (!firstException)
                {
                    firstException = std::current_exception();
                }
            }
        }
    };

    // std::thread rather than std::jthread: libc++ (the Android NDK's) keeps jthread behind its experimental flag.
    std::vector<std::thread> workers;
    workers.reserve(threads - 1);
    for (size_t worker = 1; worker < threads; ++worker)
    {
        workers.emplace_back(run);
    }
    run();
    for (std::thread &worker : workers)
    {
        worker.join();
    }

    if (firstException)
    {
        std::rethrow_exception(firstException);
    }
}
}
