#include "game/app/SwitchLanguageContent.h"

#if defined(OPENYAMM_SWITCH)

#include <switch.h>

#include <curl/curl.h>
#include <SDL3/SDL.h>

#include "engine/AssetPackIndex.h"
#include "engine/FileReplace.h"
#include "engine/update/ReleaseManifest.h"
#include "engine/update/Sha256.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// A language picked in Settings long after the console's content was installed has packs nobody fetches: the
// first-start bootstrap only runs when the content itself is missing, and the game has no updater here. The result is
// the state this file exists for - the translation is in the shipped language pack, the font that can draw it is not,
// and every character comes out as "?".
//
// So the same signed channel the bootstrap reads is checked before the game starts, for the chosen language only:
// its fonts (and its icons, when the release has them) download into the installed store, and their records are
// appended to assets/index.json, which is what the asset file system mounts by language.
//
// TLS verification is off for the same reason as in the bootstrap - libnx's ssl service cannot be handed a CA bundle
// here - but the manifest is checked against the Ed25519 key compiled into the game, and every pack against the
// SHA-256 that manifest lists, so a pack that is not the published one is never installed.

namespace OpenYAMM::Game
{
namespace
{
constexpr const char *UpdateBaseUrl = "https://jasicek.net/openyamm/updates/";
constexpr const char *ManifestRelativePath = "channels/stable/android-arm64.json";
constexpr const char *ManifestPlatform = "android-arm64";
constexpr const char *StoreDirectoryName = "packs";

// Bumped whenever this file changes, so a log can be matched to an NRO build.
constexpr const char *LanguageTag = "language-2026-12-04-b";

// The progress window is the bootstrap's, down to the size: SDL's Switch driver presents a 1280x720 surface and the
// text renderer works in whole pixels of it.
constexpr int ScreenWidth = 640;
constexpr int ScreenHeight = 360;
constexpr float Margin = 24.0f;
constexpr float GlyphSize = float(SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE);

// A raw libnx thread, so the stack size is ours: newlib's default is far too small for curl's TLS handshake plus the
// manifest parse, and the overflow is silent.
constexpr size_t WorkerStackSize = 512 * 1024;

constexpr int MaxGamepads = 4;

std::mutex gLogMutex;
std::FILE *gLog = nullptr;

void openLog(const std::filesystem::path &userDataRoot)
{
    std::lock_guard<std::mutex> lock(gLogMutex);

    if (gLog != nullptr)
    {
        return;
    }

    std::error_code error;
    std::filesystem::create_directories(userDataRoot, error);
    gLog = std::fopen((userDataRoot / "language.log").string().c_str(), "a");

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

struct DownloadState
{
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> failed{false};
    std::atomic<uint64_t> doneBytes{0};
    std::atomic<uint64_t> totalBytes{0};
    std::atomic<int> donePacks{0};
    std::atomic<int> totalPacks{0};
    std::mutex messageMutex;
    std::string message;
    std::string detail;
};

void setMessage(DownloadState &state, std::string message, std::string detail = {})
{
    std::lock_guard<std::mutex> lock(state.messageMutex);
    state.message = std::move(message);
    state.detail = std::move(detail);
}

void fail(DownloadState &state, std::string message, std::string detail = {})
{
    setMessage(state, std::move(message), std::move(detail));
    state.failed.store(true);
    state.finished.store(true);
}

std::string amountText(uint64_t bytes)
{
    char buffer[32];

    if (bytes >= 1024ull * 1024ull)
    {
        std::snprintf(buffer, sizeof(buffer), "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    }
    else
    {
        std::snprintf(buffer, sizeof(buffer), "%.0f KB", double(bytes) / 1024.0);
    }

    return buffer;
}

// ---------------------------------------------------------------- the language in settings.ini

std::string trimmed(const std::string &text)
{
    const size_t begin = text.find_first_not_of(" \t\r\n");

    if (begin == std::string::npos)
    {
        return {};
    }

    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

// settings.ini is written by the game with one [gameplay] section; the key is looked for there, and anywhere else as
// a fallback so a hand-edited file still counts.
std::string readLanguageFromSettings(const std::filesystem::path &settingsPath)
{
    std::ifstream input(settingsPath);

    if (!input)
    {
        return {};
    }

    std::string section;
    std::string fallback;
    std::string line;

    while (std::getline(input, line))
    {
        const std::string text = trimmed(line);

        if (text.empty() || text[0] == ';' || text[0] == '#')
        {
            continue;
        }

        if (text.front() == '[' && text.back() == ']')
        {
            section = trimmed(text.substr(1, text.size() - 2));
            continue;
        }

        const size_t separator = text.find('=');

        if (separator == std::string::npos)
        {
            continue;
        }

        if (trimmed(text.substr(0, separator)) != "language")
        {
            continue;
        }

        const std::string value = trimmed(text.substr(separator + 1));

        if (section == "gameplay")
        {
            return value;
        }

        if (fallback.empty())
        {
            fallback = value;
        }
    }

    return fallback;
}

// ---------------------------------------------------------------- HTTP

size_t writeToMemory(char *pData, size_t elementSize, size_t elementCount, void *pUserData)
{
    const size_t bytes = elementSize * elementCount;
    static_cast<std::string *>(pUserData)->append(pData, bytes);
    return bytes;
}

size_t writeToFile(char *pData, size_t elementSize, size_t elementCount, void *pUserData)
{
    auto *pSink = static_cast<std::pair<std::FILE *, DownloadState *> *>(pUserData);
    const size_t bytes = elementSize * elementCount;

    if (pSink->second->cancel.load())
    {
        return 0;
    }

    if (std::fwrite(pData, 1, bytes, pSink->first) != bytes)
    {
        return 0;
    }

    pSink->second->doneBytes.fetch_add(bytes);
    return bytes;
}

int cancelWhenAsked(void *pUserData, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<DownloadState *>(pUserData)->cancel.load() ? 1 : 0;
}

void configureCommon(CURL *pCurl)
{
    curl_easy_setopt(pCurl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(pCurl, CURLOPT_MAXREDIRS, 5L);
    // The start waits for this: a console that is offline must not sit on a black screen.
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
        error = "curl_easy_init failed";
        return false;
    }

    configureCommon(pCurl);
    curl_easy_setopt(pCurl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, writeToMemory);
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &text);

    long status = 0;
    const CURLcode result = curl_easy_perform(pCurl);
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(pCurl);

    if (result != CURLE_OK)
    {
        error = std::string(curl_easy_strerror(result)) + " for " + url;
        return false;
    }

    if (status != 200)
    {
        error = "HTTP " + std::to_string(status) + " for " + url;
        return false;
    }

    return true;
}

// Downloads to pPath, continuing a partial file the previous attempt left behind.
bool httpGetFile(const std::string &url, const std::filesystem::path &path, uint64_t offset, DownloadState &state,
                 std::string &error)
{
    std::FILE *pFile = std::fopen(path.string().c_str(), offset > 0 ? "ab" : "wb");

    if (pFile == nullptr)
    {
        error = "cannot open " + path.string();
        return false;
    }

    std::pair<std::FILE *, DownloadState *> sink{pFile, &state};
    CURL *pCurl = curl_easy_init();

    if (pCurl == nullptr)
    {
        std::fclose(pFile);
        error = "curl_easy_init failed";
        return false;
    }

    configureCommon(pCurl);
    curl_easy_setopt(pCurl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, writeToFile);
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(pCurl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(pCurl, CURLOPT_XFERINFOFUNCTION, cancelWhenAsked);
    curl_easy_setopt(pCurl, CURLOPT_XFERINFODATA, &state);

    if (offset > 0)
    {
        curl_easy_setopt(pCurl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
    }

    long status = 0;
    const CURLcode result = curl_easy_perform(pCurl);
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(pCurl);

    const bool written = std::fflush(pFile) == 0;
    std::fclose(pFile);

    if (result != CURLE_OK)
    {
        error = std::string(curl_easy_strerror(result)) + " for " + url;
        return false;
    }

    if (!written)
    {
        error = "cannot write " + path.string();
        return false;
    }

    // 200 is the whole file, 206 the rest of a resumed one.
    if (status != 200 && status != 206)
    {
        error = "HTTP " + std::to_string(status) + " for " + url;
        return false;
    }

    return true;
}

// ---------------------------------------------------------------- index

std::string escapeJson(const std::string &text)
{
    std::string result;
    result.reserve(text.size());

    for (const char character : text)
    {
        switch (character)
        {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default: result += character; break;
        }
    }

    return result;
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

// The installed index with the language's records added (or replaced by the release's, when its file changed). The
// installed packs are kept exactly as they are: the release on the server can be newer than the content on the card,
// and rewriting the index from that manifest would drop every pack the card already has.
std::string buildMergedIndexJson(const Engine::AssetPackIndex &installed,
                                 const std::vector<Engine::AssetPackRecord> &languagePacks)
{
    std::vector<Engine::AssetPackRecord> packs = installed.packs;

    for (const Engine::AssetPackRecord &pack : languagePacks)
    {
        const auto same = std::find_if(packs.begin(), packs.end(),
            [&pack](const Engine::AssetPackRecord &existing)
            {
                return existing.id == pack.id || existing.file == pack.file;
            });

        if (same == packs.end())
        {
            packs.push_back(pack);
        }
        else
        {
            *same = pack;
        }
    }

    // index.json lists the release's packs first and the languages' optional packs apart, and the loader reads both.
    std::string text;
    text += "{\n";
    text += " \"schema\": 1,\n";
    text += " \"release\": \"" + escapeJson(installed.release) + "\",\n";
    text += " \"build\": \"" + escapeJson(installed.build) + "\",\n";
    text += " \"profile\": \"" + escapeJson(installed.profile) + "\",\n";
    text += " \"content_format\": " + std::to_string(installed.contentFormat) + ",\n";
    text += " \"store\": \"" + escapeJson(installed.store) + "\",\n";

    const auto appendList = [&packs, &text](const char *pName, bool languages)
    {
        text += std::string(" \"") + pName + "\": [\n";

        bool first = true;

        for (const Engine::AssetPackRecord &pack : packs)
        {
            if ((!pack.language.empty()) != languages)
            {
                continue;
            }

            if (!first)
            {
                text += ",\n";
            }

            appendPackJson(text, pack);
            first = false;
        }

        text += "\n ]";
    };

    appendList("packs", false);
    text += ",\n";
    appendList("language_packs", true);
    text += "\n}\n";
    return text;
}

bool writeIndex(const OpenYAMM::Engine::AssetPackIndex &installed, const std::filesystem::path &assetRoot,
                const std::vector<Engine::AssetPackRecord> &languagePacks, std::string &error)
{
    const std::string text = buildMergedIndexJson(installed, languagePacks);
    const std::filesystem::path temporary = assetRoot / "index.json.tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(text.data(), std::streamsize(text.size()));
        output.flush();

        if (!output)
        {
            error = "cannot write " + temporary.string();
            return false;
        }
    }

    std::error_code fileError;
    // replaceFile, not remove-then-rename: FatFs refuses a rename onto an existing name, and a rename that fails
    // after the remove leaves no index at all, which reads as "no usable index" on the next start. The helper falls
    // back to copying the bytes, which FatFs does honour.
    if (!Engine::replaceFile(temporary, assetRoot / Engine::AssetPackIndexFileName, fileError))
    {
        error = "cannot replace the index: " + fileError.message();
        return false;
    }

    return true;
}

// ---------------------------------------------------------------- the install

bool downloadPack(const std::string &url, const std::filesystem::path &target,
                  const Engine::AssetPackRecord &pack, DownloadState &state, std::string &error)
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

        const uint64_t doneBefore = state.doneBytes.load();

        if (!httpGetFile(url, part, offset, state, error))
        {
            state.doneBytes.store(doneBefore);

            if (state.cancel.load())
            {
                return false;
            }

            std::filesystem::remove(part, fileError);
            continue;
        }

        const uintmax_t size = std::filesystem::file_size(part, fileError);

        if (fileError || size != pack.size)
        {
            state.doneBytes.store(doneBefore);
            std::filesystem::remove(part, fileError);
            error = "the pack " + pack.file + " has the wrong size";
            continue;
        }

        const std::optional<std::string> digest = Engine::sha256File(part);

        if (!digest || *digest != pack.sha256)
        {
            state.doneBytes.store(doneBefore);
            std::filesystem::remove(part, fileError);
            error = "the pack " + pack.file + " failed its checksum";
            continue;
        }

        // replaceFile, not remove-then-rename: FatFs refuses a rename onto a name that already exists, and after the
        // remove there is nothing left to fall back on. Failing here threw away a pack that had downloaded and passed
        // its checksum, so every start fetched the fonts again and no Chinese character could be drawn. The remove
        // that used to stand here made that failure certain: it deleted the installed pack before the move was tried.
        std::error_code moveError;

        if (!Engine::replaceFile(part, target, moveError))
        {
            error = "cannot move " + pack.file + " into place: " + moveError.message();
            return false;
        }

        return true;
    }

    return false;
}

// What the release says this language needs, and how much of it is not on the card. The installed index cannot answer
// that by itself: a language whose packs never arrived has no record in it at all, and a sum over records then reads as
// "nothing missing". That is how a Chinese interface kept its text and lost its font, start after start, without one
// byte ever being fetched.
bool fetchLanguagePacks(const std::string &languageId, const std::filesystem::path &storeRoot,
                        std::vector<Engine::AssetPackRecord> &wanted, uint64_t &missingBytes, std::string &error)
{
    if (const Result socketResult = socketInitializeDefault(); R_FAILED(socketResult))
    {
        error = "socketInitializeDefault";
        return false;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    {
        error = "curl_global_init failed";
        return false;
    }

    const std::string manifestUrl = std::string(UpdateBaseUrl) + ManifestRelativePath;
    std::string manifestText;
    std::string signatureText;

    if (!httpGetText(manifestUrl, manifestText, error) || !httpGetText(manifestUrl + ".sig", signatureText, error))
    {
        return false;
    }

    if (!Engine::verifyManifestSignature(manifestText, signatureText, Engine::releaseManifestPublicKeys(), error))
    {
        return false;
    }

    const std::optional<Engine::ReleaseManifest> manifest = Engine::parseReleaseManifest(manifestText, error);

    if (!manifest || manifest->platform != ManifestPlatform)
    {
        error = "unexpected manifest: " + (manifest ? manifest->platform : error);
        return false;
    }

    for (const Engine::AssetPackRecord &pack : manifest->packs)
    {
        if (pack.language != languageId)
        {
            continue;
        }

        wanted.push_back(pack);

        std::error_code sizeError;
        const uintmax_t size = std::filesystem::file_size(storeRoot / pack.file, sizeError);

        if (sizeError || size != pack.size)
        {
            missingBytes += pack.size;
        }
    }

    return true;
}

void runDownload(const std::filesystem::path &assetRoot, const std::string &languageId, DownloadState &state)
{
    std::string error;
    blog("start for language '%s'", languageId.c_str());

    if (const Result socketResult = socketInitializeDefault(); R_FAILED(socketResult))
    {
        blog("socketInitializeDefault: %08x", socketResult);
        fail(state, "The console network services did not start.", "socketInitializeDefault failed");
        return;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    {
        blog("curl_global_init failed");
        fail(state, "The downloader did not start.", "curl_global_init failed");
        return;
    }

    blog("curl %s", curl_version());

    const std::string manifestUrl = std::string(UpdateBaseUrl) + ManifestRelativePath;
    std::string manifestText;
    std::string signatureText;

    setMessage(state, "Looking for the language packs");

    if (!httpGetText(manifestUrl, manifestText, error) || !httpGetText(manifestUrl + ".sig", signatureText, error))
    {
        blog("manifest download failed: %s", error.c_str());
        fail(state, "Cannot reach the content server. Connect the console to the internet and start again.", error);
        return;
    }

    if (!Engine::verifyManifestSignature(manifestText, signatureText, Engine::releaseManifestPublicKeys(), error))
    {
        blog("manifest signature rejected: %s", error.c_str());
        fail(state, "The content list did not verify; the download was stopped.", error);
        return;
    }

    const std::optional<Engine::ReleaseManifest> manifest = Engine::parseReleaseManifest(manifestText, error);

    if (!manifest || manifest->platform != ManifestPlatform)
    {
        blog("unexpected manifest: %s", manifest ? manifest->platform.c_str() : error.c_str());
        fail(state, "The content server sent an unexpected release.");
        return;
    }

    if (manifest->packUrls.size() != manifest->packs.size())
    {
        fail(state, "The content list is malformed; the download was stopped.", "pack url count mismatch");
        return;
    }

    blog("manifest release %s, %zu packs", manifest->release.c_str(), manifest->packs.size());

    // Only this language's packs, and only the ones the installed index does not already have.
    std::string indexError;
    const std::optional<Engine::AssetPackIndex> installed =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);

    if (!installed)
    {
        blog("no usable index: %s", indexError.c_str());
        fail(state, "The installed content could not be read.", indexError);
        return;
    }

    std::vector<Engine::AssetPackRecord> wanted;
    std::vector<std::string> wantedUrls;

    for (size_t index = 0; index < manifest->packs.size(); ++index)
    {
        const Engine::AssetPackRecord &pack = manifest->packs[index];

        if (pack.language != languageId)
        {
            continue;
        }

        wanted.push_back(pack);
        wantedUrls.push_back(std::string(UpdateBaseUrl) + manifest->packUrls[index]);
    }

    if (wanted.empty())
    {
        blog("release %s has no packs for '%s'", manifest->release.c_str(), languageId.c_str());
        fail(state, "This release has no language pack for the language in Settings.");
        return;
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

    for (size_t index = 0; index < wanted.size(); ++index)
    {
        const Engine::AssetPackRecord &pack = wanted[index];
        const uintmax_t size = std::filesystem::file_size(storeRoot / pack.file, fileError);

        if (!fileError && size == pack.size)
        {
            continue;
        }

        const std::filesystem::path part = storeRoot / (pack.file + ".part");
        const uintmax_t partSize = std::filesystem::file_size(part, fileError);
        uint64_t offset = 0;

        if (!fileError && partSize <= pack.size)
        {
            offset = partSize;
        }

        jobs.push_back(Job{index, offset});
        totalBytes += pack.size - offset;
    }

    state.totalBytes.store(totalBytes);
    state.totalPacks.store(int(jobs.size()));
    state.donePacks.store(0);
    blog("%zu of %zu packs to download, %llu bytes", jobs.size(), wanted.size(),
         static_cast<unsigned long long>(totalBytes));

    for (size_t position = 0; position < jobs.size(); ++position)
    {
        if (state.cancel.load())
        {
            state.finished.store(true);
            return;
        }

        const Job &job = jobs[position];
        const Engine::AssetPackRecord &pack = wanted[job.packIndex];

        setMessage(state, "Downloading the " + languageId + " language pack",
                   "Pack " + std::to_string(position + 1) + " of " + std::to_string(jobs.size()) + ": " + pack.package);

        if (!downloadPack(wantedUrls[job.packIndex], storeRoot / pack.file, pack, state, error))
        {
            if (state.cancel.load())
            {
                blog("cancelled");
                state.finished.store(true);
                return;
            }

            blog("pack %s failed: %s", pack.file.c_str(), error.c_str());
            fail(state, "The download stopped. Finished packs are kept; start the game again to continue.", error);
            return;
        }

        state.donePacks.fetch_add(1);
        blog("pack %zu/%zu done: %s", position + 1, jobs.size(), pack.file.c_str());
    }

    setMessage(state, "Finishing the installation");

    // Every pack of the language goes into the index, not just the ones downloaded now: an index may list a pack
    // whose file was there already from an earlier run.
    std::string writeError;

    if (!writeIndex(*installed, assetRoot, wanted, writeError))
    {
        blog("index write failed: %s", writeError.c_str());
        fail(state, "Cannot write the content index to the SD card.", writeError);
        return;
    }

    blog("language packs installed for '%s'", languageId.c_str());
    state.finished.store(true);
}

void runDownloadEntry(void *pArgument)
{
    auto *pRequest = static_cast<std::pair<std::filesystem::path, std::pair<std::string, DownloadState *>> *>(pArgument);
    runDownload(pRequest->first, pRequest->second.first, *pRequest->second.second);
}

// ---------------------------------------------------------------- the window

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
} // namespace

std::string switchConfiguredLanguage(const std::filesystem::path &userDataRoot)
{
    const std::string language = readLanguageFromSettings(userDataRoot / "settings.ini");
    return language.empty() ? std::string("en") : language;
}

bool switchEnsureLanguageContent(const std::filesystem::path &assetRoot, const std::string &languageId)
{
    openLog(assetRoot.parent_path());
    blog("");
    blog("=== %s === language '%s'", LanguageTag, languageId.c_str());

    // English is the game's own text and the shipped font draws it; nothing to fetch.
    if (languageId.empty() || languageId == "en")
    {
        blog("english needs no packs");
        return true;
    }

    std::string indexError;
    std::optional<Engine::AssetPackIndex> installed =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);

    if (!installed)
    {
        blog("no usable index (%s); the content bootstrap handles this", indexError.c_str());
        return false;
    }

    const auto indexedPacks = [&installed, &languageId]()
    {
        size_t count = 0;

        for (const Engine::AssetPackRecord &pack : installed->packs)
        {
            if (pack.language == languageId)
            {
                ++count;
            }
        }

        return count;
    };

    std::vector<Engine::AssetPackRecord> releasePacks;
    uint64_t missing = 0;
    std::string probeError;

    // Already recorded and already on the card: nothing to ask the channel. This is the normal start of a console that
    // picked a language once, and it keeps a start offline as fast as one online.
    if (indexedPacks() > 0
        && Engine::missingLanguagePackBytes(*installed, assetRoot / installed->store, languageId) == 0)
    {
        blog("language packs already installed");
        return true;
    }

    if (!fetchLanguagePacks(languageId, assetRoot / installed->store, releasePacks, missing, probeError))
    {
        // Offline, or the channel is down: play with what the card has. A language that was never installed stays
        // missing on purpose, so the game falls back to English rather than drawing text it has no font for.
        const bool installedAlready = indexedPacks() > 0;
        blog("manifest unavailable (%s); %s", probeError.c_str(),
             installedAlready ? "the installed packs are used" : "nothing is installed for this language");
        return installedAlready;
    }

    if (releasePacks.empty())
    {
        // German, French and Spanish are drawn with the shipped fonts. A language with no packs of its own is not a
        // language with missing packs.
        blog("release has no separate packs for '%s'", languageId.c_str());
        return true;
    }

    if (missing == 0)
    {
        if (indexedPacks() == 0)
        {
            // The files are already on the card from an attempt that never wrote the index; record them so the game
            // mounts them.
            std::string writeError;

            if (!writeIndex(*installed, assetRoot, releasePacks, writeError))
            {
                blog("index write failed: %s", writeError.c_str());
                return false;
            }

            blog("language packs adopted into the index");
        }
        else
        {
            blog("language packs already installed");
        }

        return true;
    }

    blog("%llu bytes missing for '%s'", static_cast<unsigned long long>(missing), languageId.c_str());

    DownloadState state;
    std::pair<std::string, DownloadState *> request{languageId, &state};
    std::pair<std::filesystem::path, std::pair<std::string, DownloadState *>> job{assetRoot, request};

    static Thread workerThread;
    static unsigned char workerStack[WorkerStackSize] __attribute__((aligned(0x1000)));
    Result threadResult = threadCreate(&workerThread, runDownloadEntry, &job, workerStack, sizeof(workerStack), 0x2C, -2);
    blog("threadCreate: %08x", threadResult);

    if (R_FAILED(threadResult))
    {
        return false;
    }

    threadResult = threadStart(&workerThread);
    blog("threadStart: %08x", threadResult);

    if (R_FAILED(threadResult))
    {
        threadClose(&workerThread);
        return false;
    }

    const bool uiReady = SDL_InitSubSystem(SDL_INIT_VIDEO);
    SDL_Window *pWindow = nullptr;
    SDL_Renderer *pRenderer = nullptr;

    if (!uiReady)
    {
        blog("SDL_INIT_VIDEO failed: %s", SDL_GetError());
    }
    else
    {
        // SDL's Switch video driver refuses a window until its EGL is loaded, and it only loads it for a window
        // asked for with SDL_WINDOW_OPENGL.
        SDL_GL_LoadLibrary(nullptr);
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
                pRenderer = SDL_CreateRenderer(pWindow, nullptr);
            }
        }

        if (pRenderer == nullptr)
        {
            blog("no progress renderer available: %s", SDL_GetError());
        }
        else
        {
            SDL_SetRenderLogicalPresentation(pRenderer, ScreenWidth, ScreenHeight, SDL_LOGICAL_PRESENTATION_LETTERBOX);
        }
    }

    const bool drawing = pRenderer != nullptr;
    PadState pad;
    padInitializeDefault(&pad);

    uint64_t finishedAt = 0;
    uint64_t loopCount = 0;

    while (true)
    {
        if (drawing)
        {
            SDL_Event event;

            while (SDL_PollEvent(&event))
            {
                // SDL's Switch driver maps the face buttons by position: the physical B arrives as SOUTH.
                if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH)
                {
                    blog("cancel requested by the player");
                    state.cancel.store(true);
                }
                else if (event.type == SDL_EVENT_QUIT
                         || (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE))
                {
                    state.cancel.store(true);
                }
            }
        }

        // The first second is ignored so a button held during launch cannot cancel.
        if (loopCount > 20)
        {
            padUpdate(&pad);

            if ((padGetButtonsDown(&pad) & HidNpadButton_B) != 0)
            {
                blog("cancel requested by the player (libnx)");
                state.cancel.store(true);
            }
        }

        const bool finished = state.finished.load();

        if (!drawing)
        {
            if (finished)
            {
                break;
            }

            svcSleepThread(200000000ull);
            ++loopCount;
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
        drawLine(pRenderer, Margin, Margin, 2.0f, "OpenYAMM language pack");

        SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
        float y = Margin + 44.0f;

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
            const SDL_FRect frame = {Margin, 210.0f, float(ScreenWidth) - 2.0f * Margin, 18.0f};
            const float fraction = std::clamp(float(double(done) / double(total)), 0.0f, 1.0f);
            const SDL_FRect bar = {frame.x + 2.0f, frame.y + 2.0f, (frame.w - 4.0f) * fraction, frame.h - 4.0f};
            SDL_SetRenderDrawColor(pRenderer, 120, 98, 58, 255);
            SDL_RenderRect(pRenderer, &frame);
            SDL_SetRenderDrawColor(pRenderer, 214, 178, 106, 255);
            SDL_RenderFillRect(pRenderer, &bar);

            SDL_SetRenderDrawColor(pRenderer, 232, 226, 210, 255);
            drawLine(pRenderer, Margin, 238.0f, 1.0f, amountText(done) + " of " + amountText(total) + "   -   pack "
                + std::to_string(state.donePacks.load()) + " / " + std::to_string(state.totalPacks.load()));
        }

        SDL_SetRenderDrawColor(pRenderer, 170, 166, 158, 255);
        drawLine(pRenderer, Margin, float(ScreenHeight) - Margin - GlyphSize, 1.0f,
                 state.failed.load() ? "Press B to close" : "Keep the console on. Press B to cancel.");

        SDL_RenderPresent(pRenderer);

        // A finished download stays up briefly: the message says whether it worked.
        if (finishedAt != 0 && SDL_GetTicks() - finishedAt > 3000)
        {
            break;
        }

        SDL_Delay(50);
        ++loopCount;
    }

    state.cancel.store(true);
    threadWaitForExit(&workerThread);
    threadClose(&workerThread);

    if (drawing)
    {
        SDL_DestroyRenderer(pRenderer);
        SDL_DestroyWindow(pWindow);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    else if (uiReady)
    {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }

    curl_global_cleanup();

    std::string lastMessage;
    std::string lastDetail;
    {
        std::lock_guard<std::mutex> lock(state.messageMutex);
        lastMessage = state.message;
        lastDetail = state.detail;
    }

    blog("finished: failed=%d message='%s' (%s)", state.failed.load() ? 1 : 0, lastMessage.c_str(),
         lastDetail.c_str());

    // The index on the card is the only proof: a cancelled run may still have installed some packs.
    const std::optional<Engine::AssetPackIndex> reloaded =
        Engine::loadAssetPackIndex(assetRoot / Engine::AssetPackIndexFileName, indexError);

    return reloaded && Engine::missingLanguagePackBytes(*reloaded, assetRoot / reloaded->store, languageId) == 0;
}
} // namespace OpenYAMM::Game

#endif
