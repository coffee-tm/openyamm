#pragma once

#include "game/app/GameUpdater.h"

#include <memory>
#include <string>

namespace OpenYAMM::Game
{
// The Switch port updates the way it is distributed: the NRO is a file on the SD card, and the build that replaces it
// is the one the port's own CI published. This factory lives in the executable (it needs curl), and SwitchMain hands
// it to GameUpdater::create once the console is up.
std::unique_ptr<GameUpdater> createSwitchUpdater(const std::string &baseUrl);

// The file the running NRO was started from, when the loader told us: the updater replaces that file, not a guess.
void switchSetApplicationPath(const char *pPath);

// Where the game's content lives (sdmc:/switch/openyamm/assets). The updater reads the card's index from it to tell
// which content release the card carries, so that a console on the newest build but with older content is told.
void switchUpdaterSetAssetRoot(const char *pPath);

// Before anything else runs: a build downloaded last session becomes the running one. The console has already loaded
// this NRO into memory, so the file behind it can be swapped; what changes is the next start.
void switchApplyPendingUpdate();
}
