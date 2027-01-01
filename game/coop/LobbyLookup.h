#pragma once

#include "engine/net/NetAddress.h"

#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace OpenYAMM::Game
{
// Finds a lobby server's address from what names it ("host" or "host:port"), beside the game: looking a name up
// can take seconds, or as long again to fail without a network, and that must not hold a frame. An address written
// in numbers needs no looking up and is known at once.
class LobbyLookup
{
public:
    LobbyLookup() = default;
    LobbyLookup(const LobbyLookup &) = delete;
    LobbyLookup &operator=(const LobbyLookup &) = delete;

    // A worker still resolving at this point is waited for: a std::thread destroyed while joinable ends the process.
    ~LobbyLookup()
    {
        reap(true);
    }

    // Starts over with `text`; `defaultPort` is the port when the text names none. A lookup still under way is left
    // to end by itself.
    void start(const std::string &text, uint16_t defaultPort)
    {
        reap(false);
        m_text = text;
        m_doneTaken = false;
        m_pShared = std::make_shared<Shared>();
        const std::string withPort = text.find(':') == std::string::npos ? text + ":" + std::to_string(defaultPort)
                                                                         : text;

        if (text.find_first_not_of("0123456789.:") == std::string::npos)
        {
            m_pShared->address = Engine::parseNetAddress(withPort);
            m_pShared->done = true;
            return;
        }

        // A lookup that fails ends the asking, not the game: an exception leaving a std::thread calls std::terminate,
        // and a console that cannot start the thread (or a resolver that throws) must leave the game running with the
        // lobby marked as not found, which the browser asks again after its retry delay.
        //
        // The worker is never detached, however: libnx leaves newlib's thread-detach hook unimplemented
        // (nx/source/runtime/newlib.c: __syscall_thread_detach is commented out as unsupported), so on the console
        // pthread_detach returns ENOSYS, std::thread::detach throws std::system_error and destroying the temporary
        // std::thread that is still joinable calls std::terminate. Workers are kept here instead and joined once
        // their result is in; reap() runs on every refresh and on destruction.
        const auto finish = [](const std::shared_ptr<Shared> &pShared, const std::optional<Engine::NetAddress> &address)
        {
            const std::lock_guard<std::mutex> lock(pShared->mutex);
            pShared->address = address;
            pShared->done = true;
        };

        try
        {
            // Reserve before the thread exists so that nothing after its creation can throw with a joinable thread
            // local: a Job with an empty thread is the only state that may be destroyed unwinding.
            m_jobs.reserve(m_jobs.size() + 1);
            std::thread worker([pShared = m_pShared, withPort, finish]()
                {
                    try
                    {
                        finish(pShared, Engine::parseNetAddress(withPort));
                    }
                    catch (const std::exception &exception)
                    {
                        std::cerr << "[coop] lobby lookup failed: " << exception.what() << std::endl;
                        finish(pShared, std::nullopt);
                    }
                    catch (...)
                    {
                        std::cerr << "[coop] lobby lookup failed: unknown exception" << std::endl;
                        finish(pShared, std::nullopt);
                    }
                });
            m_jobs.push_back(Job{m_pShared, std::move(worker)});
        }
        catch (const std::exception &exception)
        {
            std::cerr << "[coop] lobby lookup thread could not start: " << exception.what() << std::endl;
            finish(m_pShared, std::nullopt);
        }
        catch (...)
        {
            std::cerr << "[coop] lobby lookup thread could not start: unknown exception" << std::endl;
            finish(m_pShared, std::nullopt);
        }
    }

    const std::string &text() const
    {
        return m_text;
    }

    bool pending() const
    {
        return m_pShared != nullptr && !done();
    }

    // Looked up and not found.
    bool failed() const
    {
        return m_pShared != nullptr && done() && !address();
    }

    std::optional<Engine::NetAddress> address() const
    {
        if (m_pShared == nullptr)
        {
            return std::nullopt;
        }

        const std::lock_guard<std::mutex> lock(m_pShared->mutex);
        return m_pShared->done ? m_pShared->address : std::nullopt;
    }

    // True once, when the lookup has ended (found or not). The screen asks this every frame, so it is also where
    // finished workers are joined.
    bool takeDone()
    {
        reap(false);

        if (m_pShared == nullptr || m_doneTaken || !done())
        {
            return false;
        }

        m_doneTaken = true;
        return true;
    }

private:
    struct Shared
    {
        mutable std::mutex mutex;
        bool done = false;
        std::optional<Engine::NetAddress> address;

        bool isDone() const
        {
            const std::lock_guard<std::mutex> lock(mutex);
            return done;
        }
    };

    struct Job
    {
        std::shared_ptr<Shared> pShared;
        std::thread thread;
    };

    // Joins the workers whose result is in, or every worker when `all` (destruction). A worker sets done right
    // before it returns, so joining a done one only reaps it.
    void reap(bool all)
    {
        for (size_t index = 0; index < m_jobs.size();)
        {
            Job &job = m_jobs[index];

            if (all || job.pShared->isDone())
            {
                if (job.thread.joinable())
                {
                    job.thread.join();
                }
                m_jobs[index] = std::move(m_jobs.back());
                m_jobs.pop_back();
            }
            else
            {
                ++index;
            }
        }
    }

    bool done() const
    {
        const std::lock_guard<std::mutex> lock(m_pShared->mutex);
        return m_pShared->done;
    }

    std::shared_ptr<Shared> m_pShared;
    std::string m_text;
    bool m_doneTaken = true;
    std::vector<Job> m_jobs;
};
}
