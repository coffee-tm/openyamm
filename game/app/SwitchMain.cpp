#include "game/app/OpenYammMain.h"
#include "game/app/GameSettings.h"
#include "game/app/SwitchLanguageContent.h"
#include "game/app/SwitchUpdater.h"

#include "engine/CrashLog.h"
#include "engine/LogFile.h"
#include "engine/NativeWindowResolver.h"

#include <SDL3/SDL.h>
#include <fcntl.h>
#include <switch.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef OPENYAMM_SWITCH_USER_DATA_DIR
#define OPENYAMM_SWITCH_USER_DATA_DIR "sdmc:/switch/openyamm"
#endif

// The console hands a fault to a handler that runs on a stack of its own and never returns to the game, so the
// register dump it carries is the only record of where the game died: the report the console shows afterwards names
// the loader, because by then this module is gone. That is why the last run produced a log that simply stopped - the
// last frame's lines were still in a buffer and nobody was left to write them.
//
// libnx declares this handler, the stack it runs on and the stack's size weak (nx/source/runtime/init.c), so these
// replace them; the default stack is 0x400 bytes, a quarter of what the formatting below needs. The handler writes
// crash.log beside openyamm.log and lets libnx show its dialog, which is what an unhandled fault did before.
namespace
{
void writeFully(int descriptor, const char *pData, size_t count)
{
    while (count > 0)
    {
        const ssize_t written = ::write(descriptor, pData, count);

        if (written <= 0)
        {
            return;
        }

        pData += written;
        count -= static_cast<size_t>(written);
    }
}

// No allocation, no locks, no std::string: this runs on the faulting thread, after whatever it was doing has already
// failed once. A file per crash, truncated, beside the log it explains.
void recordCrash(const char *pWhat, const ThreadExceptionDump *pDump)
{
    // A buffer, not a std::string: building one allocates, and this runs on a thread whose heap may be exactly what
    // failed. The path is a literal plus this file's name, well inside 128 bytes.
    char path[128];
    std::snprintf(path, sizeof(path), "%s/crash.log", OPENYAMM_SWITCH_USER_DATA_DIR);

    const int descriptor = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (descriptor < 0)
    {
        return;
    }

    char text[640];
    int formatted = 0;

    if (pDump != nullptr)
    {
        // pc is the instruction that faulted, lr the call that led to it, far the address it touched (an access fault
        // fills it, a bad instruction does not), esr the kernel's reason. The first eight general registers cover an
        // indirect call through a null pointer, which is the shape most of these take.
        formatted = std::snprintf(text, sizeof(text),
            "[crash] %s desc=0x%x pc=0x%llx lr=0x%llx sp=0x%llx fp=0x%llx far=0x%llx esr=0x%x pstate=0x%x\n"
            "[crash] x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx\n",
            pWhat,
            static_cast<unsigned>(pDump->error_desc),
            static_cast<unsigned long long>(pDump->pc.x),
            static_cast<unsigned long long>(pDump->lr.x),
            static_cast<unsigned long long>(pDump->sp.x),
            static_cast<unsigned long long>(pDump->fp.x),
            static_cast<unsigned long long>(pDump->far.x),
            static_cast<unsigned>(pDump->esr),
            static_cast<unsigned>(pDump->pstate),
            static_cast<unsigned long long>(pDump->cpu_gprs[0].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[1].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[2].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[3].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[4].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[5].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[6].x),
            static_cast<unsigned long long>(pDump->cpu_gprs[7].x));
    }
    else
    {
        formatted = std::snprintf(text, sizeof(text), "[crash] %s: no register dump\n", pWhat);
    }

    if (formatted > 0)
    {
        const size_t length = static_cast<size_t>(formatted) < sizeof(text)
            ? static_cast<size_t>(formatted) : sizeof(text) - 1;
        writeFully(descriptor, text, length);
    }

    // The log's own tail, which the card may be missing: the faulting frame is usually in here and nowhere else.
    OpenYAMM::Engine::CrashLog::writeTo(descriptor);

    ::fsync(descriptor);
    ::close(descriptor);
}
} // namespace

extern "C"
{
alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

void __libnx_exception_handler(ThreadExceptionDump *pDump)
{
    recordCrash("exception", pDump);
}
}

