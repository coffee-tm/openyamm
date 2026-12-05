#include "engine/ParallelFor.h"

#include "engine/SwitchTrace.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#if defined(OPENYAMM_SWITCH)
#include <pthread.h>
#endif

namespace OpenYAMM::Engine
{
namespace
{
#if defined(OPENYAMM_SWITCH)
// The console has three cores of its own (the fourth belongs to the system), and bgfx already keeps one busy with its
// render thread, so two workers plus the caller is what is left to give a decode batch.
constexpr size_t SwitchWorkerThreads = 3;
// libnx hands std::thread newlib's small default stack, and this batch - decoding the outdoor model textures - ran
// past it: the emulator reported the overflow as unmapped writes just below a worker's stack top and then a jump to a
// null return address. A pthread attribute carries the size with the thread, so a worker gets a megabyte of its own
// instead of whatever the default happened to be.
constexpr size_t SwitchWorkerStackBytes = 1u << 20;

void *runWorkerEntry(void *pArgument)
{
    (*static_cast<std::function<void()> *>(pArgument))();
    return nullptr;
}

// True when the thread was started; the caller runs the batch itself either way, so a refusal costs speed and nothing
// else.
bool startWorker(const std::function<void()> &run, pthread_t &thread)
{
    pthread_attr_t attributes;

    if (pthread_attr_init(&attributes) != 0)
    {
        return false;
    }

    pthread_attr_setstacksize(&attributes, SwitchWorkerStackBytes);

    const int created =
        pthread_create(&thread, &attributes, runWorkerEntry, const_cast<std::function<void()> *>(&run));

    pthread_attr_destroy(&attributes);

    return created == 0;
}
#endif
} // namespace

void parallelFor(size_t count, const std::function<void(size_t)> &task)
{
    const size_t hardwareThreads = std::max(1u, std::thread::hardware_concurrency());

#if defined(OPENYAMM_SWITCH)
    // std::thread::hardware_concurrency() does not decide this here: libnx's answer is not the console's core count,
    // which is why the count is stated rather than asked for.
    const size_t threads = std::min(count, SwitchWorkerThreads);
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
    const std::function<void()> run = [&]()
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

#if defined(OPENYAMM_SWITCH)
    std::vector<pthread_t> workers;
    workers.reserve(threads - 1);

    for (size_t worker = 1; worker < threads; ++worker)
    {
        pthread_t thread{};

        if (!startWorker(run, thread))
        {
            break;
        }

        workers.push_back(thread);
    }

    run();

    for (pthread_t &worker : workers)
    {
        pthread_join(worker, nullptr);
    }
#else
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
#endif

    if (firstException)
    {
        std::rethrow_exception(firstException);
    }
#if OPENYAMM_SWITCH_TRACE
    std::cout << "[par] done count=" << count << std::endl;
#endif
}
} // namespace OpenYAMM::Engine
