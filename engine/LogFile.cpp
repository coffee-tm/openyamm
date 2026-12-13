#include "engine/LogFile.h"
#include "engine/CrashLog.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <streambuf>
#include <string>

#if defined(OPENYAMM_SWITCH)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace OpenYAMM::Engine
{
namespace
{
// Saved by the game before open() and written by it: a fixed buffer, because open() must not allocate and the
// label outlives any one call site's scope.
char g_buildLabel[256] = {};
bool g_hasBuildLabel = false;
}

void LogFile::setBuildLabel(const char *pLabel)
{
    if (pLabel == nullptr)
    {
        g_hasBuildLabel = false;
        g_buildLabel[0] = '\0';
        return;
    }
    std::snprintf(g_buildLabel, sizeof(g_buildLabel), "%s", pLabel);
    g_hasBuildLabel = g_buildLabel[0] != '\0';
}
class LogFile::TeeBuffer final : public std::streambuf
{
public:
    TeeBuffer(std::streambuf *pConsole, Sink &sink)
        : m_pConsole(pConsole)
        , m_sink(sink)
    {
    }

    std::streambuf *console() const
    {
        return m_pConsole;
    }

    // Dropped once the descriptors point at the log file: keeping both would write every line twice,
    // and the console copy would land in the same file the sink is already writing to.
    void setConsole(std::streambuf *pConsole)
    {
        m_pConsole = pConsole;
    }

protected:
    int overflow(int character) override
    {
        if (traits_type::eq_int_type(character, traits_type::eof()))
        {
            return traits_type::not_eof(character);
        }

        const char value = traits_type::to_char_type(character);
        write(&value, 1);
        return character;
    }

    std::streamsize xsputn(const char *pText, std::streamsize count) override
    {
        write(pText, count);
        return count;
    }

    int sync() override
    {
        const std::lock_guard<std::mutex> lock(m_sink.mutex);

        flushLocked();

        if (m_pConsole != nullptr)
        {
            m_pConsole->pubsync();
        }

        m_sink.file.pubsync();
        return 0;
    }

private:
    void write(const char *pText, std::streamsize count)
    {
        const std::lock_guard<std::mutex> lock(m_sink.mutex);

        // A Windows release build has no console; its writes fail and only the file keeps the text.
        if (m_pConsole != nullptr)
        {
            m_pConsole->sputn(pText, count);
        }

        // Collected, then handed to the card in one piece: one diagnostics line reaches this function as forty to
        // sixty calls - every operator<< is one - and on the console a write() costs milliseconds, so a line that
        // looked like one write was sixty: [GameFramePerf] measured 128 ms, and the log then reported the hitches
        // its own writes were causing. A complete line still reaches the file the moment its newline does, so a
        // crash keeps everything up to the last line it printed.
        m_pending.append(pText, size_t(count));
        if (m_pending.find('\n') != std::string::npos || m_pending.size() >= FlushThreshold)
        {
            flushLocked();
        }
    }

    // Called with m_sink.mutex held.
    void flushLocked()
    {
        if (m_pending.empty())
        {
            return;
        }

        // The same bytes, into memory: the file can lose the last lines of a run that dies, and those lines are the
        // whole point of the log (engine/CrashLog.h).
        CrashLog::append(m_pending.data(), m_pending.size());

#if defined(OPENYAMM_SWITCH)
        // Straight to the descriptor that open() handed to stdout and stderr. One description, one
        // offset: what Mesa and bgfx write through stdio and what the streams write here interleave in
        // call order instead of overwriting each other. The previous version kept a second description
        // for the filebuf, seeked it to the end before every line, and still lost the first proof line -
        // exactly the failure that would have eaten a renderer's report while leaving a log that looked
        // complete.
        if (m_sink.descriptor >= 0)
        {
            static_cast<void>(::write(m_sink.descriptor, m_pending.data(), m_pending.size()));
            m_pending.clear();
            return;
        }
#endif

        if (m_sink.file.is_open())
        {
            // The C stdio descriptors write to this same file through their own offset, so every
            // stream write has to start at the end or the two would overwrite each other. seekp()
            // belongs to the stream, not to the buffer this sink owns, hence pubseekoff().
            m_sink.file.pubseekoff(0, std::ios::end, std::ios::out);
            m_sink.file.sputn(m_pending.data(), std::streamsize(m_pending.size()));
            m_sink.file.pubsync();
        }
        else if (m_sink.holding)
        {
            m_sink.held.append(m_pending);
        }

        m_pending.clear();
    }

    // Large enough that a burst of one-line-per-asset diagnostics becomes a handful of writes, small enough that a
    // half-written block on the card is never more than this.
    static constexpr size_t FlushThreshold = 8192;
    std::string m_pending;

    std::streambuf *m_pConsole;
    Sink &m_sink;
};

// A buffer that answers every write with "accepted, wrote nothing". Chained to the real one instead of replacing it,
// so the stream objects keep working (some code holds a reference to the buffer for the whole run).
class LogFile::NullBuffer final : public std::streambuf
{
protected:
    int overflow(int character) override
    {
        return traits_type::not_eof(character);
    }

    std::streamsize xsputn(const char *, std::streamsize count) override
    {
        return count;
    }

    int sync() override
    {
        return 0;
    }
};

LogFile::LogFile()
    : m_pOutputBuffer(std::make_unique<TeeBuffer>(std::cout.rdbuf(), m_sink))
    , m_pErrorBuffer(std::make_unique<TeeBuffer>(std::cerr.rdbuf(), m_sink))
{
    std::cout.rdbuf(m_pOutputBuffer.get());
    std::cerr.rdbuf(m_pErrorBuffer.get());
}

LogFile::~LogFile()
{
    std::cout.flush();
    std::cerr.flush();

    // nullptr when open() handed the descriptors to the log file; restoring that would leave the
    // streams writing through a null buffer.
    if (std::streambuf *pOutConsole = m_pOutputBuffer->console())
    {
        std::cout.rdbuf(pOutConsole);
    }
    if (std::streambuf *pErrConsole = m_pErrorBuffer->console())
    {
        std::cerr.rdbuf(pErrConsole);
    }

#if defined(OPENYAMM_SWITCH)
    // Only the sink's own copy: fd 1 and fd 2 are separate copies of the same description and stay open
    // for whatever still writes after this.
    if (m_sink.descriptor >= 0)
    {
        ::close(m_sink.descriptor);
        m_sink.descriptor = -1;
    }
#endif
}

bool LogFile::open(const std::filesystem::path &path)
{
    const std::lock_guard<std::mutex> lock(m_sink.mutex);

#if defined(OPENYAMM_SWITCH)
    // The console has no terminal to fall back on, so the file is the only witness, and everything the
    // renderer says arrives through C stdio: bgfx traces and fatals are std::fprintf(stderr, ...), and
    // Mesa reports the same way. Replacing std::cout's streambuf cannot see any of that. Pointing the
    // descriptors at this file - and writing through the same description they were pointed at - is what
    // makes the log self-contained and keeps every writer's offset in one place (OpenYAMM-Switch-排障进展.md §39).
    std::fflush(stdout);
    std::fflush(stderr);

    // POSIX open() rather than fopen(): fileno() is a POSIX function that newlib keeps out of the global
    // namespace under -std=c++20, and the descriptor is all this needs anyway. O_TRUNC, because a log is
    // read from the top and a stale tail from an earlier session misleads more than it helps.
    const int logDescriptor = ::open(path.string().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);

    // Only drop the console copies once the descriptors really moved; a failed dup2 must not cost the
    // device its output as well as the file.
    const bool redirected = logDescriptor >= 0 && ::dup2(logDescriptor, 1) == 1 && ::dup2(logDescriptor, 2) == 2;

    if (!redirected)
    {
        if (logDescriptor >= 0)
        {
            ::close(logDescriptor);
        }

        m_sink.held.clear();
        m_sink.held.shrink_to_fit();
        m_sink.holding = false;
        return false;
    }

    // fd 1 and fd 2 are copies of this description, so its offset is theirs: nothing else has to seek.
    m_sink.descriptor = logDescriptor;

    if (::isatty(2) != 0)
    {
        // Nothing to keep in order when the console is a terminal, but on the card stderr is a file and
        // an unflushed stdio buffer would put Mesa's line after the frame that provoked it.
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    }

    const std::time_t now = std::time(nullptr);
    char startTime[32] = {};
    std::strftime(startTime, sizeof(startTime), "%Y-%m-%d %H:%M:%S", std::localtime(&now));

    const std::string startLine = std::string("OpenYAMM log started ") + startTime + '\n';
    static_cast<void>(::write(m_sink.descriptor, startLine.data(), startLine.size()));
    if (g_hasBuildLabel)
    {
        static_cast<void>(::write(m_sink.descriptor, g_buildLabel, std::strlen(g_buildLabel)));
    }
    if (!m_sink.held.empty())
    {
        static_cast<void>(::write(m_sink.descriptor, m_sink.held.data(), m_sink.held.size()));
    }

    m_pOutputBuffer->setConsole(nullptr);
    m_pErrorBuffer->setConsole(nullptr);

    // Three proofs, because a redirect that failed silently hides exactly the lines a renderer crash is
    // diagnosed from. The first goes through the raw descriptor, the second through stdio (Mesa's path),
    // the third reports what the renderer diagnostics were actually configured with. If the first is here
    // and the second is not, stdio is the broken half; if neither is here, nothing below is trustworthy.
    constexpr char descriptorLine[] = "[log] raw fd 2 reaches this file\n";
    static_cast<void>(::write(2, descriptorLine, sizeof(descriptorLine) - 1));
    std::fprintf(stderr, "[log] stdio stderr reaches this file\n");
    std::fflush(stderr);

    m_sink.held.clear();
    m_sink.held.shrink_to_fit();
    m_sink.holding = false;
    return true;
#else
    const bool opened = m_sink.file.open(path, std::ios::out | std::ios::trunc) != nullptr;

    if (opened)
    {
        const std::time_t now = std::time(nullptr);
        char startTime[32] = {};
        std::strftime(startTime, sizeof(startTime), "%Y-%m-%d %H:%M:%S", std::localtime(&now));

        const std::string startLine = std::string("OpenYAMM log started ") + startTime + '\n';
        m_sink.file.sputn(startLine.data(), std::streamsize(startLine.size()));
        if (g_hasBuildLabel)
        {
            m_sink.file.sputn(g_buildLabel, std::streamsize(std::strlen(g_buildLabel)));
        }
        m_sink.file.sputn(m_sink.held.data(), std::streamsize(m_sink.held.size()));
        m_sink.file.pubsync();
    }

    m_sink.held.clear();
    m_sink.held.shrink_to_fit();
    m_sink.holding = false;
    return opened;
#endif
}

void LogFile::discard()
{
    const std::lock_guard<std::mutex> lock(m_sink.mutex);
    m_sink.held.clear();
    m_sink.held.shrink_to_fit();
    m_sink.holding = false;
}

void LogFile::silence()
{
    std::cout.flush();
    std::cerr.flush();

    if (!m_pNullBuffer)
    {
        m_pNullBuffer = std::make_unique<NullBuffer>();
    }

    // std::cout and std::cerr only. What Mesa and bgfx print goes through stdio (fprintf) rather than these streams,
    // and a release build of them only prints on a failure - a console-side write is not the per-frame cost this
    // switch exists to remove, and keeping those messages costs nothing until something is already wrong.
    std::cout.rdbuf(m_pNullBuffer.get());
    std::cerr.rdbuf(m_pNullBuffer.get());
}
}
