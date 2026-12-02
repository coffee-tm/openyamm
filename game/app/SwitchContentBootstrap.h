#pragma once

#include <filesystem>

namespace OpenYAMM::Game
{
// Makes sure the game content is installed below assetRoot (sdmc:/switch/openyamm/assets).
// Returns true when the content is ready: either it was already complete, or the
// bootstrap downloaded it. Shows its own progress window; needs no game assets.
bool switchBootstrapContent(const std::filesystem::path &assetRoot);
}