namespace
{
// An uncaught exception reaches the console as an abort with nothing printed, which is the second way a run ends with
// no record of where it went. Recording before the abort at least says that a throw, not a fault, ended it.
void recordTerminate()
{
    recordCrash("terminate", nullptr);
    std::abort();
}
} // namespace

namespace
{
// bgfx needs the console's NWindow, and a null handle sends it down the headless path, which fails outright because the
// resolution is not zero. SDL's Switch backend does not publish that handle as a window property, so supply it here: the
// entry point is the only place that may include <switch.h> and link against libnx.
OpenYAMM::Engine::NativeWindowHandle resolveSwitchWindow(SDL_Window *)
{
    OpenYAMM::Engine::NativeWindowHandle handle;

    // switch-mesa opens EGL_DEFAULT_DISPLAY itself, which is what bgfx asks for when ndt is null.
    handle.display = nullptr;
    handle.window = nwindowGetDefault();
    return handle;
}

#if defined(OPENYAMM_SWITCH_ROMFS)
bool romfsMounted = false;

bool mountRomfs()
{
    const Result result = romfsInit();

    if (R_FAILED(result))
    {
        std::fprintf(stderr, "romfsInit failed: %08x; falling back to SD-card assets\n", result);
        return false;
    }

    romfsMounted = true;
    return true;
}

void unmountRomfs()
{
    if (romfsMounted)
    {
        romfsExit();
        romfsMounted = false;
    }
}
#else
bool mountRomfs()
{
    return true;
}

void unmountRomfs()
{
}
#endif

bool prepareSwitchUserDataDirectory()
{
    std::error_code error;
    const std::filesystem::path userDataRoot(OPENYAMM_SWITCH_USER_DATA_DIR);

    std::filesystem::create_directories(userDataRoot, error);

    if (error)
    {
        std::fprintf(stderr, "Failed to create Switch user data directory %s: %s\n",
                     userDataRoot.string().c_str(), error.message().c_str());
        return false;
    }

    std::filesystem::current_path(userDataRoot, error);

    if (error)
    {
        std::fprintf(stderr, "Failed to enter Switch user data directory %s: %s\n",
                     userDataRoot.string().c_str(), error.message().c_str());
        return false;
    }

    std::printf("Switch user data directory: %s\n", userDataRoot.string().c_str());
    return true;
}

std::string switchAssetRoot()
{
#if defined(OPENYAMM_SWITCH_ASSET_ROOT)
    return OPENYAMM_SWITCH_ASSET_ROOT;
#else
    return std::string(OPENYAMM_SWITCH_USER_DATA_DIR) + "/assets";
#endif
}

bool hasExplicitAssetRoot(int argc, char **argv)
{
    for (int index = 1; index < argc; ++index)
    {
        if (argv[index] != nullptr && std::string_view(argv[index]) == "--asset-root")
        {
            return true;
        }
    }

    return false;
}

int runWithSwitchArguments(int argc, char **argv)
{
    if (hasExplicitAssetRoot(argc, argv))
    {
        return OpenYAMM::Game::runApplication(argc, argv);
    }

    std::vector<char *> arguments;
    arguments.reserve(static_cast<size_t>(argc) + 2);

    const char *pExecutable = (argc > 0 && argv[0] != nullptr) ? argv[0] : "openyamm";
    arguments.push_back(const_cast<char *>(pExecutable));

    for (int index = 1; index < argc; ++index)
    {
        arguments.push_back(argv[index]);
    }

    // These strings outlive the runApplication call and are read-only to its argument parser.
    std::string assetRootOption = "--asset-root";
    std::string assetRootValue = switchAssetRoot();
    arguments.push_back(assetRootOption.data());
    arguments.push_back(assetRootValue.data());

    std::printf("Switch asset root: %s\n", assetRootValue.c_str());

    // A language picked in Settings has packs nobody fetches: the content bootstrap only runs when the content
    // itself is missing. This asks the channel for that language's packs and installs them, with its own progress
    // window, before the game starts - which is also where the choice in Settings takes effect.
    if (assetRootValue.rfind("sdmc:", 0) == 0)
    {
        const std::filesystem::path userDataRoot{OPENYAMM_SWITCH_USER_DATA_DIR};
        OpenYAMM::Game::switchEnsureLanguageContent(std::filesystem::path{assetRootValue},
                                                    OpenYAMM::Game::switchConfiguredLanguage(userDataRoot));
    }

    return OpenYAMM::Game::runApplication(static_cast<int>(arguments.size()), arguments.data());
}
} // namespace

