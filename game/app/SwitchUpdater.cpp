#include "game/app/SwitchUpdater.h"

#include "game/app/SwitchContentBootstrap.h"

#if defined(OPENYAMM_SWITCH)

#include <switch.h>

#include <curl/curl.h>
#include <yaml-cpp/yaml.h>

#include "engine/FileReplace.h"
#include "engine/update/Sha256.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// The port's own builds are the only ones that can replace this one: upstream publishes an APK and an NRO built without
// the Switch fixes, and the console's content channel knows nothing about either. So the update source is the port's
// GitHub releases, one rolling release tagged "switch-latest" that CI overwrites on every build, with the build number
// (the CI run number) in the release name. A console compares that number with the one compiled into itself.
//
// The content is updated by the NRO, not separately: a language's packs are fetched by SwitchLanguageContent at start,
// and the worlds come from the bootstrap. That is why the program is checked first - a newer content release may need
// a newer build to mount it.

#ifndef OPENYAMM_SWITCH_BUILD
#define OPENYAMM_SWITCH_BUILD 0
#endif

#ifndef OPENYAMM_SWITCH_SHA
#define OPENYAMM_SWITCH_SHA "unknown"
#endif

#ifndef OPENYAMM_SWITCH_VERSION
#define OPENYAMM_SWITCH_VERSION "0.0"
#endif

#ifndef OPENYAMM_SWITCH_REVISION
#define OPENYAMM_SWITCH_REVISION 0
#endif

#ifndef OPENYAMM_SWITCH_USER_DATA_DIR
#define OPENYAMM_SWITCH_USER_DATA_DIR "sdmc:/switch/openyamm"
#endif

