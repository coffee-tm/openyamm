#pragma once

#include <filesystem>
#include <string>

namespace OpenYAMM::Game
{
// The interface language written in <user data>/settings.ini ([gameplay] language), "en" when it names none.
std::string switchConfiguredLanguage(const std::filesystem::path &userDataRoot);

// Makes sure the optional packs of the given language (its fonts, its icons) are installed below assetRoot.
//
// The console has no updater: a release's own content arrives through the first-start bootstrap, but a language
// picked in Settings afterwards has nothing to fetch its packs, and the game plays in English instead. This runs the
// same signed channel the bootstrap reads, downloads only the packs of that language, and adds them to the installed
// index. It shows its own progress window and needs no game assets, so it runs before the game starts.
//
// Returns true when nothing is missing afterwards: the packs were installed already, or they are now. False means
// they are still missing (the window was cancelled, the network failed, or the index has no packs for the language);
// the game then plays in English, as before.
bool switchEnsureLanguageContent(const std::filesystem::path &assetRoot, const std::string &languageId);
}