// Where the process got to after the game's own log has closed. The console shows its "the software was closed
// because an error occurred" dialog after every exit out of the in-game menu, and the report it leaves names only
// hbl - our module is already unloaded by then - so what has to be established first is whether this process reached
// the end of main at all. The game's log cannot answer that: shutting it down is part of the exit. Hence a file of
// its own, opened appended, written and fsynced per checkpoint, so the last line written is the last thing that ran.
// One file, one path. A relative name did not stay one file: the reset in main ran while the working directory was
// still the launcher's - beside the NRO - and the checkpoints ran after it had moved into the user data folder, so
// every run left an empty exit-trace.log beside the NRO next to the real one. Naming the absolute path makes both
// ends point at the same file no matter what the launcher's directory was, and the stale copy is no longer recreated.
const char *exitTracePath()
{
    static const std::string path = std::string(OPENYAMM_SWITCH_USER_DATA_DIR) + "/exit-trace.log";
    return path.c_str();
}

// Decided once, before any checkpoint. No longer follows [logging]: three checkpoints cost three writes, and the run
// that matters most is the one where the player turned logging off - that run leaves no openyamm.log and no crash log
// if it ends without a fault, so "did it reach the end of main" has to be answerable some other way. The switch turned
// off the per-frame probes, not this.
bool exitTraceEnabled = true;