namespace OpenYAMM::Game
{
namespace
{
constexpr const char *ReleaseApiUrl =
    "https://api.github.com/repos/coffee-tm/openyamm/releases/tags/switch-latest";
constexpr const char *AssetName = "OpenYAMM.nro";
constexpr const char *DefaultApplicationPath = OPENYAMM_SWITCH_USER_DATA_DIR "/OpenYAMM.nro";

// A curl handle and a TLS handshake need more stack than newlib hands a thread by default, and the overflow is silent.
constexpr size_t WorkerStackSize = 768 * 1024;

std::mutex gLogMutex;
std::string gApplicationPath = DefaultApplicationPath;
// Where the game's content lives, told by the loader like the application path: the card's index is read from it.
std::string gAssetRoot;

void log(const char *pFormat, ...)
{
    std::lock_guard<std::mutex> lock(gLogMutex);
    std::ofstream output(OPENYAMM_SWITCH_USER_DATA_DIR "/update.log", std::ios::app);

    if (!output)
    {
        return;
    }

    const std::time_t now = std::time(nullptr);
    std::tm local = {};

    if (const std::tm *pLocal = std::localtime(&now))
    {
        local = *pLocal;
    }

    char stamp[16];
    std::snprintf(stamp, sizeof(stamp), "[%02d:%02d:%02d] ", local.tm_hour, local.tm_min, local.tm_sec);
    output << stamp;

    va_list arguments;
    va_start(arguments, pFormat);
    char line[1024];
    std::vsnprintf(line, sizeof(line), pFormat, arguments);
    va_end(arguments);

    output << line << '\n';
}

std::filesystem::path applicationPath()
{
    return std::filesystem::path{gApplicationPath};
}

std::filesystem::path pendingPath()
{
    return std::filesystem::path{gApplicationPath + ".new"};
}

std::filesystem::path partPath()
{
    return std::filesystem::path{gApplicationPath + ".part"};
}

size_t writeToMemory(char *pData, size_t elementSize, size_t elementCount, void *pUserData)
{
    const size_t bytes = elementSize * elementCount;
    static_cast<std::string *>(pUserData)->append(pData, bytes);
    return bytes;
}

void configureCommon(CURL *pCurl)
{
    curl_easy_setopt(pCurl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(pCurl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(pCurl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(pCurl, CURLOPT_LOW_SPEED_LIMIT, 512L);
    curl_easy_setopt(pCurl, CURLOPT_LOW_SPEED_TIME, 120L);
    // libnx's ssl service cannot be handed a CA bundle here; the build is a published one and the download is checked
    // against the digest the release lists.
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(pCurl, CURLOPT_USERAGENT, "OpenYAMM-Switch-Updater/1.0");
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

// The last run of digits in the name. CI used to call the release "switch build 57" and now calls it
// "OpenYAMM 3.11 r1 (build 136)" - the digits are no longer at the end. Reading "everything after the last
// non-digit" found nothing once the name ended in a ")" and answered -1, and every comparison against -1 means "not
// newer", so the updater would have gone silent on a card that fell back to comparing build numbers.
int buildNumberFromName(const std::string &name)
{
    const size_t last = name.find_last_of("0123456789");

    if (last == std::string::npos)
    {
        return -1;
    }

    size_t first = last;
    while (first > 0 && name[first - 1] >= '0' && name[first - 1] <= '9')
    {
        --first;
    }

    return std::atoi(name.c_str() + first);
}

// The identity a console compares: the upstream OpenYAMM release this port tracks, plus the port's revision of it.
// The build number stays a label, so an accidental CI run that rebuilds the same commit produces the same identity
// and nobody is told there is an update.
struct PortVersion
{
    int major = 0;
    int minor = 0;
    int patch = 0;
    int revision = 0;

    bool empty() const
    {
        return major == 0 && minor == 0 && patch == 0;
    }
};

bool publishedIsNewer(const PortVersion &published, const PortVersion &installed)
{
    if (published.major != installed.major)
    {
        return published.major > installed.major;
    }

    if (published.minor != installed.minor)
    {
        return published.minor > installed.minor;
    }

    if (published.patch != installed.patch)
    {
        return published.patch > installed.patch;
    }

    return published.revision > installed.revision;
}

// "OpenYAMM 3.10 r2 (build 93)" is what CI names the release. The first dotted number is the upstream version, the
// "r" number the port's revision.
PortVersion versionFromName(const std::string &name)
{
    PortVersion version;
    size_t position = name.find_first_of("0123456789");

    if (position == std::string::npos)
    {
        return version;
    }

    int *const pComponents[] = {&version.major, &version.minor, &version.patch};
    int parsedComponents = 0;

    for (int *pComponent : pComponents)
    {
        if (position >= name.size() || name[position] < '0' || name[position] > '9')
        {
            break;
        }

        *pComponent = std::atoi(name.c_str() + position);
        ++parsedComponents;

        while (position < name.size() && name[position] >= '0' && name[position] <= '9')
        {
            ++position;
        }

        if (position >= name.size() || name[position] != '.')
        {
            break;
        }

        ++position;
    }

    // "switch build 93" carries one bare number; it is a build label, not a version, and must not compare as 93.0.
    if (parsedComponents < 2)
    {
        return PortVersion();
    }

    // The revision is written "r2"; a name that does not carry one is the first build of that upstream version.
    const size_t revisionMark = name.find(" r", position);

    if (revisionMark != std::string::npos && revisionMark + 2 < name.size()
        && name[revisionMark + 2] >= '0' && name[revisionMark + 2] <= '9')
    {
        version.revision = std::atoi(name.c_str() + revisionMark + 2);
    }

    return version;
}

std::string shortVersion(const PortVersion &version, int build)
{
    if (version.empty())
    {
        return build > 0 ? "switch build " + std::to_string(build) : std::string("switch development build");
    }

    std::string result = "OpenYAMM " + std::to_string(version.major) + "." + std::to_string(version.minor);

    if (version.patch != 0)
    {
        result += "." + std::to_string(version.patch);
    }

    result += " r" + std::to_string(version.revision);

    if (build > 0)
    {
        result += " (build " + std::to_string(build) + ")";
    }

    return result;
}

const PortVersion &thisBuildVersion()
{
    static const PortVersion version = versionFromName(std::string("OpenYAMM ") + OPENYAMM_SWITCH_VERSION
        + " r" + std::to_string(OPENYAMM_SWITCH_REVISION));
    return version;
}

// Moves <nro>.new over the running NRO, keeping the old file as .old. The console loaded this file into memory before
// it ran, so the file behind the process may be replaced; what changes is the next start.
bool swapPendingUpdate(std::string &error)
{
    std::error_code fileError;
    const std::filesystem::path current = applicationPath();
    const std::filesystem::path next = pendingPath();
    const std::filesystem::path previous{current.string() + ".old"};

    const uintmax_t size = std::filesystem::file_size(next, fileError);

    if (fileError || size < 1024 * 1024)
    {
        error = "the downloaded build is missing or truncated";
        return false;
    }

    std::filesystem::remove(previous, fileError);

    if (!Engine::replaceFile(current, previous, fileError))
    {
        error = "cannot set the running build aside: " + fileError.message();
        return false;
    }

    if (!Engine::replaceFile(next, current, fileError))
    {
        // Put the running build back: a console without an NRO does not start at all.
        std::error_code restoreError;
        Engine::replaceFile(previous, current, restoreError);
        error = "cannot put the new build in place: " + fileError.message();
        return false;
    }

    log("installed %s over %s", next.string().c_str(), current.string().c_str());
    return true;
}
} // namespace

void switchSetApplicationPath(const char *pPath)
{
    if (pPath == nullptr)
    {
        return;
    }

    const std::string path{pPath};

    // A loader hands over the path it started, and that is the file an update replaces. A relative one would point at
    // whatever the working directory happens to be, so only an absolute device path is taken.
    if (path.size() <= 4 || path.compare(path.size() - 4, 4, ".nro") != 0
        || (path.find(':') == std::string::npos && path.front() != '/'))
    {
        return;
    }

    gApplicationPath = path;
}

void switchUpdaterSetAssetRoot(const char *pPath)
{
    if (pPath == nullptr)
    {
        return;
    }

    gAssetRoot = pPath;
}

void switchApplyPendingUpdate()
{
    std::error_code fileError;

    if (!std::filesystem::exists(pendingPath(), fileError))
    {
        return;
    }

    std::string error;
    log("a downloaded build is waiting");

    if (!swapPendingUpdate(error))
    {
        log("could not install it: %s", error.c_str());
    }
}

namespace
{
struct SwitchUpdater final : GameUpdater
{
    explicit SwitchUpdater(const std::string &baseUrl) : m_baseUrl(baseUrl) {}

    ~SwitchUpdater() override
    {
        // A download that outlives the menu has nothing left to report to; let it stop rather than write into a
        // status nobody reads.
        m_cancel.store(true);
    }

    std::string installedVersion() const override
    {
        return shortVersion(thisBuildVersion(), OPENYAMM_SWITCH_BUILD);
    }

    void check() override;
    Engine::UpdateStatus status() const override
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // A content download runs on its own thread; its progress is the status while it runs.
        if (m_contentUpdate && m_downloadRunning.load())
        {
            ContentUpdateProgress progress;
            switchContentUpdateProgress(progress);

            m_status.doneBytes = progress.doneBytes;
            m_status.totalBytes = progress.totalBytes;
            m_status.packCount = static_cast<size_t>(progress.totalPacks);

            if (progress.failed)
            {
                m_status.state = Engine::UpdateState::Failed;
                m_status.message = progress.message;
                m_downloadRunning.store(false);
            }
            else if (progress.finished)
            {
                m_status.state = Engine::UpdateState::Ready;
                m_status.message = "The game content " + m_status.release + " is installed.";
                m_downloadRunning.store(false);
            }
            else
            {
                m_status.state = Engine::UpdateState::Downloading;
                m_status.message = progress.message;
            }
        }

        return m_status;
    }

    void startUpdate() override;
    void cancel() override
    {
        m_cancel.store(true);

        // A content download is stopped through the downloader, which keeps the packs it already fetched.
        if (m_contentUpdate)
        {
            switchCancelContentUpdate();
        }
    }

    bool updatesInGame() const override
    {
        // The build downloads in the menu, like the desktop's; there is no separate update screen to hand over to.
        return true;
    }

    bool restartIntoUpdate(std::string &error) override
    {
        // The content is completed in place: there is no build to switch to, and nothing needs a restart.
        if (m_contentUpdate)
        {
            return true;
        }

        // Nothing downloaded means nothing to install.
        std::error_code fileError;

        if (!std::filesystem::exists(pendingPath(), fileError))
        {
            error = "no downloaded build";
            return false;
        }

        return swapPendingUpdate(error);
    }

    void markHealthy(std::ostream &) override {}

    std::optional<std::string> takeRollbackNotice() override
    {
        return std::nullopt;
    }

    // A check and a download each run once, on their own thread, and never two at a time.
    static void checkEntry(void *pArgument);
    static void downloadEntry(void *pArgument);

    // The build is current, so the check looks at the content instead: the two are separate releases with separate
    // channels, and a console can be on the newest build while carrying older content.
    void checkContentAfterBuild();

    void setStatus(Engine::UpdateState state, std::string message)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.state = state;
        m_status.message = std::move(message);
    }

    std::string m_baseUrl;
    mutable std::mutex m_mutex;
    // The status is read every frame and written by the check and the download, so it is mutable: the reader does not
    // change what the writer means, it only sees it.
    mutable Engine::UpdateStatus m_status;
    std::atomic<bool> m_cancel{false};
    std::atomic<bool> m_checkRunning{false};
    // Mutable because status() is const and reads it while writing the state it observed: std::atomic::store is not a
    // const member function, so a flag that a const reader has to clear cannot be a plain one.
    mutable std::atomic<bool> m_downloadRunning{false};
    std::string m_downloadUrl;
    std::string m_digest;
    // Where the content lives (sdmc:/switch/openyamm/assets), for the content check. Empty when the caller did not
    // say: the check then reports nothing.
    std::string m_assetRoot;
    // Set when the last check found content to download rather than a build to install.
    bool m_contentUpdate = false;
};

Thread gCheckThread;
Thread gDownloadThread;
// True from threadStart until the download thread has been joined and closed. A thread that ended but was never
// closed keeps its stack mapped, and the next threadCreate on the same Thread returns the kernel's 0xD401.
bool gDownloadThreadLive = false;
unsigned char gCheckStack[WorkerStackSize] __attribute__((aligned(0x1000)));
unsigned char gDownloadStack[WorkerStackSize] __attribute__((aligned(0x1000)));

void SwitchUpdater::check()
{
    if (m_checkRunning.load() || m_downloadRunning.load())
    {
        return;
    }

    m_checkRunning.store(true);
    setStatus(Engine::UpdateState::Checking, "Looking for a new build...");

    const Result created = threadCreate(&gCheckThread, checkEntry, this, gCheckStack, sizeof(gCheckStack), 0x2C, -2);

    if (R_FAILED(created))
    {
        log("threadCreate: %08x", created);
        m_checkRunning.store(false);
        setStatus(Engine::UpdateState::Failed, "Cannot start the check.");
        return;
    }

    if (R_FAILED(threadStart(&gCheckThread)))
    {
        threadClose(&gCheckThread);
        m_checkRunning.store(false);
        setStatus(Engine::UpdateState::Failed, "Cannot start the check.");
    }
}

void SwitchUpdater::checkEntry(void *pArgument)
{
    auto *pThis = static_cast<SwitchUpdater *>(pArgument);
    std::string error;

    {
        std::lock_guard<std::mutex> lock(pThis->m_mutex);
        pThis->m_status.totalBytes = 0;
        pThis->m_status.doneBytes = 0;
        pThis->m_status.release.clear();
        pThis->m_status.notes.clear();
        pThis->m_status.contentOnly = false;
    }

    // One shared gate for sockets and curl (SwitchContentBootstrap): the check and the content download that follows
    // it both used to start them, and the second start failed, which is why a detected content update never
    // downloaded anything.
    if (!switchEnsureNetwork(error))
    {
        pThis->setStatus(Engine::UpdateState::Failed, "The console network services did not start.");
        log("network init failed: %s", error.c_str());
        pThis->m_checkRunning.store(false);
        return;
    }

    std::string text;

    if (!httpGetText(ReleaseApiUrl, text, error))
    {
        log("release lookup failed: %s", error.c_str());

        // No release yet is not a failure: nothing has been published, so nothing is newer than this build.
        if (error.find("HTTP 404") != std::string::npos)
        {
            pThis->setStatus(Engine::UpdateState::UpToDate, "No build has been published yet.");
        }
        else
        {
            pThis->setStatus(Engine::UpdateState::Failed, "Cannot reach the update server.");
        }

        pThis->m_checkRunning.store(false);
        return;
    }

    int build = -1;
    PortVersion published;
    std::string notes;
    std::string url;
    uint64_t size = 0;
    std::string digest;

    try
    {
        // GitHub answers JSON, and yaml-cpp reads it; a field the release does not carry is null, which is not a
        // string and must not be cast to one.
        const auto scalar = [](const YAML::Node &node)
        {
            return node && node.IsScalar() ? node.as<std::string>() : std::string();
        };

        const YAML::Node release = YAML::Load(text);
        const std::string releaseName = scalar(release["name"]);
        build = buildNumberFromName(releaseName);
        published = versionFromName(releaseName);
        notes = scalar(release["body"]);

        const YAML::Node assets = release["assets"];

        for (const YAML::Node &asset : assets)
        {
            if (scalar(asset["name"]) != AssetName)
            {
                continue;
            }

            url = scalar(asset["browser_download_url"]);
            size = asset["size"] && asset["size"].IsScalar() ? asset["size"].as<uint64_t>() : 0;
            digest = scalar(asset["digest"]);
            break;
        }
    }
    catch (const std::exception &exception)
    {
        log("release list unreadable: %s", exception.what());
        pThis->setStatus(Engine::UpdateState::Failed, "The update server sent something unreadable.");
        pThis->m_checkRunning.store(false);
        return;
    }

    if (url.empty())
    {
        log("release carries no %s", AssetName);
        pThis->setStatus(Engine::UpdateState::Failed, "The published build is incomplete.");
        pThis->m_checkRunning.store(false);
        return;
    }

    const PortVersion &installed = thisBuildVersion();
    // A port build compares its upstream version and its own revision; a release from before that scheme (no version
    // in its name) falls back to the build number, which is what it was published with.
    const bool newer = published.empty() ? build > OPENYAMM_SWITCH_BUILD : publishedIsNewer(published, installed);

    log("published %s (build %d, %llu bytes), installed %s (build %d)", shortVersion(published, build).c_str(), build,
        static_cast<unsigned long long>(size), shortVersion(installed, OPENYAMM_SWITCH_BUILD).c_str(),
        OPENYAMM_SWITCH_BUILD);

    if (!newer)
    {
        // The build is current. The game content is a separate thing with its own release number, and it has its
        // own channel: a console can be on the newest build and still carry an older content release. The content
        // check runs after this one, and only when the build has nothing to offer.
        pThis->checkContentAfterBuild();
        return;
    }

    {
        std::lock_guard<std::mutex> lock(pThis->m_mutex);
        pThis->m_status.state = Engine::UpdateState::Available;
        pThis->m_status.release = shortVersion(published, build);
        pThis->m_status.notes = notes;
        pThis->m_status.message = "A newer version of the port is published.";
        pThis->m_status.totalBytes = size;
        pThis->m_downloadUrl = url;
        pThis->m_digest = digest;
    }

    pThis->m_checkRunning.store(false);
}

// The build is current, so the check looks at the content. The two live in different places and are compared
// separately: the port's releases on GitHub, upstream's content on the signed channel. A console can be on the
// newest build and still carry 3.9's content while the channel publishes 3.10.
void SwitchUpdater::checkContentAfterBuild()
{
    const std::string assetRoot = gAssetRoot;

    if (assetRoot.empty())
    {
        setStatus(Engine::UpdateState::UpToDate, "This is the newest version.");
        m_checkRunning.store(false);
        return;
    }

    const ContentUpdateCheck content =
        switchCheckForContentUpdate(std::filesystem::path{assetRoot}, OPENYAMM_SWITCH_VERSION);

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (content.available)
        {
            // The content is what the player sees, and it is what needs downloading. contentOnly says so: the build
            // stays as it is, and the content is completed in place.
            m_status.state = Engine::UpdateState::Available;
            m_status.contentOnly = true;
            m_status.release = content.channelRelease;
            m_status.packCount = content.packCount;
            m_status.notes = content.reason;
            m_status.message = "The game content " + content.channelRelease + " is available (the card has "
                + content.installedRelease + ").";
            m_contentUpdate = true;
        }
        else
        {
            m_status.state = Engine::UpdateState::UpToDate;
            m_status.message = "This is the newest version.";
            m_status.notes = content.reason;
            m_contentUpdate = false;
        }
    }

    m_checkRunning.store(false);
}

void SwitchUpdater::startUpdate()
{
    if (m_downloadRunning.load())
    {
        return;
    }

    // A content update downloads the content, not a build: the build stays, and the content is completed in place.
    if (m_contentUpdate)
    {
        const std::string assetRoot = gAssetRoot;

        if (assetRoot.empty())
        {
            setStatus(Engine::UpdateState::Failed, "The content's location is unknown.");
            return;
        }

        m_downloadRunning.store(true);
        setStatus(Engine::UpdateState::Downloading, "Downloading the game content...");
        // The same worlds the check counted, preview included when the card asked for it: hesper's data carries the
        // Web of Worlds table, so a town portal page set without it stops at the four continents.
        switchUpdateContentInBackground(std::filesystem::path{assetRoot},
                                        switchPreviewWorldsEnabled(std::filesystem::path{assetRoot}));
        return;
    }

    if (m_downloadUrl.empty())
    {
        setStatus(Engine::UpdateState::Failed, "Check for updates first.");
        return;
    }

    m_cancel.store(false);
    m_downloadRunning.store(true);
    setStatus(Engine::UpdateState::Downloading, "Downloading the new build...");

    // Join the previous download thread (one that ended: cancelled, or finished) before reusing its Thread and stack,
    // or threadCreate fails and the screen says "Cannot start the download." for a download that never began.
    if (gDownloadThreadLive)
    {
        threadWaitForExit(&gDownloadThread);
        threadClose(&gDownloadThread);
        gDownloadThreadLive = false;
    }

    const Result created =
        threadCreate(&gDownloadThread, downloadEntry, this, gDownloadStack, sizeof(gDownloadStack), 0x2C, -2);

    if (R_FAILED(created))
    {
        log("threadCreate: %08x", created);
        m_downloadRunning.store(false);
        setStatus(Engine::UpdateState::Failed, "Cannot start the download.");
        return;
    }

    if (R_FAILED(threadStart(&gDownloadThread)))
    {
        threadClose(&gDownloadThread);
        m_downloadRunning.store(false);
        setStatus(Engine::UpdateState::Failed, "Cannot start the download.");
        return;
    }

    gDownloadThreadLive = true;
}

void SwitchUpdater::downloadEntry(void *pArgument)
{
    auto *pThis = static_cast<SwitchUpdater *>(pArgument);
    const std::filesystem::path part = partPath();
    std::error_code fileError;
    std::string error;

    std::filesystem::remove(part, fileError);
    std::FILE *pFile = std::fopen(part.string().c_str(), "wb");

    if (pFile == nullptr)
    {
        pThis->m_downloadRunning.store(false);
        pThis->setStatus(Engine::UpdateState::Failed, "Cannot write to the SD card.");
        return;
    }

    CURL *pCurl = curl_easy_init();

    if (pCurl == nullptr)
    {
        std::fclose(pFile);
        pThis->m_downloadRunning.store(false);
        pThis->setStatus(Engine::UpdateState::Failed, "The downloader did not start.");
        return;
    }

    struct Sink
    {
        std::FILE *pFile = nullptr;
        SwitchUpdater *pUpdater = nullptr;
    } sink{pFile, pThis};

    configureCommon(pCurl);
    curl_easy_setopt(pCurl, CURLOPT_URL, pThis->m_downloadUrl.c_str());
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION,
                     +[](char *pData, size_t elementSize, size_t elementCount, void *pUserData) -> size_t
                     {
                         auto *pSink = static_cast<Sink *>(pUserData);
                         const size_t bytes = elementSize * elementCount;

                         if (pSink->pUpdater->m_cancel.load())
                         {
                             return 0;
                         }

                         if (std::fwrite(pData, 1, bytes, pSink->pFile) != bytes)
                         {
                             return 0;
                         }

                         std::lock_guard<std::mutex> lock(pSink->pUpdater->m_mutex);
                         pSink->pUpdater->m_status.doneBytes += bytes;
                         return bytes;
                     });
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &sink);

