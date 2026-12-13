#pragma once

#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>

namespace OpenYAMM::Engine
{
// Copies everything written to std::cout and std::cerr into a log file, so a player can report a failed start or a
// crash where no console shows them (Windows release builds, Android, desktop launchers). Output written before open()
// is held in memory and goes into the file when it opens. The streams are restored on destruction.
class LogFile
{
public:
    LogFile();
    ~LogFile();

    LogFile(const LogFile &) = delete;
    LogFile &operator=(const LogFile &) = delete;

    // Truncates the file, then writes a start line and the held output. Returns false when the file cannot be created.
    bool open(const std::filesystem::path &path);
    // The line naming the build, saved before open() because the version macros are only defined for the game
    // target. open() writes it directly after the start line: the first line a reader looks at says which build
    // this is, instead of asking them to match an aarch64 sha by hand. Copied into a fixed buffer, no allocation.
    static void setBuildLabel(const char *pLabel);
    // Drops the held output and stops holding more, for runs that keep no log file.
    void discard();
    // Points std::cout and std::cerr at a sink that keeps nothing: a run with logging turned off still reaches the
    // probe sites, and this is what keeps their output off the card without deleting the calls. Checks that are
    // cheap to make are also skipped by Engine::diagnosticsEnabled() before they format anything.
    void silence();

private:
    struct Sink
    {
        std::mutex mutex;
        std::filebuf file;
        std::string held;
        bool holding = true;
        // Switch: the log's open file description. stdout and stderr are dup2()'d onto it, so this, the
        // descriptors and Mesa's own writes share one offset and land in call order. -1 until open().
        int descriptor = -1;
    };

    class TeeBuffer;
    class NullBuffer;

    Sink m_sink;
    std::unique_ptr<TeeBuffer> m_pOutputBuffer;
    std::unique_ptr<TeeBuffer> m_pErrorBuffer;
    std::unique_ptr<NullBuffer> m_pNullBuffer;
};
}