void resetExitTrace()
{
    // O_TRUNC rather than remove(): the file has to exist from the first checkpoint on, and truncating is the only
    // thing that keeps a previous run's checkpoints from reading as this run's.
    const int descriptor = ::open(exitTracePath(), O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (descriptor >= 0)
    {
        ::close(descriptor);
    }
}

void traceExit(const char *pWhat, int result)
{
    if (!exitTraceEnabled)
    {
        return;
    }

    char line[192];
    const int formatted = std::snprintf(line, sizeof(line), "[exit] %s result=%d\n", pWhat, result);

    if (formatted <= 0)
    {
        return;
    }

    // A descriptor rather than a FILE, for the reason the log file already writes this way: fileno() is the only
    // way back from a FILE to a descriptor, and it is a POSIX function newlib keeps out of the global namespace
    // under -std=c++20 (engine/LogFile.cpp). O_APPEND because the previous checkpoints are the trace.
    const int descriptor = ::open(exitTracePath(), O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (descriptor < 0)
    {
        return;
    }

    // The dialog is the console's, and the console is what loses an unflushed buffer: the write has to reach the card
    // before the process ends, not when the buffer fills.
    const std::size_t length = static_cast<std::size_t>(formatted) < sizeof(line) ? static_cast<std::size_t>(formatted) : sizeof(line) - 1;
    static_cast<void>(::write(descriptor, line, length));
    ::fsync(descriptor);
    ::close(descriptor);
}

int main(int argc, char **argv)
{
    // First statement in the process, and before the heap is used for anything: a fault anywhere after this point
    // leaves a register dump behind.
    std::set_terminate(&recordTerminate);

    SDL_SetAppMetadata("OpenYAMM", nullptr, "io.github.openyamm.OpenYAMM");
    // Before the engine touches bgfx: without a native window handle it takes the headless path and fails.
    OpenYAMM::Engine::setNativeWindowResolver(&resolveSwitchWindow);
    // SDL3 uses positional face buttons; setting the legacy SDL2 hint name as well keeps older SDL3 snapshots that
    // still honour it consistent. The pad's family decides where the diamond's A and B are.
    SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "0");
    // Same reason as the iOS path in DesktopMain: SDL replays every finger as a held left button, which the game reads
    // as the attack button, and the replay swamps the tap handling in GameInputSystem (a click needs a press edge; a
    // button that is already down never produces one). The panel must arrive as finger events only.
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");

    // The file this NRO was started from is the one an update replaces. The console loaded it into memory before it
    // ran, so a build downloaded last session can take its place here, before anything reads it.
    OpenYAMM::Game::switchSetApplicationPath(argc > 0 ? argv[0] : nullptr);
    OpenYAMM::Game::switchApplyPendingUpdate();

    // Where the content lives, so that the update check can read the card's index and tell which content release
    // the card carries. The build and the content are separate releases with separate channels, and a console can be
    // on the newest build while carrying older content.
    OpenYAMM::Game::switchUpdaterSetAssetRoot(switchAssetRoot().c_str());
    OpenYAMM::Game::setSwitchUpdaterFactory(&OpenYAMM::Game::createSwitchUpdater);

    const bool romfsReady = mountRomfs();

    if (!prepareSwitchUserDataDirectory())
    {
        unmountRomfs();
        return 2;
    }

    // One run, one trace, in the folder every checkpoint will write to: the checkpoints of the previous run would
    // otherwise be read as this run's.
    resetExitTrace();

    // The crash log records an absolute pc; the ELF's symbols are link-time addresses, so the two differ by the
    // address this NRO was loaded at. One runtime address of a symbol in this binary is that difference, and without it
    // a fault can only be read as "somewhere in the NRO" - which is what every dump so far came back as, with the
    // registers in hand and no way to name the function in them. Written to fail.log as well as stdout because
    // fail.log keeps it when the log's tail has already scrolled past the start of the run.
    {
        char anchor[224];
        // The version first: a tester is asked to report "which build was that", and the answer has to be the first
        // thing in the file, not a sha they would have to look up. run= is which run this is in a fail.log that
        // appends, so several test runs in one file are numbered instead of told apart by an anchor address.
        std::snprintf(anchor, sizeof(anchor),
                      "[build] v%s-r%d run=%d build=%d anchor=%p name=__libnx_exception_handler sha=%s built=%s %s\n",
                      OPENYAMM_SWITCH_VERSION, OPENYAMM_SWITCH_REVISION,
                      OpenYAMM::Engine::CrashLog::nextRunNumber(), OPENYAMM_SWITCH_BUILD,
                      reinterpret_cast<const void *>(&__libnx_exception_handler), OPENYAMM_SWITCH_SHA,
                      __DATE__, __TIME__);
        std::printf("%s", anchor);
        std::fflush(stdout);
        OpenYAMM::Engine::CrashLog::noteFailure(anchor);
        // The same line as the log's second line. fail.log has it, and the log did not: a tester looking at
        // openyamm.log had to match the sha by hand, which is the one thing this line exists to avoid.
        OpenYAMM::Engine::LogFile::setBuildLabel(anchor);
    }

#if defined(OPENYAMM_SWITCH_ROMFS)
    if (!romfsReady && switchAssetRoot().starts_with("romfs:"))
    {
        std::fprintf(stderr, "ROMFS assets were requested but are not mounted; check NRO packaging.\n");
        unmountRomfs();
        return 2;
    }
#else
    // The asset root can still name romfs:/ without the ROMFS define (a manual -DOPENYAMM_SWITCH_ASSET_ROOT);
    // playing from an unmounted device would fail later with no explanation.
    if (switchAssetRoot().starts_with("romfs:"))
    {
        std::fprintf(stderr, "OPENYAMM_SWITCH_ASSET_ROOT names romfs:/ but this NRO has no embedded ROMFS.\n");
        unmountRomfs();
        return 2;
    }

    (void)romfsReady;
#endif

    const int result = runWithSwitchArguments(argc, argv);
    traceExit("runApplication returned", result);
    unmountRomfs();
    traceExit("romfs unmounted", result);
    // Written immediately before the return: reaching this line means the game itself finished, and whatever the
    // console does after it is not ours.
    traceExit("returning from main", result);
    // The log is block buffered, and the exit path ends in the homebrew loader, which unmaps this NRO and either
    // reloads hbmenu or panics on the way: a tail still in the buffer is lost exactly when it is wanted, which is why
    // a quit that ends in a panic left no shutdown lines at all (146's log stopped at the last frame print). One
    // flush here keeps the end of a run, and costs a single write when nothing is pending.
    std::fflush(nullptr);
    return result;
}