    long status = 0;
    const CURLcode result = curl_easy_perform(pCurl);
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(pCurl);
    std::fflush(pFile);
    std::fclose(pFile);

    if (result != CURLE_OK || status != 200)
    {
        std::filesystem::remove(part, fileError);
        pThis->m_downloadRunning.store(false);

        if (pThis->m_cancel.load())
        {
            pThis->setStatus(Engine::UpdateState::Failed, "The download was cancelled.");
        }
        else
        {
            log("download failed: %s (HTTP %ld)", curl_easy_strerror(result), status);
            pThis->setStatus(Engine::UpdateState::Failed, "The download stopped. Try again.");
        }

        return;
    }

    // The release lists a sha256 digest for its asset; a file that does not match it is not the published build.
    if (!pThis->m_digest.empty() && pThis->m_digest.rfind("sha256:", 0) == 0)
    {
        const std::optional<std::string> actual = Engine::sha256File(part);

        if (!actual || *actual != pThis->m_digest.substr(7))
        {
            std::filesystem::remove(part, fileError);
            pThis->m_downloadRunning.store(false);
            log("download digest mismatch");
            pThis->setStatus(Engine::UpdateState::Failed, "The download failed its checksum.");
            return;
        }
    }

    if (!Engine::replaceFile(part, pendingPath(), fileError))
    {
        pThis->m_downloadRunning.store(false);
        log("cannot keep the download: %s", fileError.message().c_str());
        pThis->setStatus(Engine::UpdateState::Failed, "Cannot write to the SD card.");
        return;
    }

    log("downloaded build into %s", pendingPath().string().c_str());

    {
        std::lock_guard<std::mutex> lock(pThis->m_mutex);
        pThis->m_status.state = Engine::UpdateState::Ready;
        pThis->m_status.message = "The new build is downloaded. Restart to play it.";
        pThis->m_status.doneBytes = pThis->m_status.totalBytes;
    }

    pThis->m_downloadRunning.store(false);
}
} // namespace

std::unique_ptr<GameUpdater> createSwitchUpdater(const std::string &baseUrl)
{
    return std::make_unique<SwitchUpdater>(baseUrl);
}
} // namespace OpenYAMM::Game

#endif
