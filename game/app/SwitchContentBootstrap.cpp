#include "game/app/SwitchContentBootstrap.h"

#include "game/app/GameSettings.h"

#include <switch.h>

#include <curl/curl.h>
#include <SDL3/SDL.h>

#include "engine/AssetPackIndex.h"
#include "engine/update/ReleaseManifest.h"
#include "engine/update/Sha256.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// The Switch build has no self-updater (game/app/ContentSetup.cpp returns Quit on
// OPENYAMM_SWITCH), so a fresh installation has no way to get the game content.
// This bootstrap fills that gap: it downloads the Android content profile, which
// carries the x2 surface textures the Switch profile asks for, into the packaged
// layout AssetFileSystem mounts (assets/index.json + assets/packs/*.zip).
//
// The install carries every world the release ships - Xeen (IV+V), VI, VII, VIII and
// IX - and tops up the ones a card is missing on the next start. TLS verification is
// left off because libnx's ssl service cannot be handed a CA bundle here; the
// manifest is checked against the Ed25519 key compiled into the game, and every pack
// against the SHA-256 the signed manifest lists.

namespace OpenYAMM::Game
{
namespace
{
// The console's network is brought up exactly once per run. socketInitializeDefault is not
// reference counted: the update check calls it to read the channel, and the download then
// called it a second time and got 0xF59 back, which read as "this console has no network"
// and stopped every content download before its first request (r21, 2026-12-06). curl's
// global init has the same shape, so both live behind one gate.
std::once_flag gNetworkOnce;
Result gSocketResult = 0;
bool gCurlReady = false;

constexpr const char *UpdateBaseUrl = "https://jasicek.net/openyamm/updates/";
constexpr const char *ManifestRelativePath = "channels/stable/android-arm64.json";
constexpr const char *ManifestPlatform = "android-arm64";
constexpr const char *StoreDirectoryName = "packs";

// Every world the release ships: Might and Magic IV and V share the Xeen package and one
// menu entry, then VI, VII, VIII and IX. That is six worlds behind five continents, and
// the main menu offers one entry per mounted /worlds/<id>; installing only mm8 left four
// of them unreachable even when their packs were already on the card. The engine mounts
// whatever the index lists, so nothing else has to change for the entries to appear.
constexpr const char *WantedPackages[] = {"engine", "xeen", "mm6", "mm7", "mm8", "mm9"};

// Hesper is a world of its own in the channel, but not one of the six the release
// documents; keep it opt-in rather than adding a menu entry nobody asked for.
constexpr const char *PreviewPackages[] = {"hesper"};
constexpr const char *PreviewSetting = "include_preview_worlds";

// Bumped whenever this file changes so a log can be matched to an NRO build.
constexpr const char *BootstrapTag = "bootstrap-2026-12-22-compat-a";
// The download worker gets its own stack: std::thread inherits newlib's default,
// which is far too small for curl + TLS + the JSON parse (a silent overflow).
constexpr size_t WorkerStackSize = 512 * 1024;

// The engine's own log only opens once the content is in place, so a bootstrap
// that fails or crashes leaves no trace at all. Everything below therefore goes
// to its own unbuffered file, written next to the assets folder.
std::mutex gLogMutex;
std::FILE *gLog = nullptr;

void openBootstrapLog(const std::filesystem::path &userDataRoot)
{
    std::lock_guard<std::mutex> lock(gLogMutex);

    if (gLog != nullptr)
    {
        return;
    }

    // [logging] enabled=false keeps no file here either: this is one of the three logs a run can leave, and it is the
    // one written before the game's own switch is read. Answered from settings.ini directly for that reason.
    if (!OpenYAMM::Game::settingsRequestLogFile(userDataRoot / "settings.ini"))
    {
        return;
    }

    std::error_code error;
    std::filesystem::create_directories(userDataRoot, error);
    gLog = std::fopen((userDataRoot / "bootstrap.log").string().c_str(), "a");

    if (gLog != nullptr)
    {
        // Unbuffered: whatever is written survives a crash later in this run.
        std::setvbuf(gLog, nullptr, _IONBF, 0);
    }
}

void blog(const char *pFormat, ...)
{
    std::lock_guard<std::mutex> lock(gLogMutex);

    if (gLog == nullptr)
    {
        return;
    }

    const std::time_t now = std::time(nullptr);
    std::tm local = {};
    // localtime, not localtime_r: devkitPro's newlib does not declare the POSIX variant.
    if (const std::tm *pLocal = std::localtime(&now))
    {
        local = *pLocal;
    }
    std::fprintf(gLog, "[%02d:%02d:%02d] ", local.tm_hour, local.tm_min, local.tm_sec);

    va_list arguments;
    va_start(arguments, pFormat);
    std::vfprintf(gLog, pFormat, arguments);
    va_end(arguments);

    std::fputc('\n', gLog);
}

// Brings up sockets and curl once, whoever asks first, and reports the first failure to
// everyone after it. Every caller that used to do this itself (the update check, the
// downloader) has to come through here, or the second call fails on an already started
// socket service and takes the download with it.
bool ensureNetworkServices(std::string &error)
{
    std::call_once(gNetworkOnce, []()
    {
        gSocketResult = socketInitializeDefault();
        blog("socketInitializeDefault: %08x", gSocketResult);

        if (R_FAILED(gSocketResult))
        {
            return;
        }

        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        {
            blog("curl_global_init failed");
            return;
        }

        gCurlReady = true;
        blog("curl %s", curl_version());
    });

    if (R_FAILED(gSocketResult))
    {
        // The kernel's code, not a guess: "the console network services did not start".
        error = "socketInitializeDefault failed";
        return false;
    }

    if (!gCurlReady)
    {
        error = "curl_global_init failed";
        return false;
    }

    return true;
}


// SDL3 only turns pad input into SDL_EVENT_GAMEPAD_* for handles opened with
// SDL_OpenGamepad(): SDL_GamepadEventWatcher walks the list of open gamepads, so
// SDL_InitSubSystem(SDL_INIT_GAMEPAD) on its own leaves the event source empty and
// every button press is silently dropped. Keep the handles for the whole run.
constexpr int MaxGamepads = 4;

struct GamepadSet
{
    SDL_Gamepad *pPads[MaxGamepads] = {};
};

void openGamepad(GamepadSet &set, SDL_JoystickID id)
{
    for (SDL_Gamepad *pPad : set.pPads)
    {
        if (pPad != nullptr && SDL_GetGamepadID(pPad) == id)
        {
            return;
        }
    }

    for (SDL_Gamepad *&pSlot : set.pPads)
    {
        if (pSlot != nullptr)
        {
            continue;
        }

        pSlot = SDL_OpenGamepad(id);

        if (pSlot == nullptr)
        {
            blog("cannot open gamepad %d: %s", int(id), SDL_GetError());
            return;
        }

        const char *pName = SDL_GetGamepadName(pSlot);
        blog("gamepad %d opened (%s)", int(id), pName != nullptr ? pName : "unknown");
        return;
    }
}

void closeGamepad(GamepadSet &set, SDL_JoystickID id)
{
    for (SDL_Gamepad *&pSlot : set.pPads)
    {
        if (pSlot != nullptr && SDL_GetGamepadID(pSlot) == id)
        {
            SDL_CloseGamepad(pSlot);
            pSlot = nullptr;
            blog("gamepad %d removed", int(id));
            return;
        }
    }
}

void closeGamepads(GamepadSet &set)
{
    for (SDL_Gamepad *&pSlot : set.pPads)
    {
        if (pSlot != nullptr)
        {
            SDL_CloseGamepad(pSlot);
            pSlot = nullptr;
        }
    }
}

constexpr int ScreenWidth = 640;constexpr int ScreenHeight = 360;
constexpr float Margin = 24.0f;
constexpr float GlyphSize = float(SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE);

struct DownloadState
{
    std::atomic<uint64_t> doneBytes{0};
    std::atomic<uint64_t> totalBytes{0};
    std::atomic<int> donePacks{0};
    std::atomic<int> totalPacks{0};
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> failed{false};
    std::mutex messageMutex;
    std::string message = "Checking the content server...";
    std::string detail;
};

void setMessage(DownloadState &state, const std::string &message, const std::string &detail = {})
{
    std::lock_guard<std::mutex> lock(state.messageMutex);
    state.message = message;
    state.detail = detail;
}

void fail(DownloadState &state, const std::string &message, const std::string &detail = {})
{
    setMessage(state, message, detail);
    state.failed.store(true);
    state.finished.store(true);
}

std::string amountText(uint64_t bytes)
{
    char buffer[32] = {};

    if (bytes >= 1024ull * 1024ull * 1024ull)
    {
        std::snprintf(buffer, sizeof(buffer), "%.2f GB", double(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    else
    {
        std::snprintf(buffer, sizeof(buffer), "%.0f MB", double(bytes) / (1024.0 * 1024.0));
    }

    return buffer;
}

bool contentReady(const std::filesystem::path &assetRoot)
{
    std::string error;
    const std::optional<Engine::AssetPackIndex> index =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, error);

    return index && Engine::validateAssetPackFiles(*index, assetRoot / index->store, error);
}

std::string trimSetting(const std::string &text)
{
    const size_t begin = text.find_first_not_of(" \t\r\n");

    if (begin == std::string::npos)
    {
        return {};
    }

    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

// The game rewrites settings.ini from its own schema, so a key it does not know about can
// disappear between runs. A marker file next to it is what a player can leave on the card
// and be sure it stays; the settings key is the convenience path on top of that.
constexpr const char *PreviewMarkerFile = "preview_worlds.on";

// settings.ini is written by the game with one [gameplay] section. The key is looked for
// there, and anywhere else as a fallback so a hand-edited file still counts.
bool previewWorldsEnabled(const std::filesystem::path &userDataRoot)
{
    std::error_code markerError;

    if (std::filesystem::exists(userDataRoot / PreviewMarkerFile, markerError))
    {
        return true;
    }

    std::ifstream input(userDataRoot / "settings.ini");

    if (!input)
    {
        return false;
    }

    std::string line;

    while (std::getline(input, line))
    {
        const std::string text = trimSetting(line);

        if (text.empty() || text[0] == ';' || text[0] == '#')
        {
            continue;
        }

        if (text.front() == '[' && text.back() == ']')
        {
            continue;
        }

        const size_t separator = text.find('=');

        if (separator == std::string::npos
            || trimSetting(text.substr(0, separator)) != PreviewSetting)
        {
            continue;
        }

        const std::string value = trimSetting(text.substr(separator + 1));
        return value == "on" || value == "true" || value == "1" || value == "yes";
    }

    return false;
}

// Installing the other worlds is a one to two gigabyte download. It used to open on every
// start, which turned "play the game" into "wait for the download, or cancel it" - on a
// card that already plays. It is opt-in now: drop this file next to settings.ini and the
// next start offers the missing worlds. Same reasoning as PreviewMarkerFile: a marker
// survives the game rewriting settings.ini, and its absence is the default.
constexpr const char *TopUpMarkerFile = "topup_content.on";

bool topUpRequested(const std::filesystem::path &userDataRoot)
{
    std::error_code markerError;
    return std::filesystem::exists(userDataRoot / TopUpMarkerFile, markerError);
}

const Engine::AssetPackRecord *findInstalledPack(const Engine::AssetPackIndex *pInstalled, const std::string &id)
{
    if (pInstalled == nullptr)
    {
        return nullptr;
    }

    for (const Engine::AssetPackRecord &pack : pInstalled->packs)
    {
        if (pack.id == id)
        {
            return &pack;
        }
    }

    return nullptr;
}

// A package only counts as installed through one of its own packs: a language pack reuses
// the package name (lang-de.mm6.audio.0 has package "mm6"), so a German voice pack must
// not be mistaken for the MM6 world.
bool packageInstalled(const Engine::AssetPackIndex &index, const std::filesystem::path &storeRoot,
                      const std::string &package){
    std::error_code fileError;

    for (const Engine::AssetPackRecord &pack : index.packs)
    {
        if (pack.package != package || !pack.language.empty())
        {
            continue;
        }

        const uintmax_t size = std::filesystem::file_size(storeRoot / pack.file, fileError);

        if (!fileError && size == pack.size)
        {
            return true;
        }
    }

    return false;
}

// The index may exist and start the game while only one world is on the card: that is the
// state a 2.2 GB MM8-only install is in. Everything the release ships has to be there
// before the updater can report that there is nothing to do.
bool contentCoversGames(const std::filesystem::path &assetRoot, bool includePreview)
{
    std::string error;
    const std::optional<Engine::AssetPackIndex> index =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, error);

    if (!index)
    {
        return false;
    }

    const std::filesystem::path storeRoot = assetRoot / index->store;

    for (const char *pName : WantedPackages)
    {
        if (!packageInstalled(*index, storeRoot, pName))
        {
            return false;
        }
    }

    if (includePreview)
    {
        for (const char *pName : PreviewPackages)
        {
            if (!packageInstalled(*index, storeRoot, pName))
            {
                return false;
            }
        }
    }

    return true;
}

size_t writeToMemory(char *pData, size_t elementSize, size_t elementCount, void *pUserData)
{
    const size_t bytes = elementSize * elementCount;
    static_cast<std::string *>(pUserData)->append(pData, bytes);
    return bytes;
}

struct FileSink
{
    std::FILE *pFile = nullptr;
    DownloadState *pState = nullptr;
};

size_t writeToFile(char *pData, size_t elementSize, size_t elementCount, void *pUserData)
{
    auto *pSink = static_cast<FileSink *>(pUserData);
    const size_t bytes = elementSize * elementCount;

    if (pSink->pState->cancel.load())
    {
        return 0;
    }

    if (std::fwrite(pData, 1, bytes, pSink->pFile) != bytes)
    {
        return 0;
    }

    pSink->pState->doneBytes.fetch_add(bytes);
    return bytes;
}

int checkCancel(void *pUserData, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<DownloadState *>(pUserData)->cancel.load() ? 1 : 0;
}

void configureCommon(CURL *pCurl)
{
    curl_easy_setopt(pCurl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(pCurl, CURLOPT_MAXREDIRS, 5L);
    // A card that already plays must not sit on a dead connection before it starts; this
    // window is only a top-up, and the download itself has its own low-speed timeout.
    curl_easy_setopt(pCurl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(pCurl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(pCurl, CURLOPT_LOW_SPEED_TIME, 120L);
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(pCurl, CURLOPT_USERAGENT, "OpenYAMM-Switch/1.0");
    curl_easy_setopt(pCurl, CURLOPT_NOSIGNAL, 1L);
}

bool httpGetText(const std::string &url, std::string &text, std::string &error)
{
    CURL *pCurl = curl_easy_init();

    if (pCurl == nullptr)
    {
        error = "cannot create an HTTP request";
        return false;
    }

    text.clear();
    configureCommon(pCurl);
    curl_easy_setopt(pCurl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, writeToMemory);
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &text);

    const CURLcode result = curl_easy_perform(pCurl);
    long status = 0;
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(pCurl);

    if (result != CURLE_OK)
    {
        error = std::string(curl_easy_strerror(result)) + " for " + url;
        return false;
    }

    if (status != 200)
    {
        error = "HTTP " + std::to_string(int(status)) + " for " + url;
        return false;
    }

    return true;
}

bool httpDownload(const std::string &url, const std::filesystem::path &part, uint64_t offset,
                  DownloadState *pState, std::string &error)
{
    std::FILE *pFile = std::fopen(part.string().c_str(), offset > 0 ? "ab" : "wb");

    if (pFile == nullptr)
    {
        error = "cannot write " + part.string();
        return false;
    }

    CURL *pCurl = curl_easy_init();

    if (pCurl == nullptr)
    {
        std::fclose(pFile);
        error = "cannot start an HTTP transfer";
        return false;
    }

    FileSink sink{pFile, pState};
    configureCommon(pCurl);
    curl_easy_setopt(pCurl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, writeToFile);
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(pCurl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(pCurl, CURLOPT_XFERINFOFUNCTION, checkCancel);
    curl_easy_setopt(pCurl, CURLOPT_XFERINFODATA, pState);

    if (offset > 0)
    {
        curl_easy_setopt(pCurl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
    }

    const CURLcode result = curl_easy_perform(pCurl);
    long status = 0;
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(pCurl);
    std::fclose(pFile);

    if (result != CURLE_OK)
    {
        error = std::string(curl_easy_strerror(result)) + " for " + url;
        return false;
    }

    if (status != 200 && status != 206)
    {
        error = "HTTP " + std::to_string(int(status)) + " for " + url;
        return false;
    }

    // A server that ignores Range sends the whole file: the partial data on disk
    // would be glued in front of it.
    if (offset > 0 && status == 200)
    {
        error = "the server ignored the resume request";
        return false;
    }

    return true;
}

bool wantsPackage(const std::string &package, bool includePreview)
{
    for (const char *pName : WantedPackages)
    {
        if (package == pName)
        {
            return true;
        }
    }

    if (includePreview)
    {
        for (const char *pName : PreviewPackages)
        {
            if (package == pName)
            {
                return true;
            }
        }
    }

    return false;
}

std::string escapeJson(const std::string &text)
{
    std::string escaped;
    escaped.reserve(text.size() + 8);

    for (const char character : text)
    {
        if (character == '"' || character == '\\')
        {
            escaped.push_back('\\');
        }

        escaped.push_back(character);
    }

    return escaped;
}

void appendPackJson(std::string &text, const Engine::AssetPackRecord &pack)
{
    text += "  {\"id\": \"" + escapeJson(pack.id) + "\", \"package\": \"" + escapeJson(pack.package)
        + "\", \"mount\": \"" + escapeJson(pack.mount) + "\", \"file\": \"" + escapeJson(pack.file)
        + "\", \"size\": " + std::to_string(pack.size) + ", \"content_id\": \"" + escapeJson(pack.contentId)
        + "\", \"sha256\": \"" + escapeJson(pack.sha256) + "\"";

    if (!pack.language.empty())
    {
        text += ", \"language\": \"" + escapeJson(pack.language) + "\"";
    }

    text += "}";
}

std::string buildIndexJson(const Engine::ReleaseManifest &manifest, const std::vector<size_t> &selected,
                           const Engine::AssetPackIndex *pInstalled)
{
    std::string text;
    text += "{\n";
    text += " \"schema\": 1,\n";
    text += " \"release\": \"" + escapeJson(manifest.release) + "\",\n";
    text += " \"build\": \"" + escapeJson(manifest.build) + "\",\n";
    text += " \"profile\": \"" + std::string(ManifestPlatform) + "\",\n";
    text += " \"content_format\": " + std::to_string(manifest.contentFormat) + ",\n";
    text += " \"store\": \"" + std::string(StoreDirectoryName) + "\",\n";
    text += " \"packs\": [\n";

    for (size_t position = 0; position < selected.size(); ++position)
    {
        appendPackJson(text, manifest.packs[selected[position]]);

        if (position + 1 < selected.size())
        {
            text += ",";
        }

        text += "\n";
    }

    // The language installer owns these records; this file has no list for them. Keeping
    // whatever the installed index already had means a content update never drops the
    // chosen language's fonts - which would turn every Chinese character into a "?".
    text += " ],\n \"language_packs\": [\n";

    bool firstLanguage = true;

    if (pInstalled != nullptr)
    {
        for (const Engine::AssetPackRecord &pack : pInstalled->packs)
        {
            if (pack.language.empty())
            {
                continue;
            }

            const bool inRelease = std::any_of(selected.begin(), selected.end(),
                [&manifest, &pack](size_t index)
                {
                    return manifest.packs[index].id == pack.id;
                });

            if (inRelease)
            {
                continue;
            }

            if (!firstLanguage)
            {
                text += ",\n";
            }

            appendPackJson(text, pack);
            firstLanguage = false;
        }
    }

    text += "\n ]\n}\n";
    return text;
}

bool downloadPack(const std::string &url, const std::filesystem::path &target,
                  const Engine::AssetPackRecord &pack, DownloadState *pState, std::string &error)
{
    const std::filesystem::path part(target.string() + ".part");

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        std::error_code fileError;
        uint64_t offset = 0;
        const uintmax_t existing = std::filesystem::file_size(part, fileError);

        if (!fileError && existing <= pack.size)
        {
            offset = existing;
        }
        else
        {
            std::filesystem::remove(part, fileError);
        }

        const uint64_t doneBefore = pState->doneBytes.load();

        if (!httpDownload(url, part, offset, pState, error))
        {
            pState->doneBytes.store(doneBefore);

            if (pState->cancel.load())
            {
                return false;
            }

            std::filesystem::remove(part, fileError);
            continue;
        }

        const uintmax_t size = std::filesystem::file_size(part, fileError);

        if (fileError || size != pack.size)
        {
            pState->doneBytes.store(doneBefore);
            std::filesystem::remove(part, fileError);
            error = "the pack " + pack.file + " has the wrong size";
            continue;
        }

        const std::optional<std::string> digest = Engine::sha256File(part);

        if (!digest || *digest != pack.sha256)
        {
            pState->doneBytes.store(doneBefore);
            std::filesystem::remove(part, fileError);
            error = "the pack " + pack.file + " failed its checksum";
            continue;
        }

        std::filesystem::remove(target, fileError);
        std::filesystem::rename(part, target, fileError);

        if (fileError)
        {
            error = "cannot move " + part.string() + " into place";
            return false;
        }

        return true;
    }

    return false;
}

void runDownload(std::filesystem::path assetRoot, DownloadState *pState, bool includePreview,
                 const std::string &preloadedManifest)
{
    std::string error;

    setMessage(*pState, "Checking the content server...");

    // Networking is brought up here, not before the window: a failure has to be
    // readable on screen instead of closing the game with no explanation. It is the one
    // shared gate (ensureNetworkServices): the update check that ran a moment ago already
    // started the socket service, and starting it twice is what stopped every download.
    if (!ensureNetworkServices(error))
    {
        fail(*pState, "The console network services did not start.", error);
        return;
    }

    std::string manifestText;

    if (preloadedManifest.empty())
    {
        const std::string manifestUrl = std::string(UpdateBaseUrl) + ManifestRelativePath;
        std::string signatureText;
        blog("fetching %s", manifestUrl.c_str());
        if (!httpGetText(manifestUrl, manifestText, error) || !httpGetText(manifestUrl + ".sig", signatureText, error))
        {
            blog("manifest download failed: %s", error.c_str());
            fail(*pState, "Cannot reach the content server. Connect the console to the internet and start again.",
                 error);
            return;
        }
        blog("manifest downloaded (%zu bytes) + signature (%zu bytes)", manifestText.size(), signatureText.size());
        if (!Engine::verifyManifestSignature(manifestText, signatureText, Engine::releaseManifestPublicKeys(), error))
        {
            blog("manifest signature rejected: %s", error.c_str());
            fail(*pState, "The content list did not verify; the download was stopped.", error);
            return;
        }
        blog("manifest signature verified");
    }
    else
    {
        manifestText = preloadedManifest;
        blog("using preselected content manifest (%zu bytes), verified by the compatibility bootstrap",
             manifestText.size());
    }

    std::optional<Engine::ReleaseManifest> manifest = Engine::parseReleaseManifest(manifestText, error);

    if (!manifest || manifest->platform != ManifestPlatform)
    {
        blog("unexpected manifest: %s", manifest ? manifest->platform.c_str() : error.c_str());
        fail(*pState, "The content server sent an unexpected release.", manifest ? manifest->platform : error);
        return;
    }

    blog("manifest release %s build %s, %zu packs, content format %u", manifest->release.c_str(),
         manifest->build.c_str(), manifest->packs.size(), manifest->contentFormat);

    if (manifest->contentFormat != Engine::SupportedContentFormat)
    {
        blog("content format %u is not supported", manifest->contentFormat);
        fail(*pState, "This build cannot read the published content format.",
             std::to_string(manifest->contentFormat));
        return;
    }

    if (manifest->packUrls.size() != manifest->packs.size())
    {
        fail(*pState, "The content list is malformed; the download was stopped.",
             "pack url count mismatch");
        return;
    }

    std::vector<size_t> selected;

    for (size_t index = 0; index < manifest->packs.size(); ++index)
    {
        const Engine::AssetPackRecord &pack = manifest->packs[index];

        if (!pack.language.empty() || !wantsPackage(pack.package, includePreview))
        {
            continue;
        }

        selected.push_back(index);
    }

    if (selected.empty())
    {
        fail(*pState, "The published release has no content for this build.");
        return;
    }

    blog("worlds requested: %s", includePreview ? "xeen, mm6, mm7, mm8, mm9 and hesper"
                                                     : "xeen, mm6, mm7, mm8, mm9");

    // The records of the chosen language are appended to this index by the language
    // installer; they are carried over into the rebuilt one.
    std::string indexError;
    const std::optional<Engine::AssetPackIndex> installed =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);

    if (!installed)
    {
        blog("no installed index to carry language packs over: %s", indexError.c_str());
    }

    std::error_code fileError;
    const std::filesystem::path storeRoot = assetRoot / StoreDirectoryName;
    std::filesystem::create_directories(storeRoot, fileError);

    struct Job
    {
        size_t packIndex = 0;
        uint64_t offset = 0;
    };

    std::vector<Job> jobs;
    uint64_t totalBytes = 0;

    for (const size_t index : selected)
    {
        const Engine::AssetPackRecord &pack = manifest->packs[index];
        const std::filesystem::path target = storeRoot / pack.file;
        const uintmax_t size = std::filesystem::file_size(target, fileError);

        bool upToDate = false;

        if (!fileError && size == pack.size)
        {
            const Engine::AssetPackRecord *pOld = findInstalledPack(installed ? &*installed : nullptr, pack.id);

            // A pack the index never listed (the other games on a card installed before they
            // were wanted) is trusted by its size: hashing gigabytes at every start is not an
            // option. One the index did list has its digest recorded, so a same-size file with
            // a different digest still means the release replaced the content.
            upToDate = pOld == nullptr || pOld->sha256 == pack.sha256;
        }

        if (upToDate)
        {
            ++pState->donePacks;
            continue;
        }

        const std::filesystem::path part(target.string() + ".part");
        const uintmax_t partSize = std::filesystem::file_size(part, fileError);
        uint64_t offset = 0;

        if (!fileError && partSize <= pack.size)
        {
            offset = partSize;
        }

        jobs.push_back(Job{index, offset});
        totalBytes += pack.size - offset;
    }

    pState->totalBytes.store(totalBytes);
    pState->totalPacks.store(int(jobs.size()));
    pState->donePacks.store(int(selected.size() - jobs.size()));
    blog("%zu of %zu packs selected, %llu bytes to download, %zu already present", jobs.size(), selected.size(),
         static_cast<unsigned long long>(totalBytes), selected.size() - jobs.size());

    for (size_t position = 0; position < jobs.size(); ++position)
    {
        if (pState->cancel.load())
        {
            pState->finished.store(true);
            return;
        }

        const Job &job = jobs[position];
        const Engine::AssetPackRecord &pack = manifest->packs[job.packIndex];
        const std::filesystem::path target = storeRoot / pack.file;

        setMessage(*pState, "Downloading the game content",
                   "Pack " + std::to_string(position + 1) + " of " + std::to_string(jobs.size()) + ": "
                       + pack.package);

        if (!downloadPack(std::string(UpdateBaseUrl) + manifest->packUrls[job.packIndex], target, pack, pState,
                          error))
        {
            if (pState->cancel.load())
            {
                blog("download cancelled after %d packs", pState->donePacks.load());
                pState->finished.store(true);
                return;
            }

            blog("pack %s failed: %s", pack.file.c_str(), error.c_str());
            fail(*pState, "The download stopped. Check the connection and start the game again; finished packs are "
                          "kept.", error);
            return;
        }

        pState->donePacks.fetch_add(1);
        blog("pack %d/%zu done: %s (%s)", pState->donePacks.load(), jobs.size(), pack.file.c_str(),
             pack.package.c_str());
    }

    setMessage(*pState, "Finishing the installation...");
    blog("all packs downloaded, writing %s", Engine::AssetPackIndexFileName);
    const std::string indexText = buildIndexJson(*manifest, selected, installed ? &*installed : nullptr);
    const std::filesystem::path indexTemporary = assetRoot / "index.json.tmp";
    {
        std::ofstream output(indexTemporary, std::ios::binary | std::ios::trunc);
        output.write(indexText.data(), std::streamsize(indexText.size()));
        output.flush();

        if (!output)
        {
            fail(*pState, "Cannot write the content index to the SD card.");
            return;
        }
    }

    std::filesystem::remove(assetRoot / Engine::AssetPackIndexFileName, fileError);
    std::filesystem::rename(indexTemporary, assetRoot / Engine::AssetPackIndexFileName, fileError);

    if (fileError)
    {
        blog("cannot rename the index: %s", fileError.message().c_str());
        fail(*pState, "Cannot write the content index to the SD card.");
        return;
    }

    blog("content installed under %s", assetRoot.string().c_str());
    pState->finished.store(true);
}

std::vector<std::string> wrapText(const std::string &text, size_t columns)
{
    std::vector<std::string> lines;
    std::string line;
    size_t start = 0;

    while (start < text.size())
    {
        size_t end = text.find(' ', start);
        end = end == std::string::npos ? text.size() : end;
        const std::string word = text.substr(start, end - start);

        if (!line.empty() && line.size() + 1 + word.size() > columns)
        {
            lines.push_back(line);
            line.clear();
        }

        line += (line.empty() ? "" : " ") + word;
        start = end + 1;
    }

    if (!line.empty())
    {
        lines.push_back(line);
    }

    return lines;
}


void drawLine(SDL_Renderer *pRenderer, float x, float y, float scale, const std::string &text)
{
    SDL_SetRenderScale(pRenderer, scale, scale);
    SDL_RenderDebugText(pRenderer, x / scale, y / scale, text.c_str());
    SDL_SetRenderScale(pRenderer, 1.0f, 1.0f);
}

// Compatibility path for a console whose NRO is older than the channel's latest content.
// The channel itself only has the newest signed manifest; history manifests are in
// updates/history/<release>/android-arm64.json. Newly published ones carry a .sig; old
// ones were published unsigned, so their exact bytes are pinned in this binary. Only
// releases retained by the server (the first three in releases.json) are offered, and
// a target never goes above the build's own upstream version.
struct PinnedHistoryManifest
{
    const char *release;
    const char *sha256;
};

constexpr PinnedHistoryManifest PinnedHistoryManifests[] = {
    {"3.28", "640c215117f8baca4e7d606c172ce15727415e542eac8249501e2166ca3c520f"},
    {"3.27", "698fd30370c144a7b5a4a536475befa163ef2df08ae7273ffbff9d6de0c10ec7"},
    {"3.26", "f38adedf856bae5c6e8fe437ff8831e1364089d81f300d10cfc1cc8e5d2430a0"},
};

constexpr const char *ContentTargetMarkerFile = "content_target.txt";

struct ContentTargetOption
{
    std::string release;
    std::string manifestText;
    size_t packCount = 0;
    uint64_t downloadBytes = 0;
    bool matchesBuild = false;
};

struct ContentTargetResolution
{
    bool ok = false;
    bool needsUpdate = false;
    bool blocked = false;
    std::string installedRelease;
    std::string channelRelease;
    std::string defaultRelease;
    std::string defaultManifest;
    std::vector<ContentTargetOption> options;
    std::string reason;
};

int compareVersions(const std::string &left, const std::string &right)
{
    const std::optional<int> comparison = Engine::compareReleaseVersions(left, right);
    if (comparison)
    {
        return *comparison;
    }
    return left.compare(right);
}

std::string readContentTargetMarker(const std::filesystem::path &userDataRoot, const std::string &buildVersion)
{
    std::ifstream input(userDataRoot / ContentTargetMarkerFile);
    if (!input)
    {
        return {};
    }
    std::string line;
    std::getline(input, line);
    line = trimSetting(line);
    const size_t separator = line.find('|');
    if (separator == std::string::npos || line.substr(0, separator) != buildVersion)
    {
        return {};
    }
    return line.substr(separator + 1);
}

bool writeContentTargetMarker(const std::filesystem::path &userDataRoot, const std::string &buildVersion,
                              const std::string &release)
{
    std::error_code error;
    std::filesystem::create_directories(userDataRoot, error);
    std::ofstream output(userDataRoot / ContentTargetMarkerFile, std::ios::binary | std::ios::trunc);
    output << buildVersion << "|" << release << "\n";
    return bool(output);
}

bool isPinnedHistoryManifest(const std::string &release, const std::string &manifestText, std::string &error)
{
    for (const PinnedHistoryManifest &entry : PinnedHistoryManifests)
    {
        if (release != entry.release)
        {
            continue;
        }
        const std::string digest = Engine::sha256Hex(manifestText.data(), manifestText.size());
        if (digest == entry.sha256)
        {
            return true;
        }
        error = "pinned history manifest hash mismatch for " + release;
        return false;
    }
    error = "history manifest for " + release + " is not pinned in this build";
    return false;
}

std::vector<std::string> parseHistoryReleaseList(const std::string &text)
{
    std::vector<std::string> releases;
    size_t position = 0;
    while (true)
    {
        const size_t quote = text.find('"', position);
        if (quote == std::string::npos)
        {
            break;
        }
        const size_t endQuote = text.find('"', quote + 1);
        if (endQuote == std::string::npos)
        {
            break;
        }
        const std::string token = text.substr(quote + 1, endQuote - quote - 1);
        position = endQuote + 1;
        if (token.size() < 3 || token.find('.') == std::string::npos)
        {
            continue;
        }
        bool versionName = true;
        for (const char c : token)
        {
            if ((c < '0' || c > '9') && c != '.')
            {
                versionName = false;
                break;
            }
        }
        if (versionName)
        {
            releases.push_back(token);
        }
    }
    return releases;
}

std::vector<std::string> fetchRetainedHistoryReleases(std::string &error)
{
    std::string text;
    if (!httpGetText(std::string(UpdateBaseUrl) + "history/releases.json", text, error))
    {
        blog("history releases list unavailable: %s", error.c_str());
        return {};
    }
    std::vector<std::string> all = parseHistoryReleaseList(text);
    if (all.size() > 3)
    {
        all.resize(3);
    }
    return all;
}

bool fetchVerifiedHistoryManifest(const std::string &release, std::string &manifestText,
                                  Engine::ReleaseManifest &outManifest, std::string &error)
{
    const std::string url = std::string(UpdateBaseUrl) + "history/" + release + "/" + ManifestPlatform + ".json";
    if (!httpGetText(url, manifestText, error))
    {
        blog("history manifest %s unavailable: %s", release.c_str(), error.c_str());
        return false;
    }

    bool verified = false;
    std::string signatureText;
    std::string signatureError;
    if (httpGetText(url + ".sig", signatureText, signatureError)
        && Engine::verifyManifestSignature(manifestText, signatureText, Engine::releaseManifestPublicKeys(), signatureError))
    {
        verified = true;
        blog("history manifest %s verified by signature", release.c_str());
    }
    if (!verified)
    {
        std::string pinError;
        if (!isPinnedHistoryManifest(release, manifestText, pinError))
        {
            error = pinError;
            blog("history manifest %s rejected: %s", release.c_str(), pinError.c_str());
            return false;
        }
        verified = true;
        blog("history manifest %s verified by pinned SHA-256", release.c_str());
    }

    std::string parseError;
    const std::optional<Engine::ReleaseManifest> parsed = Engine::parseReleaseManifest(manifestText, parseError);
    if (!parsed || parsed->release != release || parsed->platform != ManifestPlatform)
    {
        error = "history manifest " + release + " is malformed or for another platform";
        blog("%s", error.c_str());
        return false;
    }
    if (parsed->contentFormat != Engine::SupportedContentFormat)
    {
        error = "history manifest " + release + " uses an unsupported content format";
        blog("%s", error.c_str());
        return false;
    }
    if (parsed->packUrls.size() != parsed->packs.size())
    {
        error = "history manifest " + release + " has a pack URL count mismatch";
        blog("%s", error.c_str());
        return false;
    }
    outManifest = *parsed;
    return true;
}

void countTargetPacks(const Engine::ReleaseManifest &manifest, const Engine::AssetPackIndex *pInstalled,
                      const std::filesystem::path &assetRoot, bool includePreview, size_t &packCount,
                      uint64_t &downloadBytes)
{
    packCount = 0;
    downloadBytes = 0;
    const std::filesystem::path storeRoot = assetRoot / StoreDirectoryName;
    std::error_code fileError;

    for (const Engine::AssetPackRecord &pack : manifest.packs)
    {
        if (!pack.language.empty() || !wantsPackage(pack.package, includePreview))
        {
            continue;
        }
        const Engine::AssetPackRecord *pOld = findInstalledPack(pInstalled, pack.id);
        if (pOld == nullptr || pOld->file != pack.file || pOld->sha256 != pack.sha256)
        {
            ++packCount;
            const std::filesystem::path target = storeRoot / pack.file;
            const uintmax_t size = std::filesystem::file_size(target, fileError);
            const bool upToDate = !fileError && size == pack.size
                && (pOld == nullptr || pOld->sha256 == pack.sha256);
            if (!upToDate)
            {
                downloadBytes += pack.size;
            }
        }
    }
}

ContentTargetResolution resolveContentTargets(const std::filesystem::path &assetRoot,
                                              const std::string &buildUpstreamVersion)
{
    ContentTargetResolution resolution;
    std::string indexError;
    const std::optional<Engine::AssetPackIndex> installed =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);
    if (!installed)
    {
        blog("content target: no usable installed index (%s)", indexError.c_str());
    }
    else
    {
        resolution.installedRelease = installed->release;
    }

    const std::string channelUrl = std::string(UpdateBaseUrl) + ManifestRelativePath;
    std::string channelText;
    std::string channelSignature;
    std::string error;
    if (!httpGetText(channelUrl, channelText, error)
        || !httpGetText(channelUrl + ".sig", channelSignature, error))
    {
        resolution.reason = "cannot reach the content server (" + error + ")";
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }
    if (!Engine::verifyManifestSignature(channelText, channelSignature, Engine::releaseManifestPublicKeys(), error))
    {
        resolution.reason = "the signed channel manifest did not verify (" + error + ")";
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }
    std::string parseError;
    const std::optional<Engine::ReleaseManifest> channel =
        Engine::parseReleaseManifest(channelText, parseError);
    if (!channel || channel->platform != ManifestPlatform)
    {
        resolution.reason = "the channel manifest is unreadable (" + parseError + ")";
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }

    resolution.channelRelease = channel->release;
    const std::optional<int> againstBuild = Engine::compareReleaseVersions(channel->release, buildUpstreamVersion);
    if (!againstBuild)
    {
        resolution.reason = "release name is not numeric";
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }

    const bool includePreview = previewWorldsEnabled(assetRoot.parent_path());

    if (*againstBuild <= 0)
    {
        resolution.ok = true;
        resolution.defaultRelease = channel->release;
        resolution.defaultManifest = channelText;

        size_t packCount = 0;
        uint64_t bytes = 0;
        countTargetPacks(*channel, installed ? &*installed : nullptr, assetRoot, includePreview, packCount, bytes);
        if (!resolution.installedRelease.empty())
        {
            const int againstInstalled = compareVersions(channel->release, resolution.installedRelease);
            if (againstInstalled < 0)
            {
                resolution.reason = "the card's content is newer than the channel publishes";
                resolution.defaultRelease.clear();
                resolution.defaultManifest.clear();
                blog("content target: %s", resolution.reason.c_str());
                return resolution;
            }
            if (againstInstalled == 0)
            {
                resolution.reason = "the card already has the channel release";
                blog("content target: %s", resolution.reason.c_str());
                return resolution;
            }
        }
        if (packCount > 0)
        {
            ContentTargetOption option;
            option.release = channel->release;
            option.manifestText = channelText;
            option.packCount = packCount;
            option.downloadBytes = bytes;
            option.matchesBuild = compareVersions(channel->release, buildUpstreamVersion) == 0;
            resolution.options.push_back(option);
            resolution.needsUpdate = true;
        }
        resolution.reason = "channel is compatible with this build";
        blog("content target: %s (channel %s, default %s)", resolution.reason.c_str(), channel->release.c_str(),
             resolution.defaultRelease.c_str());
        return resolution;
    }

    // The channel is newer than this NRO. Look for a retained historical release that is
    // not newer than the build, with a signed manifest or one pinned in this binary.
    std::string releasesError;
    std::vector<std::string> retained = fetchRetainedHistoryReleases(releasesError);
    std::vector<std::string> candidates;
    for (const PinnedHistoryManifest &entry : PinnedHistoryManifests)
    {
        const std::string release = entry.release;
        if (compareVersions(release, buildUpstreamVersion) > 0)
        {
            continue;
        }
        if (!retained.empty()
            && std::find(retained.begin(), retained.end(), release) == retained.end())
        {
            continue;
        }
        candidates.push_back(release);
    }
    std::sort(candidates.begin(), candidates.end(), [](const std::string &left, const std::string &right)
    {
        return compareVersions(left, right) > 0;
    });

    if (candidates.empty())
    {
        resolution.ok = true;
        resolution.reason = "no retained compatible content release is pinned for this build; update the NRO";
        resolution.blocked = resolution.installedRelease.empty()
            || compareVersions(resolution.installedRelease, buildUpstreamVersion) < 0;
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }

    const std::string preferred = readContentTargetMarker(assetRoot.parent_path(), buildUpstreamVersion);
    bool haveDefault = false;
    bool preferredMatched = false;
    for (const std::string &release : candidates)
    {
        std::string manifestText;
        Engine::ReleaseManifest manifest;
        std::string manifestError;
        if (!fetchVerifiedHistoryManifest(release, manifestText, manifest, manifestError))
        {
            continue;
        }
        size_t packCount = 0;
        uint64_t bytes = 0;
        countTargetPacks(manifest, installed ? &*installed : nullptr, assetRoot, includePreview, packCount, bytes);

        ContentTargetOption option;
        option.release = release;
        option.manifestText = manifestText;
        option.packCount = packCount;
        option.downloadBytes = bytes;
        option.matchesBuild = compareVersions(release, buildUpstreamVersion) == 0;

        const bool newerThanInstalled = resolution.installedRelease.empty()
            || compareVersions(release, resolution.installedRelease) > 0;
        const bool downgradeToBuild = !resolution.installedRelease.empty()
            && compareVersions(resolution.installedRelease, release) > 0 && option.matchesBuild;
        if ((newerThanInstalled || downgradeToBuild) && packCount > 0)
        {
            resolution.options.push_back(option);
        }

        if (!haveDefault && (option.matchesBuild || resolution.installedRelease.empty()
                             || compareVersions(release, resolution.installedRelease) >= 0))
        {
            resolution.defaultRelease = release;
            resolution.defaultManifest = manifestText;
            haveDefault = true;
        }

        if (!preferred.empty() && preferred == release && !resolution.installedRelease.empty()
            && compareVersions(preferred, resolution.installedRelease) == 0)
        {
            preferredMatched = true;
            resolution.defaultRelease = release;
            resolution.defaultManifest = manifestText;
        }
    }

    if (preferredMatched)
    {
        resolution.ok = true;
        resolution.needsUpdate = false;
        resolution.options.clear();
        resolution.reason = "card content matches the player's saved target " + preferred;
        blog("content target: %s", resolution.reason.c_str());
        return resolution;
    }

    resolution.ok = true;
    resolution.needsUpdate = !resolution.options.empty();
    if (!resolution.needsUpdate && !haveDefault)
    {
        resolution.blocked = resolution.installedRelease.empty()
            || compareVersions(resolution.installedRelease, buildUpstreamVersion) < 0;
    }
    if (resolution.installedRelease.empty())
    {
        resolution.reason = "first install: compatible content available from the channel history";
    }
    else if (resolution.needsUpdate)
    {
        resolution.reason = "the channel is newer than this build; compatible releases are offered below";
    }
    else
    {
        resolution.reason = "the card already has a compatible release";
    }
    blog("content target: %s (installed %s, channel %s, options %zu, default %s)", resolution.reason.c_str(),
         resolution.installedRelease.c_str(), resolution.channelRelease.c_str(), resolution.options.size(),
         resolution.defaultRelease.c_str());
    return resolution;
}

int chooseContentTarget(const ContentTargetResolution &resolution)
{
    if (resolution.options.empty())
    {
        return -1;
    }

    int selected = 0;
    for (size_t i = 0; i < resolution.options.size(); ++i)
    {
        if (resolution.options[i].release == resolution.defaultRelease)
        {
            selected = int(i);
            break;
        }
    }

    GamepadSet pads;
    bool uiReady = SDL_InitSubSystem(SDL_INIT_VIDEO);
    SDL_Window *pWindow = nullptr;
    SDL_Renderer *pRenderer = nullptr;

    if (!uiReady)
    {
        blog("target selection: SDL_INIT_VIDEO failed: %s", SDL_GetError());
    }
    else
    {
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        {
            blog("target selection: SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
        }
        else
        {
            int count = 0;
            SDL_JoystickID *pIds = SDL_GetGamepads(&count);
            for (int i = 0; i < count; ++i)
            {
                openGamepad(pads, pIds[i]);
            }
            if (pIds != nullptr)
            {
                SDL_free(pIds);
            }
        }
        if (!SDL_GL_LoadLibrary(nullptr))
        {
            blog("target selection: SDL_GL_LoadLibrary failed: %s", SDL_GetError());
        }
        pWindow = SDL_CreateWindow("OpenYAMM", ScreenWidth * 2, ScreenHeight * 2, 0);
        if (pWindow != nullptr)
        {
            pRenderer = SDL_CreateRenderer(pWindow, "opengles2");
            if (pRenderer == nullptr)
            {
                pRenderer = SDL_CreateRenderer(pWindow, nullptr);
            }
        }
        uiReady = pRenderer != nullptr;
        if (uiReady)
        {
            SDL_SetRenderLogicalPresentation(pRenderer, ScreenWidth, ScreenHeight,
                                             SDL_LOGICAL_PRESENTATION_LETTERBOX);
        }
        else
        {
            blog("target selection: no renderer: %s", SDL_GetError());
        }
    }

    int result = -1;
    bool done = false;
    PadState pad;
    padInitializeDefault(&pad);
    int loops = 0;

    while (!done)
    {
        if (uiReady)
        {
            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                {
                    const SDL_GamepadButton button = static_cast<SDL_GamepadButton>(event.gbutton.button);
                    if (button == SDL_GAMEPAD_BUTTON_EAST)
                    {
                        result = selected;
                        done = true;
                    }
                    else if (button == SDL_GAMEPAD_BUTTON_SOUTH)
                    {
                        result = -1;
                        done = true;
                    }
                    else if (button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_LEFT)
                    {
                        selected = (selected + int(resolution.options.size()) - 1) % int(resolution.options.size());
                    }
                    else if (button == SDL_GAMEPAD_BUTTON_DPAD_DOWN || button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT)
                    {
                        selected = (selected + 1) % int(resolution.options.size());
                    }
                }
                else if (event.type == SDL_EVENT_KEY_DOWN)
                {
                    const SDL_Keycode key = event.key.key;
                    if (key == SDLK_RETURN)
                    {
                        result = selected;
                        done = true;
                    }
                    else if (key == SDLK_ESCAPE)
                    {
                        result = -1;
                        done = true;
                    }
                    else if (key == SDLK_UP || key == SDLK_LEFT)
                    {
                        selected = (selected + int(resolution.options.size()) - 1) % int(resolution.options.size());
                    }
                    else if (key == SDLK_DOWN || key == SDLK_RIGHT)
                    {
                        selected = (selected + 1) % int(resolution.options.size());
                    }
                }
                else if (event.type == SDL_EVENT_GAMEPAD_ADDED)
                {
                    openGamepad(pads, event.gdevice.which);
                }
                else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
                {
                    closeGamepad(pads, event.gdevice.which);
                }
                else if (event.type == SDL_EVENT_QUIT)
                {
                    result = -1;
                    done = true;
                }
            }
        }
        else
        {
            if (loops > 10)
            {
                padUpdate(&pad);
                const uint64_t down = padGetButtonsDown(&pad);
                if ((down & HidNpadButton_A) != 0)
                {
                    result = selected;
                    done = true;
                }
                else if ((down & HidNpadButton_B) != 0)
                {
                    result = -1;
                    done = true;
                }
                else if ((down & (HidNpadButton_Up | HidNpadButton_Left)) != 0)
                {
                    selected = (selected + int(resolution.options.size()) - 1) % int(resolution.options.size());
                }
                else if ((down & (HidNpadButton_Down | HidNpadButton_Right)) != 0)
                {
                    selected = (selected + 1) % int(resolution.options.size());
                }
            }
            svcSleepThread(50000000ull);
        }

        if (uiReady && !done)
        {
            SDL_SetRenderDrawColor(pRenderer, 10, 10, 13, 255);
            SDL_RenderClear(pRenderer);
            SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
            drawLine(pRenderer, Margin, Margin, 1.4f, "OpenYAMM content compatibility");

            SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
            float y = Margin + 34.0f;
            std::string buildVersionText = "unknown";
#if defined(OPENYAMM_SWITCH_VERSION)
            buildVersionText = OPENYAMM_SWITCH_VERSION;
#endif
            drawLine(pRenderer, Margin, y, 1.0f,
                     "Card: " + (resolution.installedRelease.empty() ? std::string("none") : resolution.installedRelease)
                         + "   Latest channel: " + resolution.channelRelease
                         + "   This build: " + buildVersionText);
            y += GlyphSize + 6.0f;
            const std::string note = "Latest channel content needs a newer NRO. Choose a compatible target:";
            for (const std::string &line : wrapText(note, 70))
            {
                drawLine(pRenderer, Margin, y, 1.0f, line);
                y += GlyphSize + 6.0f;
            }
            y += GlyphSize;

            for (size_t i = 0; i < resolution.options.size(); ++i)
            {
                const ContentTargetOption &option = resolution.options[i];
                const bool active = int(i) == selected;
                std::string row = (active ? "> " : "  ") + option.release;
                if (option.matchesBuild)
                {
                    row += "  (matches this build, recommended)";
                }
                else
                {
                    row += "  (older release)";
                }
                row += "  packs " + std::to_string(option.packCount) + "  " + amountText(option.downloadBytes);
                SDL_SetRenderDrawColor(pRenderer, active ? 214 : 200, active ? 178 : 196, active ? 106 : 184, 255);
                drawLine(pRenderer, Margin, y, 1.0f, row);
                y += GlyphSize + 8.0f;
            }

            SDL_SetRenderDrawColor(pRenderer, 170, 166, 158, 255);
            drawLine(pRenderer, Margin, float(ScreenHeight) - Margin - GlyphSize, 1.0f,
                     "A: download selected version   B: exit to hbmenu");
            SDL_RenderPresent(pRenderer);
        }

        ++loops;
        SDL_Delay(50);
    }

    if (uiReady)
    {
        closeGamepads(pads);
        SDL_DestroyRenderer(pRenderer);
        SDL_DestroyWindow(pWindow);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    }
    return result;
}
}

// Public: the update screen checks the channel on the main thread and used to start the socket service itself, so the
// download that followed started it a second time and died. It comes through the same gate now.
bool switchEnsureNetwork(std::string &error)
{
    return ensureNetworkServices(error);
}

// Public: whether this card asked for the preview world (hesper) as well. The content check must count the same packs
// the downloader would fetch, or it offers an update and then skips the packs it counted.
bool switchPreviewWorldsEnabled(const std::filesystem::path &assetRoot)
{
    return previewWorldsEnabled(assetRoot.parent_path());
}

// The state of the background content download. One instance, shared by the function that starts it, the one that
// reports its progress and the one that stops it: three separate statics would be three different downloads' worth of
// progress, and the game would watch a number that never moves.
DownloadState gContentUpdateState;

struct DownloadRequest
{
    std::filesystem::path assetRoot;
    DownloadState *pState = nullptr;
    bool includePreview = false;
    std::string manifestText;
};

// The card's index says which release its content is ("3.9"); the channel says which release it publishes
// ("3.10"). Those two numbers are the whole check. The manifest is fetched and verified the same way the bootstrap
// fetches it, because it is the same signed document - not a second source and not a second URL.
ContentUpdateCheck switchCheckForContentUpdate(const std::filesystem::path &assetRoot,
                                                 const std::string &buildUpstreamVersion)
{
    ContentUpdateCheck check;

    std::string indexError;
    const std::optional<Engine::AssetPackIndex> installed =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);

    if (!installed)
    {
        check.reason = "no usable index (" + indexError + ")";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    check.installedRelease = installed->release;
    blog("content check: installed release %s", installed->release.c_str());

    // The build's own upstream version is what the content has to be mountable by. A build that does not name one
    // (a development build) compares nothing: it takes what is there.
    if (buildUpstreamVersion.empty())
    {
        check.reason = "this build names no upstream version";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    const std::string manifestUrl = std::string(UpdateBaseUrl) + ManifestRelativePath;
    std::string manifestText;
    std::string signatureText;
    std::string error;

    if (!httpGetText(manifestUrl, manifestText, error) || !httpGetText(manifestUrl + ".sig", signatureText, error))
    {
        check.reason = "cannot reach the content server (" + error + ")";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    if (!Engine::verifyManifestSignature(manifestText, signatureText, Engine::releaseManifestPublicKeys(), error))
    {
        check.reason = "the content list did not verify (" + error + ")";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    const std::optional<Engine::ReleaseManifest> manifest = Engine::parseReleaseManifest(manifestText, error);

    if (!manifest)
    {
        check.reason = "the content list is unreadable (" + error + ")";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    check.channelRelease = manifest->release;
    blog("content check: channel release %s", manifest->release.c_str());

    // The channel is newer than this build: its content may need a newer build to mount it, so it is not offered.
    // This is the half that keeps a console on 3.10 from being told to take 3.11's content.
    const std::optional<int> againstBuild = Engine::compareReleaseVersions(manifest->release, buildUpstreamVersion);

    if (againstBuild && *againstBuild > 0)
    {
        check.reason = "the channel publishes " + manifest->release + ", newer than this build's " + buildUpstreamVersion;
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    // The channel is older than the card's content: a replayed manifest cannot downgrade the card. The same release
    // is not "nothing to do" any more: a card that took 3.10 without the preview world has the release but not its
    // packs, and only the pack count below can tell. Refusing on equality meant enabling the preview world later
    // never offered it again.
    const std::optional<int> againstInstalled = Engine::compareReleaseVersions(manifest->release, installed->release);

    if (!againstInstalled || *againstInstalled < 0)
    {
        check.reason = "the card's content is newer than the channel publishes";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    // The packs the channel publishes that the card does not have: not listed at all, or listed with another file.
    // The comparison is on the file and its digest, the same one the bootstrap downloads against. Only the worlds
    // this card asked for are counted: the downloader fetches exactly those, and counting hesper for a card that did
    // not ask for it offered an update that then installed nothing and reported success.
    const bool includePreview = previewWorldsEnabled(assetRoot.parent_path());

    for (const Engine::AssetPackRecord &pack : manifest->packs)
    {
        if (!pack.language.empty() || !wantsPackage(pack.package, includePreview))
        {
            continue;
        }

        const Engine::AssetPackRecord *pOld = findInstalledPack(installed ? &*installed : nullptr, pack.id);

        if (pOld == nullptr || pOld->file != pack.file || pOld->sha256 != pack.sha256)
        {
            ++check.packCount;
        }
    }

    if (check.packCount == 0)
    {
        check.reason = "the card's content is current";
        blog("content check: %s", check.reason.c_str());
        return check;
    }

    check.available = true;
    check.reason = "the channel publishes " + manifest->release + ", the card has " + installed->release;
    blog("content check: %s (%zu packs)", check.reason.c_str(), check.packCount);
    return check;
}

void runDownloadEntry(void *pArgument)
{
    auto *pRequest = static_cast<DownloadRequest *>(pArgument);
    runDownload(pRequest->assetRoot, pRequest->pState, pRequest->includePreview, pRequest->manifestText);
}

// The same downloader the first-start installer uses, without its window: the game shows the progress itself, in
// the update screen. runDownload reports through the state's atomics, so nothing in it needs a window of its own.
void switchUpdateContentInBackground(const std::filesystem::path &assetRoot, const bool includePreview)
{
    static Thread workerThread;
    static unsigned char workerStack[WorkerStackSize] __attribute__((aligned(0x1000)));
    // True from threadStart until the worker has been joined and closed.
    static bool workerLive = false;

    DownloadState &state = gContentUpdateState;

    // A download is already running: one worker owns the state, and a second threadCreate on the same Thread and
    // stack is what returned the kernel's 0xD401 ("invalid memory state") on the second click.
    if (workerLive && !state.finished.load())
    {
        blog("content update already running");
        return;
    }

    // The finished worker still holds its stack mapping. Closing it first is what lets the next threadCreate map
    // the same static stack again.
    if (workerLive)
    {
        threadWaitForExit(&workerThread);
        threadClose(&workerThread);
        workerLive = false;
        blog("previous content update worker closed");
    }

    // The request outlives the call: the worker thread reads it.
    static DownloadRequest request{assetRoot, &state, includePreview};
    request.assetRoot = assetRoot;
    request.pState = &state;
    request.includePreview = includePreview;
    request.manifestText.clear();

    state.doneBytes.store(0);
    state.totalBytes.store(0);
    state.donePacks.store(0);
    state.totalPacks.store(0);
    state.cancel.store(false);
    state.finished.store(false);
    state.failed.store(false);
    setMessage(state, "Checking the content server...");

    const Result threadResult =
        threadCreate(&workerThread, runDownloadEntry, &request, workerStack, sizeof(workerStack), 0x2C, -2);
    blog("threadCreate (background content update): %08x", threadResult);

    if (R_FAILED(threadResult))
    {
        fail(state, "The content download did not start.", "threadCreate failed");
        return;
    }

    const Result startResult = threadStart(&workerThread);
    blog("threadStart (background content update): %08x", startResult);

    if (R_FAILED(startResult))
    {
        threadClose(&workerThread);
        fail(state, "The content download did not start.", "threadStart failed");
        return;
    }

    workerLive = true;
}

// The progress of the background content download, for the game to show.
void switchContentUpdateProgress(ContentUpdateProgress &progress)
{
    DownloadState &state = gContentUpdateState;

    progress.doneBytes = state.doneBytes.load();
    progress.totalBytes = state.totalBytes.load();
    progress.donePacks = state.donePacks.load();
    progress.totalPacks = state.totalPacks.load();
    progress.finished = state.finished.load();
    progress.failed = state.failed.load();

    std::lock_guard<std::mutex> lock(state.messageMutex);
    progress.message = state.message;
    progress.detail = state.detail;
}

void switchCancelContentUpdate()
{
    gContentUpdateState.cancel.store(true);
}

bool switchBootstrapContent(const std::filesystem::path &assetRoot)
{
    openBootstrapLog(assetRoot.parent_path());
    blog("");
    blog("=== %s === asset root %s", BootstrapTag, assetRoot.string().c_str());

    const bool includePreview = previewWorldsEnabled(assetRoot.parent_path());
    blog("preview world (hesper): %s", includePreview ? "requested" : "not requested");

    // A card that can already start goes straight into the game. Waiting on a download
    // screen on every boot is a worse failure than a missing world: the player launched the
    // game, not an installer. Only a card that cannot start at all, or one where the player
    // asked for the rest (topup_content.on), waits here.
    const bool bootable = contentReady(assetRoot);
    const bool wantsTopUp = topUpRequested(assetRoot.parent_path());
    bool contentUpdateRequired = false;
    std::string selectedTargetRelease;
    std::string selectedTargetManifest;

#if defined(OPENYAMM_SWITCH_VERSION)
    {
        // When the channel is newer than this NRO, its content cannot be used to determine
        // compatibility. Resolve a retained historical content release whose release is no
        // newer than this build, and let the player pick the target before the menu starts.
        std::string networkError;
        if (ensureNetworkServices(networkError))
        {
            const ContentTargetResolution resolution =
                resolveContentTargets(assetRoot, OPENYAMM_SWITCH_VERSION);
            blog("content target resolve: installed=%s channel=%s default=%s options=%zu needsUpdate=%d blocked=%d reason=%s",
                 resolution.installedRelease.c_str(), resolution.channelRelease.c_str(),
                 resolution.defaultRelease.c_str(), resolution.options.size(),
                 resolution.needsUpdate ? 1 : 0, resolution.blocked ? 1 : 0, resolution.reason.c_str());
            if (!resolution.ok)
            {
                const bool matchesBuild = !resolution.installedRelease.empty()
                    && compareVersions(resolution.installedRelease, OPENYAMM_SWITCH_VERSION) == 0;
                if (bootable && matchesBuild)
                {
                    blog("content compatibility check unavailable; card already matches this build");
                }
                else
                {
                    blog("content compatibility check failed; refusing to start with mismatched content");
                    return false;
                }
            }
            else if (resolution.blocked)
            {
                blog("no compatible content release is available for this build; refusing to enter menu");
                return false;
            }
            else if (resolution.needsUpdate && !resolution.options.empty())
            {
                const int choice = chooseContentTarget(resolution);
                if (choice < 0)
                {
                    blog("content target selection cancelled by the player; returning to hbmenu");
                    return false;
                }
                const ContentTargetOption &option = resolution.options[size_t(choice)];
                selectedTargetRelease = option.release;
                selectedTargetManifest = option.manifestText;
                contentUpdateRequired = true;
                writeContentTargetMarker(assetRoot.parent_path(), OPENYAMM_SWITCH_VERSION, option.release);
                blog("content update target selected before game start: card %s, target %s, channel %s, packs %zu, bytes %llu",
                     resolution.installedRelease.c_str(), option.release.c_str(),
                     resolution.channelRelease.c_str(), option.packCount,
                     static_cast<unsigned long long>(option.downloadBytes));
            }
            else
            {
                selectedTargetRelease = resolution.defaultRelease;
                selectedTargetManifest = resolution.defaultManifest;
                blog("content target resolved without update: target %s", selectedTargetRelease.c_str());
            }
        }
        else
        {
            blog("content compatibility check skipped: %s", networkError.c_str());
            std::string indexError;
            const std::optional<Engine::AssetPackIndex> installed =
                Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);
            const bool matchesBuild = installed
                && compareVersions(installed->release, OPENYAMM_SWITCH_VERSION) == 0;
            if (!bootable || !matchesBuild)
            {
                blog("cannot verify content compatibility without network; refusing to start mismatched content");
                return false;
            }
        }
    }
#else
    blog("content update check skipped: this build names no upstream version");
#endif

    if (!contentUpdateRequired && contentCoversGames(assetRoot, includePreview))
    {
        blog("every wanted world is installed and compatible; nothing to do");
        return true;
    }

    if (bootable && !wantsTopUp && !contentUpdateRequired)
    {
        blog("the installed content starts; missing worlds stay uninstalled until %s exists",
             TopUpMarkerFile);
        return true;
    }

    if (bootable)
    {
        if (contentUpdateRequired)
        {
            blog("content update available; downloading the channel content before the menu");
        }
        else
        {
            blog("top-up requested by %s; offering the worlds that are missing", TopUpMarkerFile);
        }
    }
    else
    {
        blog("no playable content yet; this is a first install");
    }

    std::error_code directoryError;
    std::filesystem::create_directories(assetRoot, directoryError);

    if (directoryError)
    {
        blog("cannot create %s: %s", assetRoot.string().c_str(), directoryError.message().c_str());
        return false;
    }

    DownloadState state;
    DownloadRequest request{assetRoot, &state, includePreview};
    request.manifestText = selectedTargetManifest;

    // A raw libnx thread so the stack size is ours: newlib's default is too small
    // for curl's TLS handshake plus the manifest parse.
    static Thread workerThread;
    static unsigned char workerStack[WorkerStackSize] __attribute__((aligned(0x1000)));
    Result threadResult = threadCreate(&workerThread, runDownloadEntry, &request, workerStack,
                                       sizeof(workerStack), 0x2C, -2);
    blog("threadCreate: %08x", threadResult);

    if (R_FAILED(threadResult))
    {
        return bootable;
    }

    threadResult = threadStart(&workerThread);
    blog("threadStart: %08x", threadResult);

    if (R_FAILED(threadResult))
    {
        threadClose(&workerThread);
        return bootable;
    }

    GamepadSet pads;
    bool uiReady = SDL_InitSubSystem(SDL_INIT_VIDEO);
    SDL_Window *pWindow = nullptr;
    SDL_Renderer *pRenderer = nullptr;

    if (!uiReady)
    {
        blog("SDL_INIT_VIDEO failed: %s", SDL_GetError());
    }
    else
    {
        // The pad is only used to cancel; a failure here must not stop the download.
        // The subsystem alone is not enough: the pads have to be opened, or SDL
        // never converts their input into gamepad events.
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        {
            blog("SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
        }
        else
        {
            int count = 0;
            SDL_JoystickID *pIds = SDL_GetGamepads(&count);

            blog("%d gamepad(s) recognised", count);

            for (int i = 0; i < count; ++i)
            {
                openGamepad(pads, pIds[i]);
            }

            if (pIds != nullptr)
            {
                SDL_free(pIds);
            }
        }

        // SDL's Switch video driver refuses to create a window until its EGL is
        // loaded (SWITCH_CreateWindow checks _this->egl_data) and SDL only loads it
        // for SDL_WINDOW_OPENGL windows, which this one is not.
        if (!SDL_GL_LoadLibrary(nullptr))
        {
            blog("SDL_GL_LoadLibrary failed: %s", SDL_GetError());
        }

        pWindow = SDL_CreateWindow("OpenYAMM", ScreenWidth * 2, ScreenHeight * 2, 0);

        if (pWindow == nullptr)
        {
            blog("SDL_CreateWindow failed: %s", SDL_GetError());
        }
        else
        {
            pRenderer = SDL_CreateRenderer(pWindow, "opengles2");

            if (pRenderer == nullptr)
            {
                blog("the opengles2 renderer failed (%s); trying the default one", SDL_GetError());
                pRenderer = SDL_CreateRenderer(pWindow, nullptr);
            }
        }

        uiReady = (pRenderer != nullptr);

        if (!uiReady)
        {
            blog("no progress renderer available: %s", SDL_GetError());
        }
        else
        {
            const char *pRendererName = SDL_GetRendererName(pRenderer);
            SDL_SetRenderLogicalPresentation(pRenderer, ScreenWidth, ScreenHeight,
                                             SDL_LOGICAL_PRESENTATION_LETTERBOX);
            blog("progress window ready (%s)", pRendererName != nullptr ? pRendererName : "?");
        }
    }

    // Without a window the content still has to arrive, so keep downloading headless.
    uint64_t finishedAt = 0;
    uint64_t loopCount = 0;

    // Do not rely on SDL's event stream alone: poll libnx directly as well, so a
    // cancel works even if the gamepad subsystem delivered nothing at all.
    PadState pad;
    padInitializeDefault(&pad);

    while (true)
    {
        if (uiReady)
        {
            SDL_Event event;

            while (SDL_PollEvent(&event))
            {
                // SDL's Switch driver maps the face buttons by position, so the
                // physical B (bottom) arrives as the logical SOUTH; EAST is the
                // physical A. B cancels, nothing else does.
                if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN
                    && event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH)
                {
                    blog("cancel requested by the player (B)");
                    state.cancel.store(true);
                }
                else if (event.type == SDL_EVENT_GAMEPAD_ADDED)
                {
                    openGamepad(pads, event.gdevice.which);
                }
                else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
                {
                    closeGamepad(pads, event.gdevice.which);
                }
                else if (event.type == SDL_EVENT_QUIT
                         || (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE))
                {
                    blog("cancel requested by the player");
                    state.cancel.store(true);
                }
            }
        }

        // libnx fallback, and also covers the headless case (no window, no events).
        // The first second is ignored so a button held during launch cannot cancel.
        if (loopCount > 20)
        {
            padUpdate(&pad);

            if ((padGetButtonsDown(&pad) & HidNpadButton_B) != 0)
            {
                blog("cancel requested by the player (B, libnx)");
                state.cancel.store(true);
            }
        }

        const bool finished = state.finished.load();

        if (finished && !state.failed.load())
        {
            break;
        }

        // Even with no window there is a record: bootstrap.log grows every five
        // seconds (a UI frame is 50 ms, a headless poll 200 ms).
        const uint64_t logEvery = uiReady ? 100u : 25u;

        if (state.totalBytes.load() > 0 && loopCount % logEvery == 0)
        {
            blog("progress %s / %s, pack %d / %d", amountText(state.doneBytes.load()).c_str(),
                 amountText(state.totalBytes.load()).c_str(), state.donePacks.load(), state.totalPacks.load());
        }

        ++loopCount;

        if (!uiReady)
        {
            if (finished)
            {
                break;
            }

            svcSleepThread(200000000ull);
            continue;
        }

        if (finished && finishedAt == 0)
        {
            finishedAt = SDL_GetTicks();
        }

        std::string message;
        std::string detail;
        {
            std::lock_guard<std::mutex> lock(state.messageMutex);
            message = state.message;
            detail = state.detail;
        }

        SDL_SetRenderDrawColor(pRenderer, 10, 10, 13, 255);
        SDL_RenderClear(pRenderer);
        SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
        drawLine(pRenderer, Margin, Margin, 2.0f, "OpenYAMM content setup");

        SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
        float y = Margin + 40.0f;

        for (const std::string &line : wrapText(message, 70))
        {
            drawLine(pRenderer, Margin, y, 1.0f, line);
            y += GlyphSize + 6.0f;
        }

        y += GlyphSize;

        if (!detail.empty())
        {
            SDL_SetRenderDrawColor(pRenderer, 170, 166, 158, 255);

            for (const std::string &line : wrapText(detail, 70))
            {
                drawLine(pRenderer, Margin, y, 1.0f, line);
                y += GlyphSize + 6.0f;
            }
        }

        const uint64_t total = state.totalBytes.load();
        const uint64_t done = state.doneBytes.load();

        if (total > 0)
        {
            const SDL_FRect frame = {Margin, 200.0f, float(ScreenWidth) - 2.0f * Margin, 18.0f};
            const float fraction = float(double(done) / double(total));
            const SDL_FRect bar = {frame.x + 2.0f, frame.y + 2.0f, (frame.w - 4.0f) * fraction, frame.h - 4.0f};
            SDL_SetRenderDrawColor(pRenderer, 120, 98, 58, 255);
            SDL_RenderRect(pRenderer, &frame);
            SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
            SDL_RenderFillRect(pRenderer, &bar);

            SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
            drawLine(pRenderer, Margin, 228.0f, 1.0f,
                     amountText(done) + " of " + amountText(total) + "   -   pack "
                         + std::to_string(state.donePacks.load()) + " / " + std::to_string(state.totalPacks.load()));
        }

        SDL_SetRenderDrawColor(pRenderer, 170, 166, 158, 255);
        drawLine(pRenderer, Margin, float(ScreenHeight) - Margin - GlyphSize, 1.0f,
                 state.failed.load() ? "Press B to close" : "Keep the console on. Press B to cancel.");

        SDL_RenderPresent(pRenderer);

        if (finishedAt != 0 && SDL_GetTicks() - finishedAt > 20000)
        {
            break;
        }

        SDL_Delay(50);
    }

    state.cancel.store(true);

    // The window closes before the worker is necessarily done (a pack can be mid-write).
    // Every step is logged: "pressed B and it died" needs a breadcrumb to tell a stalled
    // join from a teardown that pulled the ground out from under the renderer.
    blog("cancelling: waiting for the download thread");
    for (int tenths = 0; tenths < 300 && !state.finished.load(); ++tenths)
    {
        svcSleepThread(100000000ull);
    }
    blog("download thread finished=%d; joining", state.finished.load() ? 1 : 0);

    threadWaitForExit(&workerThread);
    blog("joined; closing the thread");
    threadClose(&workerThread);
    blog("thread closed");

    if (uiReady)
    {
        blog("closing gamepads");
        closeGamepads(pads);

        blog("destroying the progress window");
        SDL_DestroyRenderer(pRenderer);
        SDL_DestroyWindow(pWindow);
        blog("quitting the video and gamepad subsystems");
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        blog("subsystems quit");
    }

    blog("cleaning up curl");
    curl_global_cleanup();
    blog("curl cleaned up");

    {
        std::lock_guard<std::mutex> lock(state.messageMutex);

        if (!state.message.empty() && state.failed.load())
        {
            blog("last message: %s (%s)", state.message.c_str(), state.detail.c_str());
        }
    }

    const bool ready = !state.failed.load() && contentReady(assetRoot);
    blog("bootstrap finished: ready=%d failed=%d cancelled=%d", ready ? 1 : 0, state.failed.load() ? 1 : 0,
         state.cancel.load() ? 1 : 0);

    // A cancelled or failed top-up must not take a card that already plays away from the
    // player: the index was left untouched, so the installed continents still mount. When
    // the card's content is older than the build (a required release update), the old
    // content is not safe to start with this build, so refuse to enter the game instead
    // of crashing later on a missing UI action.
    if (!ready && bootable && !contentUpdateRequired)
    {
        blog("starting with the content that was already installed");
        return true;
    }

    return ready;
}
}
