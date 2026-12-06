#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace OpenYAMM::Game
{
// Makes sure the game content is installed below assetRoot (sdmc:/switch/openyamm/assets).
// Returns true when the content is ready: either it was already complete, or the
// bootstrap downloaded it. Shows its own progress window; needs no game assets.
bool switchBootstrapContent(const std::filesystem::path &assetRoot);

// The console's content is a separate thing from the port's build, and the two are checked against two different
// places: the NRO comes from the port's own GitHub releases (SwitchUpdater), the game content from upstream's signed
// channel (here). They were never one check, and no URL replaced the other.
//
// What is missing without this: a console whose build carries upstream 3.10 but whose installed index says 3.9 keeps
// running 3.9's content and nothing says so. The bootstrap does not notice either - it only downloads when the content
// cannot start the game at all (switchBootstrapContent), and a card with every world installed goes straight into the
// game.
//
// The rule this follows, and why each half of it is there:
//   - the channel's release is compared with the installed index's release: a newer channel means the card's content is
//     older than what upstream published;
//   - the channel's release is compared with the build's own upstream version: content newer than the build cannot be
//     mounted by it, so it is not offered. A console on 3.10 must not be told to take 3.11's content.
//
// Both comparisons are numeric on "X.Y" names (Engine::compareReleaseVersions); a name that is not one of those (a
// development build) is not compared and reports nothing.
struct ContentUpdateCheck
{
    // True when the channel publishes content this build can mount and the card does not have it yet.
    bool available = false;
    // The channel's release ("3.10").
    std::string channelRelease;
    // The release the card's index says it has ("3.9").
    std::string installedRelease;
    // How many packs the channel publishes that the card's index does not list, or whose file differs.
    size_t packCount = 0;
    // Why nothing was offered, for the log: "up to date", "the channel is newer than this build", "no usable index".
    std::string reason;
};

// Reads the card's index (the installed release) and the channel's signed manifest, and compares them. Never fails
// hard: a console that cannot reach the channel, or has no index yet, reports that nothing is offered and says why.
// The manifest is verified with the same keys the bootstrap uses, so a channel that cannot be verified is treated as
// unreachable.
ContentUpdateCheck switchCheckForContentUpdate(const std::filesystem::path &assetRoot,
                                                 const std::string &buildUpstreamVersion);

// Starts the console's sockets and libcurl, once per run, and says why when it cannot. The update check and the
// downloader both used to do this themselves; the second start fails on a service that is already running, and the
// content download never made its first request (r21 bootstrap.log: socketInitializeDefault 00000f59).
bool switchEnsureNetwork(std::string &error);

// Whether the card asks for the preview world (hesper). The content check counts the packs the downloader would
// fetch, so both read the same answer: settings.ini's include_preview_worlds, or a preview_worlds.on marker.
bool switchPreviewWorldsEnabled(const std::filesystem::path &assetRoot);

// The progress of a content update the game started, for the update screen to show. The download runs on its own
// thread and keeps running after the call that started it.
struct ContentUpdateProgress
{
    uint64_t doneBytes = 0;
    uint64_t totalBytes = 0;
    int donePacks = 0;
    int totalPacks = 0;
    bool finished = false;
    bool failed = false;
    std::string message;
    std::string detail;
};

// Starts the download of the content the channel publishes and the card does not have. The same downloader the
// first-start installer uses, without a window of its own: the game shows the progress.
void switchUpdateContentInBackground(const std::filesystem::path &assetRoot, bool includePreview);

// What the background download is doing.
void switchContentUpdateProgress(ContentUpdateProgress &progress);

// Stops the background download. The packs already downloaded are kept.
void switchCancelContentUpdate();
} // namespace OpenYAMM::Game
