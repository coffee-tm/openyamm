#include "game/app/OpenYammMain.h"
#include "game/app/SwitchLanguageContent.h"
#include "game/app/SwitchUpdater.h"

#include "engine/NativeWindowResolver.h"

#include <SDL3/SDL.h>
#include <fcntl.h>
#include <switch.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef OPENYAMM_SWITCH_USER_DATA_DIR
#define OPENYAMM_SWITCH_USER_DATA_DIR "sdmc:/switch/openyamm"
#endif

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
void traceExit(const char *pWhat, int result)
{
    char line[192];
    const int formatted = std::snprintf(line, sizeof(line), "[exit] %s result=%d\n", pWhat, result);

    if (formatted <= 0)
    {
        return;
    }

    // A descriptor rather than a FILE, for the reason the log file already writes this way: fileno() is the only
    // way back from a FILE to a descriptor, and it is a POSIX function newlib keeps out of the global namespace
    // under -std=c++20 (engine/LogFile.cpp). O_APPEND because the previous checkpoints are the trace.
    const int descriptor = ::open("exit-trace.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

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
    // One run, one trace: the checkpoints of the previous run would otherwise be read as this run's.
    if (std::FILE *pFile = std::fopen("exit-trace.log", "w"))
    {
        std::fclose(pFile);
    }

    SDL_SetAppMetadata("OpenYAMM", nullptr, "io.github.openyamm.OpenYAMM");
    // Before the engine touches bgfx: without a native window handle it takes the headless path and fails.
    OpenYAMM::Engine::setNativeWindowResolver(&resolveSwitchWindow);
    // SDL3 uses positional face buttons; setting the legacy SDL2 hint name as well keeps older SDL3 snapshots that
    // still honour it consistent. GamepadInput swaps that diamond to the console's A/B layout on Switch.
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
    OpenYAMM::Game::setSwitchUpdaterFactory(&OpenYAMM::Game::createSwitchUpdater);

    const bool romfsReady = mountRomfs();

    if (!prepareSwitchUserDataDirectory())
    {
        unmountRomfs();
        return 2;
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
    return result;
}
