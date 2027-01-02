#include "engine/AssetFileSystem.h"
#include "engine/Diagnostics.h"
#include "engine/ModFileRules.h"

#include <physfs.h>
#include <yaml-cpp/yaml.h>
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace OpenYAMM::Engine
{
struct AssetReadStream::Impl
{
    ~Impl()
    {
        // PHYSFS_deinit closes every open file itself: a stream outliving it (a house video when an exception unwinds
        // the game) must not close its handle again.
        if (pFile != nullptr && PHYSFS_isInit() != 0)
        {
            PHYSFS_close(pFile);
        }
    }

    PHYSFS_File *pFile = nullptr;
    std::string virtualPath;
};

AssetReadStream::AssetReadStream(std::unique_ptr<Impl> pImpl)
    : m_pImpl(std::move(pImpl))
{
}

AssetReadStream::~AssetReadStream() = default;
AssetReadStream::AssetReadStream(AssetReadStream &&) noexcept = default;
AssetReadStream &AssetReadStream::operator=(AssetReadStream &&) noexcept = default;

bool AssetReadStream::isOpen() const
{
    return m_pImpl != nullptr && m_pImpl->pFile != nullptr;
}

int64_t AssetReadStream::read(void *pBuffer, size_t byteCount)
{
    if (!isOpen() || (pBuffer == nullptr && byteCount > 0))
    {
        return -1;
    }

    if (byteCount == 0)
    {
        return 0;
    }

    return PHYSFS_readBytes(m_pImpl->pFile, pBuffer, byteCount);
}

bool AssetReadStream::seek(uint64_t absoluteOffset)
{
    return isOpen() && PHYSFS_seek(m_pImpl->pFile, absoluteOffset) != 0;
}

int64_t AssetReadStream::tell() const
{
    return isOpen() ? PHYSFS_tell(m_pImpl->pFile) : -1;
}

int64_t AssetReadStream::length() const
{
    return isOpen() ? PHYSFS_fileLength(m_pImpl->pFile) : -1;
}

const std::string &AssetReadStream::virtualPath() const
{
    static const std::string EmptyPath;
    return m_pImpl != nullptr ? m_pImpl->virtualPath : EmptyPath;
}

namespace
{
// PhysFS is not built thread-safe here, and the port now reads on more than one thread: the model, effect, font and
// environment loaders decode their files on the load workers that engine/ParallelFor hands out. A stream opened on one
// worker while another seeks inside the same mounted archive reads the wrong bytes, which arrives as a corrupt texture
// rather than an error. One lock around a whole read - open, read, close - is enough: decoding happens after it.
std::mutex &readLock()
{
    static std::mutex lock;
    return lock;
}

// Where a package's files live in the virtual tree: the engine at the root, a world under worlds/.
std::string packageMountFolder(const std::string &package)
{
    return package == "engine" ? package : "worlds/" + package;
}

constexpr const char *EngineDevelopmentRootName = "engine";
constexpr const char *WorldsDevelopmentRootName = "worlds";
constexpr const char *DefaultActiveWorldId = "mm8";
constexpr const char *IconsDirectoryName = "icons";
// The icon folder a language pack may replace images in (mountLanguagePack).
constexpr const char *LanguageIconsDirectoryName = "icons_x2";
constexpr const char *AudioDirectoryName = "audio";
constexpr const char *MusicDirectoryName = "music";
constexpr const char *VideosDirectoryName = "videos";
constexpr const char *MapsDirectoryName = "maps";
constexpr const char *EventsDirectoryName = "events";
constexpr const char *TexturesDirectoryName = "textures";
// The surface material maps beside each world's textures (docs/SURFACE_MATERIALS_PLAN.md), merged like them so a
// map that lays another world's texture finds its maps too (A6, D4's hkm3elw).
constexpr const char *SurfaceMaterialsDirectoryName = "surface_materials";
constexpr const char *SpritesDirectoryName = "sprites";

// PhysFS paths and the log are UTF-8, with forward slashes.
std::string utf8String(const std::filesystem::path &path)
{
    const std::u8string text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}
// The mod files the log names at a start; later ones are counted.
constexpr size_t LoggedModFileCount = 100;
constexpr const char *SkyTextureDirectoryName = "sky_textures";
constexpr const char *LegacyDirectoryName = "_legacy";
constexpr const char *SingleAssetPackageName = "assets.zip";
constexpr std::array<const char *, 3> KnownWorldPackageIds = {"mm6", "mm7", "mm8"};

struct TieredAssetDirectory
{
    const char *pCanonicalDirectory;
    AssetScaleCategory category;
};

constexpr std::array<TieredAssetDirectory, 5> TieredAssetDirectories = {
    TieredAssetDirectory{"Data/bitmaps", AssetScaleCategory::Textures},
    TieredAssetDirectory{"Data/icons", AssetScaleCategory::Icons},
    TieredAssetDirectory{"bitmaps", AssetScaleCategory::Textures},
    TieredAssetDirectory{"textures", AssetScaleCategory::Textures},
    TieredAssetDirectory{"icons", AssetScaleCategory::Icons}
};

struct VirtualPathAlias
{
    const char *pLegacyPrefix;
    const char *pPackagePrefix;
};

struct MergedRootFile
{
    std::string rootKey;
    std::filesystem::path filePath;
};

constexpr std::array<VirtualPathAlias, 31> PackagePathAliases = {
    VirtualPathAlias{"engine/audio", "audio"},
    VirtualPathAlias{"engine/data_tables/english", "data_tables/english"},
    VirtualPathAlias{"engine/data_tables", "data_tables"},
    VirtualPathAlias{"engine/events", "events"},
    VirtualPathAlias{"engine/fonts/english_text", "fonts/english_text"},
    VirtualPathAlias{"engine/fonts", "fonts"},
    VirtualPathAlias{"engine/icons", "icons"},
    VirtualPathAlias{"engine/music", "music"},
    VirtualPathAlias{"engine/models", "models"},
    VirtualPathAlias{"engine/rendering", "rendering"},
    VirtualPathAlias{"engine/scripts", "scripts"},
    VirtualPathAlias{"engine/sprites", "sprites"},
    VirtualPathAlias{"engine/textures", "textures"},
    VirtualPathAlias{"Data/data_tables/english", "data_tables/english"},
    VirtualPathAlias{"Data/data_tables", "data_tables"},
    VirtualPathAlias{"Data/games", "maps"},
    VirtualPathAlias{"Data/scripts/common", "scripts/common"},
    VirtualPathAlias{"Data/scripts/maps", "events/maps"},
    VirtualPathAlias{"Data/scripts", "events"},
    VirtualPathAlias{"Data/ui", "ui"},
    VirtualPathAlias{"Data/rendering", "rendering"},
    VirtualPathAlias{"Data/EnglishD", "audio"},
    VirtualPathAlias{"Data/EnglishT", "data_tables/english"},
    VirtualPathAlias{"Data/EnglishT", "fonts/english_text"},
    VirtualPathAlias{"Data/icons", "icons"},
    VirtualPathAlias{"Data/bitmaps", "textures"},
    VirtualPathAlias{"Data/bitmaps", "effects"},
    VirtualPathAlias{"Data/sprites", "sprites"},
    VirtualPathAlias{"Data/sprites", "effects"},
    VirtualPathAlias{"Videos", "videos"},
    VirtualPathAlias{"Anims/mightdod", "videos/legacy"}
};

constexpr std::array<VirtualPathAlias, 2> RootPathAliases = {
    VirtualPathAlias{"Music", "music"},
    VirtualPathAlias{"_legacy", "_legacy"}
};

std::string toLowerAscii(std::string value)
{
    for (char &character : value)
    {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    return value;
}

bool filesHaveSameContents(const std::filesystem::path &left, const std::filesystem::path &right)
{
    std::error_code leftSizeError;
    const uintmax_t leftSize = std::filesystem::file_size(left, leftSizeError);

    std::error_code rightSizeError;
    const uintmax_t rightSize = std::filesystem::file_size(right, rightSizeError);

    if (leftSizeError || rightSizeError || leftSize != rightSize)
    {
        return false;
    }

    std::ifstream leftStream(left, std::ios::binary);
    std::ifstream rightStream(right, std::ios::binary);

    if (!leftStream.good() || !rightStream.good())
    {
        return false;
    }

    constexpr size_t BufferSize = 16384;
    std::array<char, BufferSize> leftBuffer = {};
    std::array<char, BufferSize> rightBuffer = {};

    while (leftStream.good() || rightStream.good())
    {
        leftStream.read(leftBuffer.data(), static_cast<std::streamsize>(leftBuffer.size()));
        rightStream.read(rightBuffer.data(), static_cast<std::streamsize>(rightBuffer.size()));

        const std::streamsize leftCount = leftStream.gcount();
        const std::streamsize rightCount = rightStream.gcount();

        if (leftCount != rightCount)
        {
            return false;
        }

        if (!std::equal(leftBuffer.begin(), leftBuffer.begin() + leftCount, rightBuffer.begin()))
        {
            return false;
        }
    }

    return true;
}

std::string canonicalPathKey(const std::filesystem::path &path)
{
    std::error_code canonicalError;
    const std::filesystem::path canonicalPath = std::filesystem::weakly_canonical(path, canonicalError);
    return (canonicalError ? path.lexically_normal() : canonicalPath).generic_string();
}

// world.yml `mount: on_request`: the world mounts only when asked for (InstalledContentOptions::requestedWorlds) or
// active. Any other value, or none, mounts it as every world.
bool worldMountsOnRequest(const std::filesystem::path &worldRoot)
{
    std::error_code error;
    const std::filesystem::path manifestPath = worldRoot / "world.yml";

    if (!std::filesystem::is_regular_file(manifestPath, error))
    {
        return false;
    }

    try
    {
        const YAML::Node mount = YAML::LoadFile(manifestPath.string())["mount"];
        return mount && mount.IsScalar() && mount.as<std::string>() == "on_request";
    }
    catch (const std::exception &)
    {
        return false;
    }
}

// The world folders of these roots that mount only on request and are neither requested nor the active world.
std::vector<std::string> collectUnmountedWorldIds(
    const std::vector<std::filesystem::path> &assetRoots,
    const std::vector<std::string> &requestedWorlds,
    const std::string &activeWorldId)
{
    std::vector<std::string> worldIds;

    for (const std::filesystem::path &assetRoot : assetRoots)
    {
        std::error_code error;

        for (std::filesystem::directory_iterator entry(assetRoot / WorldsDevelopmentRootName, error), end;
             !error && entry != end; entry.increment(error))
        {
            std::error_code typeError;
            const std::string worldId = toLowerAscii(entry->path().filename().string());

            if (!entry->is_directory(typeError) || worldId == activeWorldId
                || std::find(requestedWorlds.begin(), requestedWorlds.end(), worldId) != requestedWorlds.end()
                || std::find(worldIds.begin(), worldIds.end(), worldId) != worldIds.end()
                || !worldMountsOnRequest(entry->path()))
            {
                continue;
            }

            worldIds.push_back(worldId);
        }
    }

    std::sort(worldIds.begin(), worldIds.end());
    return worldIds;
}

bool isUnmountedWorld(const std::vector<std::string> &unmountedWorldIds, const std::filesystem::path &worldRoot)
{
    return !unmountedWorldIds.empty()
        && std::binary_search(unmountedWorldIds.begin(), unmountedWorldIds.end(),
            toLowerAscii(worldRoot.filename().string()));
}

std::vector<std::filesystem::path> collectExistingWorldPackageRoots(
    const std::filesystem::path &assetRoot,
    const char *pPackageDirectoryName,
    const std::vector<std::string> &unmountedWorldIds)
{
    std::vector<std::filesystem::path> packageRoots;
    const std::filesystem::path worldsRoot = assetRoot / WorldsDevelopmentRootName;

    if (!std::filesystem::exists(worldsRoot))
    {
        return packageRoots;
    }

    for (const std::filesystem::directory_entry &entry : std::filesystem::directory_iterator(worldsRoot))
    {
        if (!entry.is_directory() || isUnmountedWorld(unmountedWorldIds, entry.path()))
        {
            continue;
        }

        const std::filesystem::path packageRoot = entry.path() / pPackageDirectoryName;

        if (std::filesystem::is_directory(packageRoot))
        {
            packageRoots.push_back(packageRoot);
        }
    }

    std::sort(
        packageRoots.begin(),
        packageRoots.end(),
        [](const std::filesystem::path &left, const std::filesystem::path &right)
        {
            return left.generic_string() < right.generic_string();
        });

    return packageRoots;
}

bool anyWorldPackageRootExists(
    const std::filesystem::path &assetRoot,
    const std::string &packageDirectoryName,
    const std::vector<std::string> &unmountedWorldIds)
{
    const std::filesystem::path worldsRoot = assetRoot / WorldsDevelopmentRootName;

    if (!std::filesystem::exists(worldsRoot))
    {
        return false;
    }

    for (const std::filesystem::directory_entry &entry : std::filesystem::directory_iterator(worldsRoot))
    {
        if (entry.is_directory() && !isUnmountedWorld(unmountedWorldIds, entry.path())
            && std::filesystem::is_directory(entry.path() / packageDirectoryName))
        {
            return true;
        }
    }

    return false;
}

bool packageDirectoryExistsForTier(
    const std::filesystem::path &assetRoot,
    const std::string &packageDirectoryName,
    AssetScaleTier assetScaleTier,
    const std::vector<std::string> &unmountedWorldIds)
{
    if (assetScaleTier == AssetScaleTier::X1)
    {
        return true;
    }

    const std::string scaledDirectoryName = packageDirectoryName + assetScaleTierDirectorySuffix(assetScaleTier);

    return std::filesystem::is_directory(assetRoot / scaledDirectoryName)
        || std::filesystem::is_directory(assetRoot / EngineDevelopmentRootName / scaledDirectoryName)
        || anyWorldPackageRootExists(assetRoot, scaledDirectoryName, unmountedWorldIds);
}

bool isZipArchivePath(const std::filesystem::path &path)
{
    return std::filesystem::is_regular_file(path) && toLowerAscii(path.extension().string()) == ".zip";
}

// A pack's central directory is parsed one entry at a time: 46 bytes of header, then the name, each a separate read
// through the devoptab. On the card that costs about 2.2 ms an entry regardless of size - engine.audio.0 holds 4164
// entries in 250 KB of directory and took 9.3 s to mount, while a boot mounts 35,669 entries in 79 s to move 2.4 MB.
// It is the number of reads that hurts, not the bytes. This stream is the fix: a PHYSFS_Io the ZIP handler can use
// unchanged, which refills a window with one read and serves the small reads out of it. A stream opened for a file
// inside the archive duplicates the window only when a read is smaller than it, so a texture loaded in one go costs
// no buffer at all.
constexpr PHYSFS_sint64 BufferedArchiveWindowBytes = 64 * 1024;

struct BufferedArchiveStream
{
    std::FILE *pFile = nullptr;
    std::string path;
    PHYSFS_sint64 offset = 0;
    PHYSFS_sint64 length = 0;
    std::unique_ptr<char[]> pWindow;
    PHYSFS_sint64 windowStart = 0;
    PHYSFS_sint64 windowBytes = 0;
};

std::atomic<uint64_t> bufferedArchiveReadCalls{0};
std::atomic<uint64_t> bufferedArchiveReadBytes{0};
std::atomic<uint64_t> bufferedArchiveReadNanoseconds{0};

uint64_t steadyNowNanoseconds()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

PHYSFS_Io *createBufferedArchiveIo(const std::string &path, std::string &error);

int bufferedArchiveSeekTo(const BufferedArchiveStream &stream, PHYSFS_sint64 offset)
{
    if (offset < 0 || offset > stream.length)
    {
        return 0;
    }

    return std::fseek(stream.pFile, static_cast<long>(offset), SEEK_SET) == 0 ? 1 : 0;
}

PHYSFS_sint64 bufferedArchiveRead(PHYSFS_Io *pIo, void *pBuffer, PHYSFS_uint64 len)
{
    BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);

    if (pStream == nullptr || pStream->pFile == nullptr || pBuffer == nullptr)
    {
        return -1;
    }

    char *pOut = static_cast<char *>(pBuffer);
    PHYSFS_uint64 remaining = len;

    while (remaining > 0)
    {
        // Inside the window: no read at all. This is the whole point - the directory is walked one entry after the next.
        if (pStream->pWindow != nullptr && pStream->offset >= pStream->windowStart
            && pStream->offset < pStream->windowStart + pStream->windowBytes)
        {
            const PHYSFS_sint64 available = pStream->windowStart + pStream->windowBytes - pStream->offset;
            const PHYSFS_sint64 take = static_cast<PHYSFS_sint64>(
                std::min<PHYSFS_uint64>(static_cast<PHYSFS_uint64>(available), remaining));

            std::memcpy(
                pOut,
                pStream->pWindow.get() + static_cast<std::size_t>(pStream->offset - pStream->windowStart),
                static_cast<std::size_t>(take));

            pStream->offset += take;
            pOut += take;
            remaining -= static_cast<PHYSFS_uint64>(take);
            continue;
        }

        // A read at least as large as the window is its own block: read straight into the caller's buffer.
        if (remaining >= static_cast<PHYSFS_uint64>(BufferedArchiveWindowBytes))
        {
            const uint64_t readBeginNanoseconds = steadyNowNanoseconds();
            if (bufferedArchiveSeekTo(*pStream, pStream->offset) == 0)
            {
                return -1;
            }

            const std::size_t read = std::fread(pOut, 1, static_cast<std::size_t>(remaining), pStream->pFile);
            bufferedArchiveReadCalls.fetch_add(1, std::memory_order_relaxed);
            bufferedArchiveReadBytes.fetch_add(read, std::memory_order_relaxed);
            bufferedArchiveReadNanoseconds.fetch_add(steadyNowNanoseconds() - readBeginNanoseconds,
                std::memory_order_relaxed);
            pStream->offset += static_cast<PHYSFS_sint64>(read);
            remaining -= read;

            if (read == 0)
            {
                return std::ferror(pStream->pFile) != 0 ? -1 : static_cast<PHYSFS_sint64>(len - remaining);
            }

            continue;
        }

        if (pStream->pWindow == nullptr)
        {
            pStream->pWindow = std::make_unique<char[]>(static_cast<std::size_t>(BufferedArchiveWindowBytes));
        }

        const uint64_t readBeginNanoseconds = steadyNowNanoseconds();
        if (bufferedArchiveSeekTo(*pStream, pStream->offset) == 0)
        {
            return -1;
        }

        const std::size_t read =
            std::fread(pStream->pWindow.get(), 1, static_cast<std::size_t>(BufferedArchiveWindowBytes), pStream->pFile);

        bufferedArchiveReadCalls.fetch_add(1, std::memory_order_relaxed);
        bufferedArchiveReadBytes.fetch_add(read, std::memory_order_relaxed);
        bufferedArchiveReadNanoseconds.fetch_add(steadyNowNanoseconds() - readBeginNanoseconds,
            std::memory_order_relaxed);

        if (read == 0)
        {
            pStream->windowStart = 0;
            pStream->windowBytes = 0;
            return std::ferror(pStream->pFile) != 0 ? -1 : static_cast<PHYSFS_sint64>(len - remaining);
        }

        pStream->windowStart = pStream->offset;
        pStream->windowBytes = static_cast<PHYSFS_sint64>(read);
    }

    return static_cast<PHYSFS_sint64>(len);
}

int bufferedArchiveSeek(PHYSFS_Io *pIo, PHYSFS_uint64 offset)
{
    BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);

    if (pStream == nullptr || offset > static_cast<PHYSFS_uint64>(pStream->length))
    {
        return 0;
    }

    // The file position itself is set lazily, when the next read needs it: a seek that lands inside the window must
    // not cost a system call either.
    pStream->offset = static_cast<PHYSFS_sint64>(offset);
    return 1;
}

PHYSFS_sint64 bufferedArchiveTell(PHYSFS_Io *pIo)
{
    const BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);
    return pStream == nullptr ? -1 : pStream->offset;
}

PHYSFS_sint64 bufferedArchiveLength(PHYSFS_Io *pIo)
{
    const BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);
    return pStream == nullptr ? -1 : pStream->length;
}

PHYSFS_Io *bufferedArchiveDuplicate(PHYSFS_Io *pIo)
{
    const BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);

    if (pStream == nullptr)
    {
        return nullptr;
    }

    std::string error;
    PHYSFS_Io *pDuplicate = createBufferedArchiveIo(pStream->path, error);

    if (pDuplicate == nullptr)
    {
        return nullptr;
    }

    static_cast<BufferedArchiveStream *>(pDuplicate->opaque)->offset = pStream->offset;
    return pDuplicate;
}

int bufferedArchiveFlush(PHYSFS_Io *)
{
    return 1;
}

void bufferedArchiveDestroy(PHYSFS_Io *pIo)
{
    if (pIo == nullptr)
    {
        return;
    }

    BufferedArchiveStream *pStream = static_cast<BufferedArchiveStream *>(pIo->opaque);

    if (pStream != nullptr)
    {
        if (pStream->pFile != nullptr)
        {
            std::fclose(pStream->pFile);
        }

        delete pStream;
    }

    std::free(pIo);
}

PHYSFS_Io *createBufferedArchiveIo(const std::string &path, std::string &error)
{
    std::error_code sizeError;
    const std::uintmax_t length = std::filesystem::file_size(path, sizeError);

    if (sizeError)
    {
        error = "cannot size " + path;
        return nullptr;
    }

    std::FILE *pFile = std::fopen(path.c_str(), "rb");

    if (pFile == nullptr)
    {
        error = "cannot open " + path;
        return nullptr;
    }

    // Unbuffered on purpose: the window below already is the buffer, and a stdio buffer underneath it would split
    // every 64 KB refill into libc-sized reads. newlib's is 1 KB, which on the card's devoptab is one filesystem IPC
    // per kilobyte - the exact cost this stream exists to remove. An unbuffered FILE turns each of our reads into one
    // read() of the size we asked for, and leaves the large-read path a single syscall too.
    std::setvbuf(pFile, nullptr, _IONBF, 0);

    PHYSFS_Io *pIo = static_cast<PHYSFS_Io *>(std::calloc(1, sizeof(PHYSFS_Io)));
    BufferedArchiveStream *pStream = new (std::nothrow) BufferedArchiveStream();

    if (pIo == nullptr || pStream == nullptr)
    {
        std::fclose(pFile);
        std::free(pIo);
        delete pStream;
        error = "no memory for " + path;
        return nullptr;
    }

    pStream->pFile = pFile;
    pStream->path = path;
    pStream->length = static_cast<PHYSFS_sint64>(length);

    // version 0 is the only layout this build targets; physfs refuses a stream that claims anything else.
    pIo->version = 0;
    pIo->opaque = pStream;
    pIo->read = bufferedArchiveRead;
    pIo->write = nullptr;
    pIo->seek = bufferedArchiveSeek;
    pIo->tell = bufferedArchiveTell;
    pIo->length = bufferedArchiveLength;
    pIo->duplicate = bufferedArchiveDuplicate;
    pIo->flush = bufferedArchiveFlush;
    pIo->destroy = bufferedArchiveDestroy;

    return pIo;
}

// Whether a mod's manifest says format 1, the layout whose engine/ and worlds/ folders mount over the game's. A
// folder without a manifest is such a layout too (the tests' and the studio's bare folders).
bool isOverlayModManifest(const std::filesystem::path &manifestPath)
{
    std::error_code error;

    if (!std::filesystem::is_regular_file(manifestPath, error))
    {
        return true;
    }

    try
    {
        const YAML::Node root = YAML::LoadFile(manifestPath.string());
        return root.IsMap() && root["format"] && root["format"].IsScalar() && root["format"].Scalar() == "1";
    }
    catch (const std::exception &)
    {
        return false;
    }
}

// Content mods' private folders are read below this virtual folder and nowhere else. No game folder has this name.
constexpr const char *PrivateModMountRoot = "@mods";

bool isPrivateModVirtualPath(const std::string &normalizedPath)
{
    const std::string lowered = toLowerAscii(normalizedPath);
    return lowered == PrivateModMountRoot || lowered.starts_with(std::string(PrivateModMountRoot) + "/");
}

// A path inside a mod's folder: relative, forward slashes, no empty, `.` or `..` part.
bool isContainedRelativePath(const std::string &path)
{
    if (path.empty() || path.front() == '/' || path.back() == '/' || path.find_first_of("\\:") != std::string::npos)
    {
        return false;
    }

    std::istringstream parts(path);
    std::string part;

    while (std::getline(parts, part, '/'))
    {
        if (part.empty() || part == "." || part == "..")
        {
            return false;
        }
    }

    return true;
}

// Whether `relativePath` below `root` is reached without passing a link; `isFile` says what it must be.
bool isPlainPathBelow(const std::filesystem::path &root, const std::string &relativePath, bool isFile)
{
    std::filesystem::path path = root;
    std::istringstream parts(relativePath);
    std::string part;
    std::error_code error;

    while (std::getline(parts, part, '/'))
    {
        path /= part;

        if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, error)))
        {
            return false;
        }
    }

    return isFile ? std::filesystem::is_regular_file(path, error) : std::filesystem::is_directory(path, error);
}

// The files the content mods may be read at: the lower case virtual path of each to the path as the mod spells it.
// False with the reason when a mod's folder or one of its declared files breaks the rules of a private folder.
bool collectPrivateModFiles(
    const InstalledContentOptions &options,
    std::unordered_map<std::string, std::string> &files,
    std::string &errorMessage)
{
    files.clear();
    std::unordered_set<std::string> ids;

    for (const PrivateModRoot &mod : options.privateMods)
    {
        const std::filesystem::path &parent = mod.parentDirectory.empty() ? options.modsRoot : mod.parentDirectory;
        const std::filesystem::path root = parent / mod.id;
        const std::string prefix = std::string(PrivateModMountRoot) + "/" + mod.id + "/";
        std::error_code error;
        const bool plainId = !mod.id.empty() && std::all_of(mod.id.begin(), mod.id.end(),
            [](char character)
            {
                return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9')
                    || character == '_';
            });

        if (parent.empty() || !plainId || !ids.insert(mod.id).second
            || std::filesystem::is_symlink(std::filesystem::symlink_status(root, error))
            || !std::filesystem::is_directory(root, error))
        {
            errorMessage = "content mod " + mod.id + " is not a folder of its own in " + utf8String(parent);
            return false;
        }

        if (std::find(options.namedMods.begin(), options.namedMods.end(), mod.id) != options.namedMods.end())
        {
            errorMessage = "content mod " + mod.id + " is also listed as a mod mounted over the game's files";
            return false;
        }

        for (const char *pReplacementFolder : {EngineDevelopmentRootName, WorldsDevelopmentRootName})
        {
            if (std::filesystem::exists(std::filesystem::symlink_status(root / pReplacementFolder, error)))
            {
                errorMessage = "content mod " + mod.id + " holds the folder " + pReplacementFolder
                    + "/: a format 2 mod replaces no game file";
                return false;
            }
        }

        size_t modFileCount = 0;
        uintmax_t modByteCount = 0;
        const auto addFile = [&](const std::string &relativePath)
        {
            const std::string lowered = toLowerAscii(relativePath);

            if (!isContainedRelativePath(relativePath) || lowered.starts_with("engine/")
                || lowered.starts_with("worlds/"))
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " is no path of its own inside the mod";
                return false;
            }

            // The installer's rules (ModFileRules.h) hold for every file served, however the folder came to be.
            if (!isAllowedModFile(relativePath))
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " is no file type a mod may hold";
                return false;
            }

            if (!isPlainPathBelow(root, relativePath, true))
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " is missing, or is or lies behind a link";
                return false;
            }

            std::error_code sizeError;
            const uintmax_t fileSize = std::filesystem::file_size(root / relativePath, sizeError);

            if (sizeError)
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " cannot be read: "
                    + sizeError.message();
                return false;
            }

            if (const uintmax_t limit = modFileSizeLimit(relativePath); fileSize > limit)
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " is larger than "
                    + std::to_string(limit / (1024 * 1024)) + " MiB";
                return false;
            }

            modByteCount += fileSize;

            if (modByteCount > ModTotalSizeLimit)
            {
                errorMessage = "content mod " + mod.id + ": its files are larger than "
                    + std::to_string(ModTotalSizeLimit / (1024 * 1024)) + " MiB together";
                return false;
            }

            // The folder's cap: what ships is counted where the mod is read (contentModFolderFileProblem).
            if (++modFileCount > ModFolderFileCountLimit)
            {
                errorMessage = "content mod " + mod.id + ": it holds more than "
                    + std::to_string(ModFolderFileCountLimit) + " files";
                return false;
            }

            if (!files.emplace(prefix + lowered, prefix + relativePath).second)
            {
                errorMessage = "content mod " + mod.id + ": " + relativePath + " is declared twice (names are compared "
                    "without case)";
                return false;
            }

            return true;
        };

        for (const std::string &file : mod.files)
        {
            if (!addFile(file))
            {
                return false;
            }
        }

        for (const std::string &directory : mod.directories)
        {
            if (!isContainedRelativePath(directory))
            {
                errorMessage = "content mod " + mod.id + ": " + directory + " is no folder inside the mod";
                return false;
            }

            // A mod without assets has no such folder.
            if (!std::filesystem::exists(std::filesystem::symlink_status(root / directory, error)))
            {
                continue;
            }

            if (!isPlainPathBelow(root, directory, false))
            {
                errorMessage = "content mod " + mod.id + ": " + directory + " is no folder, or is or lies behind a link";
                return false;
            }

            std::vector<std::string> found;

            for (std::filesystem::recursive_directory_iterator entry(root / directory, error), end;
                 !error && entry != end; entry.increment(error))
            {
                std::error_code typeError;

                if (entry->is_symlink(typeError))
                {
                    errorMessage = "content mod " + mod.id + ": " + utf8String(entry->path().lexically_relative(root))
                        + " is a link";
                    return false;
                }

                if (entry->is_regular_file(typeError))
                {
                    found.push_back(utf8String(entry->path().lexically_relative(root).generic_u8string()));
                }
            }

            std::sort(found.begin(), found.end());

            for (const std::string &file : found)
            {
                if (!addFile(file))
                {
                    return false;
                }
            }
        }
    }

    return true;
}

bool legacyDirectoryExistsForTier(
    const std::filesystem::path &assetRoot,
    const std::string &legacyDirectoryName,
    AssetScaleTier assetScaleTier)
{
    if (assetScaleTier == AssetScaleTier::X1)
    {
        return true;
    }

    const std::filesystem::path legacyPath(legacyDirectoryName);
    const std::filesystem::path parentPath = legacyPath.parent_path();
    const std::string scaledDirectoryName =
        legacyPath.filename().string() + assetScaleTierDirectorySuffix(assetScaleTier);
    const std::filesystem::path scaledLegacyPath =
        parentPath.empty() ? std::filesystem::path(scaledDirectoryName) : parentPath / scaledDirectoryName;

    return std::filesystem::is_directory(assetRoot / scaledLegacyPath);
}

struct PhysicsFsListDeleter
{
    void operator()(char **pList) const
    {
        if (pList != nullptr)
        {
            PHYSFS_freeList(pList);
        }
    }
};

bool initializePhysicsFs(const std::filesystem::path &basePath)
{
#if defined(__ANDROID__)
    PHYSFS_AndroidInit androidInit = {};
    androidInit.jnienv = SDL_GetAndroidJNIEnv();
    androidInit.context = SDL_GetAndroidActivity();

    if (androidInit.jnienv == nullptr || androidInit.context == nullptr)
    {
        std::cerr << "PHYSFS_init failed: Android JNI environment or activity is unavailable\n";
        return false;
    }

    return PHYSFS_init(reinterpret_cast<const char *>(&androidInit)) != 0;
#else
    return PHYSFS_init(basePath.string().c_str()) != 0;
#endif
}
}

struct AssetFileSystem::LookupCache
{
    struct Name
    {
        std::string spelling;
        bool ambiguous = false;
    };
    std::mutex mutex;
    std::unordered_map<std::string, std::unordered_map<std::string, Name>> directories;
    std::unordered_map<std::string, std::optional<std::string>> files;
    // enumerate() results by virtual directory: a mounted directory lists through every mount and alias, which
    // costs milliseconds for the large merged ones (icons, bitmaps, sprites).
    std::unordered_map<std::string, std::vector<std::string>> listings;
};

std::optional<std::string> AssetFileSystem::findCaseInsensitiveVirtualPath(const std::string &virtualPath) const
{
    const std::filesystem::path path(virtualPath);
    const std::string parent = path.parent_path().generic_string();
    const std::string name = toLowerAscii(path.filename().string());
    if (name.empty())
    {
        return std::nullopt;
    }
    const std::string directory = parent.empty() ? "." : parent;
    std::lock_guard lock(m_pLookupCache->mutex);
    auto [entry, inserted] = m_pLookupCache->directories.try_emplace(directory);
    if (inserted)
    {
        char **pEntries = PHYSFS_enumerateFiles(directory.c_str());
        std::unique_ptr<char *, PhysicsFsListDeleter> pList(pEntries);
        if (pEntries != nullptr)
        {
            for (char **pEntry = pEntries; *pEntry != nullptr; ++pEntry)
            {
                auto [file, unique] = entry->second.try_emplace(toLowerAscii(*pEntry), LookupCache::Name{*pEntry});
                if (!unique && file->second.spelling != *pEntry)
                {
                    const auto origin = [&parent](const std::string &spelling)
                    {
                        const std::string path = parent.empty() ? spelling : parent + "/" + spelling;
                        const char *pRoot = PHYSFS_getRealDir(path.c_str());
                        return pRoot != nullptr ? std::string(pRoot) : std::string();
                    };
                    const std::string selectedRoot = origin(file->second.spelling);
                    const std::string candidateRoot = origin(*pEntry);
                    if (selectedRoot == candidateRoot)
                    {
                        std::cerr << "Ambiguous asset filename in " << selectedRoot << "/" << directory
                                  << ": " << *pEntry << '\n';
                        file->second.ambiguous = true;
                    }
                    else
                    {
                        const auto priority = [this](const std::string &root)
                        {
                            return std::find_if(m_searchMounts.begin(), m_searchMounts.end(),
                                [&root](const SearchMount &mount) { return mount.root.string() == root; });
                        };
                        if (priority(candidateRoot) < priority(selectedRoot))
                        {
                            file->second = {*pEntry, false};
                        }
                    }
                }
            }
        }
    }
    const auto file = entry->second.find(name);
    if (file == entry->second.end() || file->second.ambiguous)
    {
        return std::nullopt;
    }
    return parent.empty() ? file->second.spelling : parent + "/" + file->second.spelling;
}

void AssetFileSystem::refreshLookupCache() const
{
    std::lock_guard lock(m_pLookupCache->mutex);
    m_pLookupCache->directories.clear();
    m_pLookupCache->files.clear();
    m_pLookupCache->listings.clear();
    ++m_contentGeneration;
}

uint64_t AssetFileSystem::contentGeneration() const
{
    return m_contentGeneration;
}

AssetFileSystem::ArchiveReadCounters AssetFileSystem::archiveReadCounters()
{
    return ArchiveReadCounters{
        bufferedArchiveReadCalls.load(std::memory_order_relaxed),
        bufferedArchiveReadBytes.load(std::memory_order_relaxed),
        bufferedArchiveReadNanoseconds.load(std::memory_order_relaxed)};
}

AssetFileSystem::AssetFileSystem()
    : m_isInitialized(false)
    , m_activeWorldId(DefaultActiveWorldId)
    , m_assetScaleTier(AssetScaleTier::X1)
    , m_assetScaleProfile(createUniformAssetScaleProfile(AssetScaleTier::X1))
    , m_androidApkAssetRoot(false)
    , m_pLookupCache(std::make_unique<LookupCache>())
{
}

AssetFileSystem::~AssetFileSystem()
{
    shutdown();
}

bool AssetFileSystem::initialize(
    const std::filesystem::path &basePath,
    const std::filesystem::path &assetRoot,
    AssetScaleTier assetScaleTier)
{
    return initialize(basePath, assetRoot, assetScaleTier, DefaultActiveWorldId);
}

bool AssetFileSystem::initialize(
    const std::filesystem::path &basePath,
    const std::filesystem::path &assetRoot,
    AssetScaleTier assetScaleTier,
    const std::string &activeWorldId)
{
    return initialize(
        basePath,
        assetRoot,
        assetScaleTier,
        createUniformAssetScaleProfile(assetScaleTier),
        activeWorldId);
}

bool AssetFileSystem::initialize(
    const std::filesystem::path &basePath,
    const std::filesystem::path &assetRoot,
    AssetScaleTier assetScaleTier,
    const AssetScaleProfile &assetScaleProfile,
    const std::string &activeWorldId)
{
    return initialize(basePath, assetRoot, assetScaleTier, assetScaleProfile, activeWorldId, {});
}

bool AssetFileSystem::initialize(
    const std::filesystem::path &basePath,
    const std::filesystem::path &assetRoot,
    AssetScaleTier assetScaleTier,
    const AssetScaleProfile &assetScaleProfile,
    const std::string &activeWorldId,
    const InstalledContentOptions &installedContentOptions)
{
    shutdown();

    if (!initializePhysicsFs(basePath))
    {
        std::cerr << "PHYSFS_init failed: " << PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode()) << '\n';
        return false;
    }

    // Asset trees contain no symbolic links. With links disallowed PhysFS would lstat every entry of a directory it
    // lists, only to filter them out: about 7 microseconds an entry, 0.25 s for the large merged directories.
    PHYSFS_permitSymbolicLinks(1);

    m_isInitialized = true;
    m_basePath = basePath;
    m_assetScaleTier = assetScaleTier;
    m_assetScaleProfile = assetScaleProfile;
    m_installedContentOptions = installedContentOptions;
    m_activeWorldId = normalizePackageId(activeWorldId, DefaultActiveWorldId);

    const bool androidApkAssetRoot = isAndroidApkAssetRoot(assetRoot);
    const bool packagedAssetRoot = androidApkAssetRoot || isPackagedAssetRoot(assetRoot);
    m_unmountedWorldIds.clear();

    // Worlds mounted only on request (world.yml `mount: on_request`) live in development roots; a release ships none.
    if (!packagedAssetRoot)
    {
        std::vector<std::filesystem::path> developmentRoots = {assetRoot};
        developmentRoots.insert(developmentRoots.end(), m_installedContentOptions.extraMountRoots.begin(),
            m_installedContentOptions.extraMountRoots.end());
        std::vector<std::string> requestedWorlds;

        for (const std::string &worldId : m_installedContentOptions.requestedWorlds)
        {
            requestedWorlds.push_back(normalizePackageId(worldId, worldId));
        }

        m_unmountedWorldIds = collectUnmountedWorldIds(developmentRoots, requestedWorlds, m_activeWorldId);
    }

    if (!packagedAssetRoot && !validateTierDirectories(assetRoot))
    {
        shutdown();
        return false;
    }

    if (androidApkAssetRoot)
    {
        if (!mountAndroidApkAssetRoot(m_activeWorldId))
        {
            shutdown();
            return false;
        }

        if (!validateTierDirectoriesInMountedPackages())
        {
            shutdown();
            return false;
        }
    }
    else if (packagedAssetRoot)
    {
        if (!mountPackagedAssetRoot(assetRoot, m_activeWorldId))
        {
            shutdown();
            return false;
        }

        if (!validateTierDirectoriesInMountedPackages())
        {
            shutdown();
            return false;
        }

        // The named mods behind the loose folders: a player's own loose file still wins.
        if (!mountLanguagePack(true) || !mountNamedMods(true) || !mountMods(m_installedContentOptions.modsRoot))
        {
            shutdown();
            return false;
        }
    }
    else
    {
        if (!mountSearchRoot(assetRoot, true))
        {
            shutdown();
            return false;
        }

        if (!mountDevelopmentPackageRoots(assetRoot, m_activeWorldId))
        {
            shutdown();
            return false;
        }

        // Named mods behind the extra mount: a map build played from its folder wins over an installed mod.
        if (!mountNamedMods(false))
        {
            shutdown();
            return false;
        }

        // Mounted last is found first: the first folder given goes last.
        for (auto extraRoot = m_installedContentOptions.extraMountRoots.rbegin();
             extraRoot != m_installedContentOptions.extraMountRoots.rend(); ++extraRoot)
        {
            if (!mountExtraDevelopmentRoot(*extraRoot))
            {
                shutdown();
                return false;
            }
        }
    }

    // Mods mount after the pack in a release (a player's mod still wins); Android and development roots have no mods.
    if (!packagedAssetRoot || androidApkAssetRoot)
    {
        if (!mountLanguagePack(packagedAssetRoot))
        {
            shutdown();
            return false;
        }
    }

    if (!mountPrivateMods())
    {
        shutdown();
        return false;
    }

    if (!loadIconPackagePolicy())
    {
        shutdown();
        return false;
    }

    m_developmentRoot = assetRoot;
    return true;
}

bool AssetFileSystem::switchActiveWorld(const std::string &activeWorldId)
{
    if (!isInitialized())
    {
        return false;
    }

    const std::filesystem::path basePath = m_basePath;
    const std::filesystem::path assetRoot = m_developmentRoot;
    const AssetScaleTier assetScaleTier = m_assetScaleTier;
    const AssetScaleProfile assetScaleProfile = m_assetScaleProfile;
    const InstalledContentOptions installedContentOptions = m_installedContentOptions;

    return initialize(basePath, assetRoot, assetScaleTier, assetScaleProfile, activeWorldId, installedContentOptions);
}

void AssetFileSystem::setMountProgressCallback(MountProgressCallback callback)
{
    m_mountProgressCallback = std::move(callback);
}

bool AssetFileSystem::setNamedMods(const std::vector<std::string> &modIds)
{
    if (!isInitialized())
    {
        return false;
    }

    if (modIds == m_installedContentOptions.namedMods)
    {
        return true;
    }

    // A content mod (format 2) is refused before anything is mounted again: the mounts stay as they are.
    for (const std::string &modId : modIds)
    {
        if (!isOverlayModManifest(m_installedContentOptions.modsRoot / modId / "mod.yml"))
        {
            std::cerr << "Mods: named mod " << modId << " is not a format 1 mod: its folder is not mounted over the "
                      << "game's files\n";
            return false;
        }
    }

    const std::filesystem::path basePath = m_basePath;
    const std::filesystem::path assetRoot = m_developmentRoot;
    const AssetScaleTier assetScaleTier = m_assetScaleTier;
    const AssetScaleProfile assetScaleProfile = m_assetScaleProfile;
    const std::string activeWorldId = m_activeWorldId;
    InstalledContentOptions installedContentOptions = m_installedContentOptions;
    installedContentOptions.namedMods = modIds;

    return initialize(basePath, assetRoot, assetScaleTier, assetScaleProfile, activeWorldId, installedContentOptions);
}

bool AssetFileSystem::setPrivateMods(const std::vector<PrivateModRoot> &mods)
{
    if (!isInitialized())
    {
        return false;
    }

    if (mods == m_installedContentOptions.privateMods)
    {
        return true;
    }

    InstalledContentOptions installedContentOptions = m_installedContentOptions;
    installedContentOptions.privateMods = mods;
    std::unordered_map<std::string, std::string> files;
    std::string error;

    // Checked before anything is mounted again, so that a refusal leaves the mounts as they are.
    if (!collectPrivateModFiles(installedContentOptions, files, error))
    {
        std::cerr << "Mods: " << error << '\n';
        return false;
    }

    const std::filesystem::path basePath = m_basePath;
    const std::filesystem::path assetRoot = m_developmentRoot;
    const AssetScaleTier assetScaleTier = m_assetScaleTier;
    const AssetScaleProfile assetScaleProfile = m_assetScaleProfile;
    const std::string activeWorldId = m_activeWorldId;

    return initialize(basePath, assetRoot, assetScaleTier, assetScaleProfile, activeWorldId, installedContentOptions);
}

std::string AssetFileSystem::privateModPath(const std::string &modId, const std::string &relativePath)
{
    return std::string(PrivateModMountRoot) + "/" + modId + "/" + relativePath;
}

std::vector<std::string> AssetFileSystem::privateModFiles(const std::string &modId) const
{
    const std::string prefix = privateModPath(modId, {});
    std::vector<std::string> files;

    for (const auto &[key, path] : m_privateModFiles)
    {
        if (path.starts_with(prefix))
        {
            files.push_back(path.substr(prefix.size()));
        }
    }

    std::sort(files.begin(), files.end());
    return files;
}

std::optional<std::vector<uint8_t>> AssetFileSystem::readPrivateModFile(
    const std::string &modId,
    const std::string &relativePath) const
{
    const auto file = m_privateModFiles.find(toLowerAscii(privateModPath(modId, relativePath)));

    if (!isInitialized() || file == m_privateModFiles.end())
    {
        return std::nullopt;
    }

    const std::unique_ptr<AssetReadStream> pStream = openResolvedReadStream(file->second);
    const int64_t length = pStream ? pStream->length() : -1;

    if (length < 0)
    {
        return std::nullopt;
    }

    std::vector<uint8_t> contents(static_cast<size_t>(length));

    if (pStream->read(contents.data(), contents.size()) != length)
    {
        return std::nullopt;
    }

    return contents;
}

std::vector<std::string> AssetFileSystem::privateModIconPaths(const std::string &fileName) const
{
    const auto icon = m_privateModIcons.find(toLowerAscii(fileName));
    return icon != m_privateModIcons.end() ? icon->second : std::vector<std::string>();
}

std::vector<std::string> AssetFileSystem::privateModTexturePaths(const std::string &fileName) const
{
    const auto texture = m_privateModTextures.find(toLowerAscii(fileName));
    return texture != m_privateModTextures.end() ? texture->second : std::vector<std::string>();
}

bool AssetFileSystem::mountPrivateMods()
{
    m_privateModFiles.clear();
    m_privateModIcons.clear();
    m_privateModTextures.clear();
    m_privateModOverlay.clear();

    if (m_installedContentOptions.privateMods.empty())
    {
        return true;
    }

    std::string error;

    if (!collectPrivateModFiles(m_installedContentOptions, m_privateModFiles, error))
    {
        m_privateModFiles.clear();
        std::cerr << "Mods: " << error << '\n';
        return false;
    }

    for (const PrivateModRoot &mod : m_installedContentOptions.privateMods)
    {
        // Behind every other mount, at a folder of its own: nothing here is found for a game file's path.
        const std::filesystem::path &parent = mod.parentDirectory.empty()
            ? m_installedContentOptions.modsRoot : mod.parentDirectory;
        if (!mountSearchRootAt(parent / mod.id,
                std::string("/") + PrivateModMountRoot + "/" + mod.id, true, {}, false, true))
        {
            return false;
        }

        const std::vector<std::string> files = privateModFiles(mod.id);
        if (mod.parentDirectory.empty())
        {
            std::cout << "Mods: " << mod.id << ": private content folder, " << files.size()
                      << (files.size() == 1 ? " file\n" : " files\n");
        }

        // Mod face textures have one master tier. The mobile overlay supplies the half-size cook.
        for (const char *pFolder : {"assets/icons_x2/", "assets/icons/", "assets/textures_x4/"})
        {
            for (const std::string &file : files)
            {
                const std::string lowered = toLowerAscii(file);

                if (lowered.starts_with(pFolder) && lowered.find('/', std::strlen(pFolder)) == std::string::npos)
                {
                    auto &index = lowered.starts_with("assets/icons") ? m_privateModIcons : m_privateModTextures;
                    index[lowered.substr(std::strlen(pFolder))].push_back(privateModPath(mod.id, file));
                }
            }
        }

        // A mobile overlay file without a desktop counterpart is never selected.
        if (m_installedContentOptions.contentModAndroidOverlay)
        {
            const std::string overlayFolder = std::string(ModAndroidOverlayFolder) + "/assets/";

            for (const std::string &file : files)
            {
                const std::string lowered = toLowerAscii(file);

                if (!lowered.starts_with("assets/") || !lowered.ends_with(".oytex"))
                {
                    continue;
                }

                const std::string mobile = overlayFolder + modMobileTexturePath(lowered.substr(7));
                const auto counterpart = m_privateModFiles.find(toLowerAscii(privateModPath(mod.id, mobile)));
                if (counterpart != m_privateModFiles.end())
                {
                    m_privateModOverlay[toLowerAscii(privateModPath(mod.id, file))] = counterpart->second;
                }
            }
        }
    }

    return true;
}

const InstalledContentOptions &AssetFileSystem::installedContentOptions() const
{
    return m_installedContentOptions;
}

bool AssetFileSystem::mountDevelopmentRoot(const std::filesystem::path &assetRoot)
{
    if (isAndroidApkAssetRoot(assetRoot))
    {
        if (!mountAndroidApkAssetRoot(DefaultActiveWorldId))
        {
            return false;
        }

        m_activeWorldId = DefaultActiveWorldId;
        m_developmentRoot = assetRoot;
        return true;
    }

    if (isPackagedAssetRoot(assetRoot))
    {
        if (!mountPackagedAssetRoot(assetRoot, DefaultActiveWorldId))
        {
            return false;
        }

        m_activeWorldId = DefaultActiveWorldId;
        m_developmentRoot = assetRoot;
        return true;
    }

    if (!mountSearchRoot(assetRoot, true))
    {
        return false;
    }

    m_activeWorldId = DefaultActiveWorldId;

    if (!mountDevelopmentPackageRoots(assetRoot, m_activeWorldId))
    {
        return false;
    }

    m_developmentRoot = assetRoot;
    return true;
}

bool AssetFileSystem::mountDevelopmentPackageRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    const std::string normalizedWorldId = normalizePackageId(activeWorldId, DefaultActiveWorldId);
    const std::filesystem::path engineRoot = assetRoot / EngineDevelopmentRootName;
    const std::filesystem::path activeWorldRoot = assetRoot / WorldsDevelopmentRootName / normalizedWorldId;

    if (std::filesystem::exists(engineRoot) && !mountSearchRoot(engineRoot, false))
    {
        return false;
    }

    if (std::filesystem::exists(activeWorldRoot) && !mountSearchRoot(activeWorldRoot, false))
    {
        return false;
    }

    if (!mountMergedWorldMapRuntimeRoots(assetRoot, normalizedWorldId))
    {
        return false;
    }

    if (!mountMergedWorldPackageRoots(assetRoot, normalizedWorldId, SpritesDirectoryName))
    {
        return false;
    }

    if (!validateMergedIconRoots(assetRoot))
    {
        return false;
    }

    if (!mountMergedWorldIconRoots(assetRoot, normalizedWorldId))
    {
        return false;
    }

    if (!validateMergedAudioRoots(assetRoot))
    {
        return false;
    }

    if (!mountMergedWorldAudioRoots(assetRoot, normalizedWorldId))
    {
        return false;
    }

    if (!validateMergedMusicRoots(assetRoot))
    {
        return false;
    }

    if (!mountMergedWorldMusicRoots(assetRoot, normalizedWorldId))
    {
        return false;
    }

    if (!mountMergedWorldVideoRoots(assetRoot, normalizedWorldId))
    {
        return false;
    }

    return true;
}

bool AssetFileSystem::mountExtraDevelopmentRoot(const std::filesystem::path &extraRoot)
{
    if (extraRoot.empty())
    {
        return true;
    }

    std::error_code error;

    if (!std::filesystem::is_directory(extraRoot, error))
    {
        std::cerr << "Extra mount is not a directory: " << extraRoot << '\n';
        return false;
    }

    return mountDevelopmentOverlayRoot(extraRoot);
}

bool AssetFileSystem::mountDevelopmentOverlayRoot(const std::filesystem::path &extraRoot)
{
    std::error_code error;

    // The same places a development root's files are read from, each in front of the root's own: the folder itself,
    // its engine and active world packages, and the map folders of every world merged by name. The active world's
    // are mounted last, so they are found first.
    if (!mountSearchRoot(extraRoot, false))
    {
        return false;
    }

    const std::filesystem::path engineRoot = extraRoot / EngineDevelopmentRootName;
    const std::filesystem::path worldsRoot = extraRoot / WorldsDevelopmentRootName;
    const std::filesystem::path activeWorldRoot = worldsRoot / m_activeWorldId;
    std::vector<std::filesystem::path> worldRoots;

    for (std::filesystem::directory_iterator entry(worldsRoot, error), end; !error && entry != end;
         entry.increment(error))
    {
        std::error_code typeError;

        if (entry->is_directory(typeError) && entry->path() != activeWorldRoot
            && !isUnmountedWorld(m_unmountedWorldIds, entry->path()))
        {
            worldRoots.push_back(entry->path());
        }
    }

    std::sort(worldRoots.begin(), worldRoots.end());

    if (std::filesystem::is_directory(engineRoot, error) && !mountSearchRoot(engineRoot, false))
    {
        return false;
    }

    if (std::filesystem::is_directory(activeWorldRoot, error))
    {
        if (!mountSearchRoot(activeWorldRoot, false))
        {
            return false;
        }

        worldRoots.push_back(activeWorldRoot);
    }

    const AssetScaleTier textureTier = assetScaleTierForCategory(m_assetScaleProfile, AssetScaleCategory::Textures);
    std::vector<std::string> mergedDirectoryNames = {MapsDirectoryName, EventsDirectoryName, TexturesDirectoryName};

    if (textureTier != AssetScaleTier::X1)
    {
        mergedDirectoryNames.push_back(TexturesDirectoryName + assetScaleTierDirectorySuffix(textureTier));
        mergedDirectoryNames.push_back(SurfaceMaterialsDirectoryName + assetScaleTierDirectorySuffix(textureTier));
    }

    for (const std::filesystem::path &worldRoot : worldRoots)
    {
        for (const std::string &directoryName : mergedDirectoryNames)
        {
            const std::filesystem::path packageRoot = worldRoot / directoryName;

            if (std::filesystem::is_directory(packageRoot, error)
                && !mountSearchRootAt(packageRoot, "/" + directoryName, false))
            {
                return false;
            }
        }
    }

    return true;
}

bool AssetFileSystem::isPackagedAssetRoot(const std::filesystem::path &assetRoot) const
{
    if (isZipArchivePath(assetRoot))
    {
        return true;
    }

    if (!std::filesystem::is_directory(assetRoot))
    {
        return false;
    }

    return isZipArchivePath(assetRoot / SingleAssetPackageName)
        || std::filesystem::is_regular_file(assetRoot / AssetPackIndexFileName);
}

bool AssetFileSystem::isAndroidApkAssetRoot(const std::filesystem::path &assetRoot) const
{
#if defined(__ANDROID__)
    return normalizeVirtualPath(assetRoot.generic_string()) == "assets"
        || assetRoot.filename() == "assets";
#else
    (void)assetRoot;
    return false;
#endif
}

bool AssetFileSystem::mountAndroidApkAssetRoot(const std::string &activeWorldId)
{
#if defined(__ANDROID__)
    if (!isInitialized())
    {
        return false;
    }

    const char *pApkPath = PHYSFS_getBaseDir();

    if (pApkPath == nullptr || pApkPath[0] == '\0')
    {
        std::cerr << "PHYSFS_getBaseDir returned no Android APK path\n";
        return false;
    }

    if (!std::filesystem::exists(pApkPath))
    {
        std::cerr << "Android APK path does not exist: " << pApkPath << '\n';
        return false;
    }

    // The APK itself stays mounted for its own files (licenses); content comes from the packs stored inside it.
    if (!PHYSFS_mount(pApkPath, "/", 1))
    {
        std::cerr << "PHYSFS_mount failed for Android APK " << pApkPath << ": "
                  << PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode()) << '\n';
        return false;
    }

    refreshLookupCache();
    SearchMount searchMount;
    searchMount.root = pApkPath;
    searchMount.mountPoint = "";
    searchMount.archive = true;
    m_searchMounts.push_back(searchMount);
    m_activeWorldId = normalizePackageId(activeWorldId, DefaultActiveWorldId);
    m_androidApkAssetRoot = true;

    const std::string apkAssets = "assets/";
    std::string error;
    std::optional<AssetPackIndex> index;

    if (PHYSFS_File *pIndexFile = PHYSFS_openRead((apkAssets + AssetPackIndexFileName).c_str()))
    {
        std::string text(size_t(std::max<PHYSFS_sint64>(PHYSFS_fileLength(pIndexFile), 0)), '\0');
        const bool complete = PHYSFS_readBytes(pIndexFile, text.data(), text.size()) == PHYSFS_sint64(text.size());
        PHYSFS_close(pIndexFile);
        index = complete ? parseAssetPackIndex(text, error) : std::nullopt;
    }

    if (!index)
    {
        std::cerr << "The APK carries no usable content index: " << error << '\n';
        return false;
    }

    const std::string storeRoot = apkAssets + index->store + "/";
    const bool mounted = mountContentPacks(
        *index,
        m_activeWorldId,
        [this, &storeRoot, pApkPath](const AssetPackRecord &pack, bool appendToPath)
        {
            // Packs are stored uncompressed in the APK (noCompress "zip"), so PhysicsFS reads them in place.
            const std::string path = storeRoot + pack.file;

            // The APK ships no language packs: a language's packs are downloaded into app storage.
            if (!pack.language.empty() && !PHYSFS_exists(path.c_str()))
            {
                m_languagePacksMissing = true;
                return true;
            }

            PHYSFS_File *pPackFile = PHYSFS_openRead(path.c_str());

            if (pPackFile == nullptr || PHYSFS_fileLength(pPackFile) != PHYSFS_sint64(pack.size))
            {
                std::cerr << "Missing or damaged content pack in the APK: " << path << '\n';
                PHYSFS_close(pPackFile);
                return false;
            }

            const std::string mountName = std::string(pApkPath) + "/" + path;

            if (!PHYSFS_mountHandle(pPackFile, mountName.c_str(), pack.mount.c_str(), appendToPath ? 1 : 0))
            {
                std::cerr << "PHYSFS_mountHandle failed for " << path << ": "
                          << PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode()) << '\n';
                PHYSFS_close(pPackFile);
                return false;
            }

            SearchMount packMount;
            packMount.root = mountName;
            packMount.mountPoint = normalizeVirtualPath(pack.mount);
            packMount.packageMountPoint = packageMountFolder(pack.package);
            packMount.archive = true;
            packMount.languagePack = !pack.language.empty();
            recordSearchMount(std::move(packMount), appendToPath);
            return true;
        });

    if (!mounted)
    {
        return false;
    }

    std::cout << "Mounted " << index->packs.size() << " content packs from the Android APK: " << pApkPath << '\n';
    return true;
#else
    (void)activeWorldId;
    return false;
#endif
}

bool AssetFileSystem::mountPackagedAssetRoot(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    if (isZipArchivePath(assetRoot))
    {
        return mountSearchRoot(assetRoot, true);
    }

    if (!std::filesystem::is_directory(assetRoot))
    {
        std::cerr << "Packaged asset root does not exist: " << assetRoot << '\n';
        return false;
    }

    if (std::filesystem::exists(assetRoot / SingleAssetPackageName))
    {
        return mountPackageArchiveIfPresent(assetRoot / SingleAssetPackageName, true);
    }

    std::string error;
    const std::optional<AssetPackIndex> index = loadAssetPackIndex(assetRoot / AssetPackIndexFileName, error);
    const std::filesystem::path storeRoot = assetRoot / (index ? index->store : std::string());

    // Kept modified packs have sizes of their own; only a missing one still makes the content unusable.
    if (!index
        || !(m_installedContentOptions.acceptModifiedPacks ? assetPackFilesExist(*index, storeRoot, error)
                                                           : validateAssetPackFiles(*index, storeRoot, error)))
    {
        std::cerr << "Installed content is unusable (" << error << "); reinstall or verify the game files.\n";
        return false;
    }

    m_missingLanguageBytes.clear();

    for (const std::string &language : assetPackLanguages(*index))
    {
        m_missingLanguageBytes.emplace_back(language, Engine::missingLanguagePackBytes(*index, storeRoot, language));
    }

    // The archives are opened one at a time on the card's controller, and that is the part of the start a player can see
    // the screen during - the splash is already up, so it should say how far along this is instead of holding still.
    std::size_t openedArchives = 0;
    const std::size_t totalArchives = index->packs.size();

    return mountContentPacks(
        *index,
        activeWorldId,
        [this, &storeRoot, &openedArchives, totalArchives](const AssetPackRecord &pack, bool appendToPath)
        {
            const std::string packageMount = "/" + packageMountFolder(pack.package);
            std::error_code fileError;

            // A language's packs are optional: downloaded only once the player chooses it.
            if (!pack.language.empty() && !std::filesystem::is_regular_file(storeRoot / pack.file, fileError))
            {
                std::cout << "Language pack not installed: " << pack.id << '\n';
                m_languagePacksMissing = true;
                ++openedArchives;
                return true;
            }

            const bool mounted = mountSearchRootAt(storeRoot / pack.file, pack.mount, appendToPath, packageMount,
                                                   !pack.language.empty());

            ++openedArchives;

            // Every fourth archive: reporting each one costs a redraw each, and nothing on that screen changes faster
            // than a person reads it.
            if (m_mountProgressCallback && (0 == (openedArchives % 4) || openedArchives == totalArchives))
            {
                m_mountProgressCallback(openedArchives, totalArchives);
            }

            return mounted;
        });
}

bool AssetFileSystem::mountContentPacks(
    const AssetPackIndex &index,
    const std::string &activeWorldId,
    const std::function<bool(const AssetPackRecord &, bool appendToPath)> &mountPack)
{
    const std::string normalizedWorldId = normalizePackageId(activeWorldId, DefaultActiveWorldId);

    // The worlds this installation has, whatever is mounted this session: a page that offers a trip to another world
    // asks this, not whether that world's archives happen to be open. mountContentPacks mounts the active world's packs
    // only, so mounted and installed are different questions and only the index knows the second one.
    m_installedWorldIds.clear();

    for (const AssetPackRecord &pack : index.packs)
    {
        if (!pack.language.empty() || pack.package.empty() || pack.package == "engine")
        {
            continue;
        }

        if (std::find(m_installedWorldIds.begin(), m_installedWorldIds.end(), pack.package) == m_installedWorldIds.end())
        {
            m_installedWorldIds.push_back(pack.package);
        }
    }

    // Opening an archive is one open() plus a central-directory read on the card's controller, and for a pack holding a
    // gigabyte of textures that is seconds, not milliseconds. The start used to report one total for all of them, which
    // named no culprit; this names each pack and what it cost, so the next start says which four are the thirty
    // seconds. Cheap on its own and cheap to leave on: sixty-five lines go through the buffered sink in one write each.
    // Not const: the lambda carries a running total across calls, so its operator() has to be mutable, and a mutable
    // lambda cannot be called through a const object.
    auto mountTimed = [&mountPack, runningMilliseconds = 0LL](const AssetPackRecord &pack,
                                                              bool appendToPath) mutable -> bool
    {
        const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        const bool mounted = mountPack(pack, appendToPath);
        const long long milliseconds =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
        runningMilliseconds += milliseconds;
        // total_ms is the running price of this mounting pass: the pairing with a [world] begin/end bracket says what
        // one world switch costs in pack opens, where a per-pack number leaves the reader adding sixty-five lines up.
        std::cout << "[mount] " << pack.id << " ms=" << milliseconds
                  << " total_ms=" << runningMilliseconds << '\n';
        return mounted;
    };

    // Packs of one package never overlap, so only the order between packages matters: the active world first (as a
    // single world archive was), then the worlds it borrows from, then the engine.
    //
    // A world's world.yml names the other worlds it borrows from (`dependencies:`), and a switch to such a world has
    // to mount those worlds' packs too. Before this only the active world's packs were opened and the other worlds
    // were mounted tables-only, so a manifest naming a dependency met "mounted content package 'xeen' requires
    // missing package 'mm6'" on the switch: the tables were refused and the session was left half switched (build
    // 208, a trip to Xeen). The active world's dependency closure is opened in full, ahead of the engine and the
    // other worlds' tables packs, so every package its manifest names is mounted and every file it borrows
    // resolves. Only the archives are opened, as for the active world's own packs: content is read on demand.
    std::vector<std::string> fullWorldIds;
    const auto parseWorldDependencies = [](const std::string &text)
    {
        std::vector<std::string> dependencies;
        const std::string key = "dependencies:";
        bool readingBlockList = false;
        std::size_t lineBegin = 0;

        while (lineBegin < text.size())
        {
            const std::size_t lineEnd = text.find('\n', lineBegin);
            std::string line = text.substr(lineBegin,
                lineEnd == std::string::npos ? std::string::npos : lineEnd - lineBegin);
            lineBegin = lineEnd == std::string::npos ? text.size() : lineEnd + 1;

            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }

            const std::size_t firstNonSpace = line.find_first_not_of(" \t");
            if (firstNonSpace == std::string::npos || line[firstNonSpace] == '#')
            {
                continue;
            }

            const std::string trimmed = line.substr(firstNonSpace);

            if (readingBlockList)
            {
                if (!trimmed.empty() && trimmed[0] == '-'
                    && (trimmed.size() == 1 || trimmed[1] == ' ' || trimmed[1] == '\t'))
                {
                    std::string item = trimmed.substr(1);
                    const std::size_t itemBegin = item.find_first_not_of(" \t\"'");
                    const std::size_t itemEnd = item.find_last_not_of(" \t\"'");
                    if (itemBegin != std::string::npos)
                    {
                        dependencies.push_back(item.substr(itemBegin, itemEnd - itemBegin + 1));
                    }
                    continue;
                }

                if (firstNonSpace == 0 || trimmed.find(':') != std::string::npos)
                {
                    readingBlockList = false;
                }
                else
                {
                    continue;
                }
            }

            if (trimmed.rfind(key, 0) != 0)
            {
                continue;
            }

            std::string rest = trimmed.substr(key.size());
            const std::size_t comment = rest.find('#');
            if (comment != std::string::npos)
            {
                rest.erase(comment);
            }

            const std::size_t open = rest.find('[');
            const std::size_t close = rest.find(']');
            if (open != std::string::npos && close != std::string::npos && close > open)
            {
                std::string body = rest.substr(open + 1, close - open - 1);
                std::size_t itemBegin = 0;
                while (itemBegin <= body.size())
                {
                    const std::size_t comma = body.find(',', itemBegin);
                    std::string item = body.substr(itemBegin,
                        comma == std::string::npos ? std::string::npos : comma - itemBegin);
                    const std::size_t begin = item.find_first_not_of(" \t\"'");
                    const std::size_t end = item.find_last_not_of(" \t\"'");
                    if (begin != std::string::npos)
                    {
                        dependencies.push_back(item.substr(begin, end - begin + 1));
                    }
                    if (comma == std::string::npos)
                    {
                        break;
                    }
                    itemBegin = comma + 1;
                }
            }
            else if (rest.find("[]") == std::string::npos)
            {
                readingBlockList = true;
            }
        }

        return dependencies;
    };

    const auto mountFullWorld = [&](const std::string &worldId, bool inFront) -> bool
    {
        if (std::find(fullWorldIds.begin(), fullWorldIds.end(), worldId) != fullWorldIds.end())
        {
            return true;
        }

        bool anyPack = false;
        for (const AssetPackRecord &pack : index.packs)
        {
            if (pack.language.empty() && pack.package == worldId && pack.package != "engine")
            {
                anyPack = true;
                if (!mountTimed(pack, !inFront))
                {
                    return false;
                }
            }
        }

        if (anyPack)
        {
            fullWorldIds.push_back(worldId);
        }
        return true;
    };

    std::vector<std::string> pendingWorlds = {normalizedWorldId};
    std::vector<std::string> visitedWorlds;

    while (!pendingWorlds.empty())
    {
        const std::string worldId = pendingWorlds.front();
        pendingWorlds.erase(pendingWorlds.begin());

        if (std::find(visitedWorlds.begin(), visitedWorlds.end(), worldId) != visitedWorlds.end())
        {
            continue;
        }
        visitedWorlds.push_back(worldId);

        if (!mountFullWorld(worldId, worldId == normalizedWorldId))
        {
            return false;
        }

        // A dependency that is not installed has no pack to open; loadWorldManifests names it in its refusal, which
        // is a message a player can act on by installing the world.
        const std::optional<std::string> worldYaml = readTextFile("worlds/" + worldId + "/world.yml");
        if (!worldYaml)
        {
            continue;
        }

        for (const std::string &dependency : parseWorldDependencies(*worldYaml))
        {
            const std::string normalizedDependency = normalizePackageId(dependency, "");
            if (normalizedDependency.empty() || normalizedDependency == "engine"
                || normalizedDependency == worldId
                || std::find(pendingWorlds.begin(), pendingWorlds.end(), normalizedDependency) != pendingWorlds.end())
            {
                continue;
            }
            pendingWorlds.push_back(normalizedDependency);
        }
    }

    // Only the engine's packs follow: they hold the tables, fonts and shaders every world needs. The other worlds'
    // archives used to be mounted here as well, for requests that name no package - 148 of the 213 archives on the
    // card, each one an open() plus a central-directory read on the card's controller, paid at every start for
    // content the session will not read. A save from another world switches the active world before it loads
    // (GameApplication::activateWorldForMap -> switchActiveWorld), which remounts with that world first, so the
    // packs it needs arrive then instead.
    for (const AssetPackRecord &pack : index.packs)
    {
        if (pack.language.empty() && pack.package == "engine" && pack.package != normalizedWorldId
            && !mountTimed(pack, true))
        {
            return false;
        }
    }

    // Every other installed world's tables pack. A pack that mounts its package root holds exactly that world's
    // world.yml, data_tables and events, and those are what the base tables are composed from: a world's towns
    // (town_portal_switch), its continents and their start maps (continent_settings, new_game_continents) and its map
    // rows (map_stats). Two pages offer a trip into a world whose maps, art and models stay closed - New Game's
    // continent cards and the Town Portal's chart - and without this pack a release showed one world on both (the
    // active world's), xeen's towns nowhere at all (2026-12-06). The trip itself opens the rest of that world
    // (GameApplication::activateWorldForMap -> switchActiveWorld). Marked tables-only, so a table this pack cannot
    // answer (a world's sounds live in its audio pack, its decorations in its models) is not asked of it.
    //
    // A world's map files come with it, without their baked light (the lighting packs are textures and the largest of
    // the maps ones): GameDataLoader::loadMapStats tells which world a map row belongs to by finding the file in
    // worlds/<id>/maps, and engine's map_stats rows carry no world id of their own - only the active world's folder
    // could be listed, so every other world's towns were the active world's as far as the chart knew, and a trip to
    // one loaded the wrong world's tables.
    m_tablesOnlyWorldIds.clear();

    for (const AssetPackRecord &pack : index.packs)
    {
        if (!pack.language.empty() || pack.package.empty() || pack.package == "engine"
            || std::find(fullWorldIds.begin(), fullWorldIds.end(), pack.package) != fullWorldIds.end())
        {
            continue;
        }

        // normalizeVirtualPath takes the leading slash off, so the comparison is made without it: against "/worlds/"
        // it never matched, and no other world's tables pack was ever mounted (the travel chart showed four pages,
        // 2026-12-06).
        const std::string mount = normalizeVirtualPath(pack.mount);
        const bool tablesPack = mount == "worlds/" + pack.package;
        const bool mapsPack = mount == "worlds/" + pack.package + "/maps"
            && pack.id.find(".maps.lighting.") == std::string::npos;

        if (!tablesPack && !mapsPack)
        {
            continue;
        }

        if (!mountTimed(pack, true))
        {
            return false;
        }

        if (tablesPack)
        {
            m_tablesOnlyWorldIds.push_back(pack.package);
        }
    }

    // Every other installed world's icon art, and the ui art of a world that contributes a Dimension Door screen.
    // The cross-world pages list every installed world (the Town Portal chart's six maps and their town marks, the
    // Web of Worlds' planet discs), and an icon request names the package whose pack holds it (engine/icons_x2,
    // worlds/mm9/icons_x2, worlds/xeen/icons_x2...), so a picture that only a world's own icon pack has (mm9's
    // tpchedian, xeen's tpcloudside/tpdarkside, hesper's hh_web_planet_*) was not found while that world's archives
    // stayed closed; xeen's five-door Dimension Door screen (tpglobal5 and its doors) lives in its ui pack for the
    // same reason. Only the archives are opened here, as for the tables packs; a picture is read when a page asks.
    for (const AssetPackRecord &pack : index.packs)
    {
        if (!pack.language.empty() || pack.package.empty() || pack.package == "engine"
            || std::find(fullWorldIds.begin(), fullWorldIds.end(), pack.package) != fullWorldIds.end())
        {
            continue;
        }

        const std::string mount = normalizeVirtualPath(pack.mount);
        const bool iconsPack = mount == "worlds/" + pack.package + "/icons_x2";
        const bool uiPack = mount == "worlds/" + pack.package + "/ui"
            && resolveExistingFilePath("worlds/" + pack.package + "/data_tables/dimension_doors.yml").has_value();

        if (!iconsPack && !uiPack)
        {
            continue;
        }

        if (!mountTimed(pack, true))
        {
            return false;
        }
    }

    // The interface language's fonts, sounds and videos in front of the game's (they replace files of the packs
    // above); the other languages' stay unmounted. A language whose packs were never downloaded has none here.
    const std::string &languageId = m_installedContentOptions.languageId;

    for (const AssetPackRecord &pack : index.packs)
    {
        if (!languageId.empty() && pack.language == languageId && !mountTimed(pack, false))
        {
            return false;
        }
    }

    return true;
}

bool AssetFileSystem::mountPackageArchiveIfPresent(
    const std::filesystem::path &archivePath,
    bool appendToPath)
{
    if (!std::filesystem::exists(archivePath))
    {
        return true;
    }

    if (!isZipArchivePath(archivePath))
    {
        std::cerr << "Asset package is not a zip archive: " << archivePath << '\n';
        return false;
    }

    return mountSearchRoot(archivePath, appendToPath);
}

bool AssetFileSystem::mountMods(const std::filesystem::path &modsRoot)
{
    std::error_code error;

    if (modsRoot.empty() || !std::filesystem::is_directory(modsRoot, error))
    {
        return true;
    }

    // Each folder mirrors a package root as the packs mount it: mods/engine/data_tables/x.txt replaces
    // engine/data_tables/x.txt. Unreadable entries are skipped, never thrown at the start.
    std::vector<std::pair<std::filesystem::path, std::string>> folders;

    for (std::filesystem::directory_iterator entry(modsRoot, error), end; !error && entry != end;
         entry.increment(error))
    {
        const std::string name = utf8String(entry->path().filename());
        std::error_code typeError;

        if (name == EngineDevelopmentRootName && entry->is_directory(typeError))
        {
            folders.emplace_back(entry->path(), EngineDevelopmentRootName);
            continue;
        }

        if (name == WorldsDevelopmentRootName && entry->is_directory(typeError))
        {
            std::error_code worldError;

            for (std::filesystem::directory_iterator world(entry->path(), worldError); !worldError && world != end;
                 world.increment(worldError))
            {
                if (world->is_directory(typeError))
                {
                    folders.emplace_back(world->path(), name + "/" + utf8String(world->path().filename()));
                }
                else
                {
                    std::cout << "Mods: ignoring " << utf8String(world->path())
                              << ": mods/worlds holds one folder per world\n";
                }
            }

            continue;
        }

        // A named mod's folder and the list that switches them on (mountNamedMods) are not loose files.
        if ((name == "enabled.yml" && entry->is_regular_file(typeError))
            || (entry->is_directory(typeError) && std::filesystem::is_regular_file(entry->path() / "mod.yml", typeError)))
        {
            continue;
        }

        std::cout << "Mods: ignoring " << utf8String(entry->path()) << ": mods holds only engine and worlds\n";
    }

    std::sort(folders.begin(), folders.end());
    // Enough to recognise a mod in a log; someone who extracted a whole pack learns the count.
    size_t loggedFileBudget = LoggedModFileCount;
    const size_t fileCount = logModFiles(folders, "Mods: ", loggedFileBudget);

    for (const auto &[folder, package] : folders)
    {
        if (!mountSearchRootAt(folder, "/" + package, false))
        {
            return false;
        }
    }

    if (fileCount > LoggedModFileCount)
    {
        std::cout << "Mods: and " << fileCount - LoggedModFileCount << " more files\n";
    }

    if (fileCount > 0)
    {
        std::cout << "Mods: " << fileCount << (fileCount == 1 ? " file" : " files") << " from " << utf8String(modsRoot)
                  << '\n';
    }

    return true;
}

size_t AssetFileSystem::logModFiles(
    std::vector<std::pair<std::filesystem::path, std::string>> &folders,
    const std::string &logPrefix,
    size_t &loggedFileBudget) const
{
    size_t fileCount = 0;
    std::vector<std::pair<std::filesystem::path, std::string>> foldersWithFiles;

    for (const auto &[folder, package] : folders)
    {
        std::vector<std::string> files;
        std::error_code fileError;

        for (std::filesystem::recursive_directory_iterator file(folder, fileError), end; !fileError && file != end;
             file.increment(fileError))
        {
            std::error_code typeError;

            if (file->is_regular_file(typeError))
            {
                files.push_back(package + "/" + utf8String(file->path().lexically_relative(folder)));
            }
        }

        if (files.empty())
        {
            continue;
        }

        std::sort(files.begin(), files.end());

        // Before mounting, so the game's own files are what the mod files are compared with.
        for (size_t index = 0; index < files.size() && loggedFileBudget > 0; ++index, --loggedFileBudget)
        {
            const std::string &file = files[index];
            const bool replaces = PHYSFS_exists(file.c_str()) != 0;
            const std::optional<std::string> spelling = replaces ? std::nullopt : findCaseInsensitiveVirtualPath(file);
            std::cout << logPrefix << file;

            if (replaces)
            {
                std::cout << " replaces the game's file\n";
            }
            else if (spelling)
            {
                std::cout << " may be ignored: name it exactly like the game's file, " << *spelling << '\n';
            }
            else
            {
                std::cout << " is a new file\n";
            }
        }

        fileCount += files.size();
        foldersWithFiles.emplace_back(folder, package);
    }

    folders = std::move(foldersWithFiles);
    return fileCount;
}

bool AssetFileSystem::mountNamedMods(bool packagedRoot)
{
    const std::filesystem::path &modsRoot = m_installedContentOptions.modsRoot;

    if (m_installedContentOptions.namedMods.empty() || modsRoot.empty())
    {
        return true;
    }

    size_t loggedFileBudget = LoggedModFileCount;

    for (const std::string &modId : m_installedContentOptions.namedMods)
    {
        const std::filesystem::path modRoot = modsRoot / modId;
        std::error_code error;

        // The game chose the list from the folder at its start; a folder gone since is an error, not silence.
        if (modId.empty() || modId.find_first_of("/\\.") != std::string::npos
            || !std::filesystem::is_directory(modRoot, error))
        {
            std::cerr << "Mods: named mod " << modId << " is not a folder in " << utf8String(modsRoot) << '\n';
            return false;
        }

        // Only format 1 mounts over the game's files. A content mod (format 2) is private, whoever lists it here.
        if (!isOverlayModManifest(modRoot / "mod.yml"))
        {
            std::cerr << "Mods: named mod " << modId << " is not a format 1 mod: its folder is not mounted over the "
                      << "game's files\n";
            return false;
        }

        // Its package folders, as mods/ holds them: engine/ and worlds/<id>/. Its manifest and tables/ are read by the
        // game, not mounted in a release.
        std::vector<std::pair<std::filesystem::path, std::string>> folders;

        if (std::filesystem::is_directory(modRoot / EngineDevelopmentRootName, error))
        {
            folders.emplace_back(modRoot / EngineDevelopmentRootName, EngineDevelopmentRootName);
        }

        for (std::filesystem::directory_iterator world(modRoot / WorldsDevelopmentRootName, error), end;
             !error && world != end; world.increment(error))
        {
            std::error_code typeError;

            if (world->is_directory(typeError))
            {
                folders.emplace_back(world->path(), std::string(WorldsDevelopmentRootName) + "/"
                    + utf8String(world->path().filename()));
            }
        }

        std::sort(folders.begin(), folders.end());
        const size_t fileCount = logModFiles(folders, "Mods: " + modId + ": ", loggedFileBudget);

        if (packagedRoot)
        {
            for (const auto &[folder, package] : folders)
            {
                if (!mountSearchRootAt(folder, "/" + package, false))
                {
                    return false;
                }
            }
        }
        else if (!mountDevelopmentOverlayRoot(modRoot))
        {
            return false;
        }

        std::cout << "Mods: " << modId << ": " << fileCount << (fileCount == 1 ? " file" : " files") << " from "
                  << utf8String(modRoot) << '\n';
    }

    return true;
}

bool AssetFileSystem::mountLanguagePack(bool packagedRoot)
{
    std::error_code error;
    const std::filesystem::path &userLanguagesRoot = m_installedContentOptions.userLanguagesRoot;

    if (!userLanguagesRoot.empty() && std::filesystem::is_directory(userLanguagesRoot, error)
        && !mountSearchRootAt(userLanguagesRoot, "/languages", false))
    {
        return false;
    }

    const std::string &languageId = m_installedContentOptions.languageId;

    if (languageId.empty() || languageId == "en" || languageId.find_first_of("/\\.") != std::string::npos)
    {
        return true;
    }

    const std::optional<std::filesystem::path> pack = resolvePhysicalPath("languages/" + languageId);

    if (!pack || !std::filesystem::is_directory(*pack, error))
    {
        return true;
    }

    // The pack mirrors the game's tree like mods/, but only these folders mount: its text goes through its
    // translation files, never through replaced game files. A release reads them at their package path
    // (/engine/fonts, /worlds/mm7/audio); a development root at the merged folder (/fonts, /audio:
    // mountMerged*Roots), where only the active world's mount. PhysFS mounts a folder once, so each takes one place.
    constexpr std::array<const char *, 3> OverlayDirectories = {"fonts", "audio", "videos"};
    const auto mountOverlay = [this, &error, packagedRoot](const std::filesystem::path &folder,
                                                            const std::string &packagePoint, const char *pDirectory)
    {
        if (!std::filesystem::is_directory(folder, error))
        {
            return true;
        }

        const std::string mountPoint = packagedRoot ? packagePoint + "/" + pDirectory : std::string("/") + pDirectory;
        std::cout << "Language: " << utf8String(folder) << " over " << mountPoint << '\n';
        return mountSearchRootAt(folder, mountPoint, false);
    };

    for (const char *pDirectory : OverlayDirectories)
    {
        if (!mountOverlay(*pack / EngineDevelopmentRootName / pDirectory, "/engine", pDirectory))
        {
            return false;
        }
    }

    const std::filesystem::path worldsRoot = *pack / WorldsDevelopmentRootName;

    for (std::filesystem::directory_iterator world(worldsRoot, error), end; packagedRoot && !error && world != end;
         world.increment(error))
    {
        const std::string worldId = utf8String(world->path().filename());

        // The active world's files mount last, in front of the engine's and the other worlds'.
        if (worldId == m_activeWorldId)
        {
            continue;
        }

        for (const char *pDirectory : {"audio", "videos"})
        {
            if (!mountOverlay(world->path() / pDirectory, "/worlds/" + worldId, pDirectory))
            {
                return false;
            }
        }
    }

    error.clear();

    for (const char *pDirectory : {"audio", "videos"})
    {
        if (!mountOverlay(worldsRoot / m_activeWorldId / pDirectory, "/worlds/" + m_activeWorldId, pDirectory))
        {
            return false;
        }
    }

    // Images with text in them (the Arcomage card sheet, maps): a pack's icons_x2 folders replace the game's icons of
    // the same name (OY-579). Icon requests name their package (engine/icons_x2/..., worlds/mm7/icons_x2/...), so
    // these mount at that path in a release and in a development root alike.
    const auto mountIcons = [this, &error](const std::filesystem::path &folder, const std::string &mountPoint)
    {
        if (!std::filesystem::is_directory(folder, error))
        {
            return true;
        }

        std::cout << "Language: " << utf8String(folder) << " over " << mountPoint << '\n';
        return mountSearchRootAt(folder, mountPoint, false);
    };

    if (!mountIcons(*pack / EngineDevelopmentRootName / LanguageIconsDirectoryName,
            std::string("/") + EngineDevelopmentRootName + "/" + LanguageIconsDirectoryName))
    {
        return false;
    }

    for (std::filesystem::directory_iterator world(worldsRoot, error), end; !error && world != end;
         world.increment(error))
    {
        const std::string worldId = utf8String(world->path().filename());

        if (!mountIcons(world->path() / LanguageIconsDirectoryName,
                std::string("/") + WorldsDevelopmentRootName + "/" + worldId + "/" + LanguageIconsDirectoryName))
        {
            return false;
        }
    }

    error.clear();
    return true;
}

bool AssetFileSystem::mountSearchRoot(const std::filesystem::path &assetRoot, bool appendToPath)
{
    return mountSearchRootAt(assetRoot, "/", appendToPath);
}

bool AssetFileSystem::mountSearchRootAt(
    const std::filesystem::path &assetRoot,
    const std::string &mountPoint,
    bool appendToPath,
    const std::string &packageMountPoint,
    bool languagePack,
    bool privateMod)
{
    if (!isInitialized())
    {
        return false;
    }

    if (!std::filesystem::exists(assetRoot))
    {
        std::cerr << "Asset root does not exist: " << assetRoot << '\n';
        return false;
    }

    // A pack is a zip: mounting it the plain way makes the ZIP handler walk its central directory one entry at a time,
    // which on the card costs 2.2 ms an entry and made a boot spend 79 s reading 2.4 MB. Handing it the block-buffered
    // stream above turns that into a handful of reads per pack. A directory, or anything the archiver refuses, still
    // goes through PHYSFS_mount exactly as before.
    const std::string archiveName = assetRoot.string();
    const bool archiveIsZip = isZipArchivePath(assetRoot);
    bool mounted = false;
    bool buffered = false;
    const uint64_t readsBefore = bufferedArchiveReadCalls.load(std::memory_order_relaxed);
    const uint64_t bytesBefore = bufferedArchiveReadBytes.load(std::memory_order_relaxed);
    const uint64_t nanosecondsBefore = bufferedArchiveReadNanoseconds.load(std::memory_order_relaxed);

    if (archiveIsZip)
    {
        std::string ioError;

        if (PHYSFS_Io *pIo = createBufferedArchiveIo(archiveName, ioError))
        {
            if (PHYSFS_mountIo(pIo, archiveName.c_str(), mountPoint.c_str(), appendToPath ? 1 : 0))
            {
                mounted = true;
                buffered = true;
            }
            else
            {
                // A failed mount leaves the stream to us: on failure physfs neither takes it nor destroys it.
                pIo->destroy(pIo);
                std::cerr << "[mountio] buffered mount refused " << assetRoot << ": "
                          << PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode()) << '\n';
            }
        }
        else
        {
            std::cerr << "[mountio] " << ioError << '\n';
        }
    }

    if (!mounted && !PHYSFS_mount(archiveName.c_str(), mountPoint.c_str(), appendToPath ? 1 : 0))
    {
        std::cerr << "PHYSFS_mount failed for " << assetRoot << " at " << mountPoint << ": "
                  << PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode()) << '\n';
        return false;
    }

    if (archiveIsZip)
    {
        // What the next start has to say: how many reads of the card the mount cost, and whether the stream was used.
        const uint64_t reads = bufferedArchiveReadCalls.load(std::memory_order_relaxed) - readsBefore;
        const uint64_t bytes = bufferedArchiveReadBytes.load(std::memory_order_relaxed) - bytesBefore;
        const uint64_t readNanoseconds = bufferedArchiveReadNanoseconds.load(std::memory_order_relaxed) - nanosecondsBefore;
        std::cout << "[mountio] " << assetRoot.filename().string() << (buffered ? " mode=buffered" : " mode=plain")
                  << " reads=" << reads << " kb=" << (bytes / 1024)
                  << " read_ms=" << (readNanoseconds / 1000000) << '\n';
    }

    SearchMount searchMount;
    searchMount.root = assetRoot;
    searchMount.mountPoint = normalizeVirtualPath(mountPoint);
    searchMount.packageMountPoint =
        packageMountPoint.empty() ? searchMount.mountPoint : normalizeVirtualPath(packageMountPoint);
    searchMount.archive = isZipArchivePath(assetRoot);
    searchMount.languagePack = languagePack;
    searchMount.privateMod = privateMod;
    recordSearchMount(std::move(searchMount), appendToPath);
    return true;
}

void AssetFileSystem::recordSearchMount(SearchMount searchMount, bool appendToPath)
{
    if (appendToPath)
    {
        m_searchMounts.push_back(std::move(searchMount));
    }
    else
    {
        m_searchMounts.insert(m_searchMounts.begin(), std::move(searchMount));
    }

    refreshLookupCache();
}

bool AssetFileSystem::validateMergedPackageRoots(
    const std::filesystem::path &assetRoot,
    const char *pPackageDirectoryName,
    const char *pAssetTypeName) const
{
    std::unordered_map<std::string, MergedRootFile> knownPackageFiles;
    std::vector<std::filesystem::path> packageRoots;

    const std::filesystem::path enginePackageRoot =
        assetRoot / EngineDevelopmentRootName / pPackageDirectoryName;

    if (std::filesystem::is_directory(enginePackageRoot))
    {
        packageRoots.push_back(enginePackageRoot);
    }

    const std::vector<std::filesystem::path> worldPackageRoots =
        collectExistingWorldPackageRoots(assetRoot, pPackageDirectoryName, m_unmountedWorldIds);
    packageRoots.insert(packageRoots.end(), worldPackageRoots.begin(), worldPackageRoots.end());

    for (const std::filesystem::path &packageRoot : packageRoots)
    {
        const std::string rootKey = canonicalPathKey(packageRoot);

        for (const std::filesystem::directory_entry &entry : std::filesystem::directory_iterator(packageRoot))
        {
            if (!entry.is_regular_file())
            {
                continue;
            }

            const std::string logicalName = toLowerAscii(entry.path().filename().string());
            const auto existingIterator = knownPackageFiles.find(logicalName);

            if (existingIterator == knownPackageFiles.end())
            {
                knownPackageFiles.emplace(logicalName, MergedRootFile{rootKey, entry.path()});
                continue;
            }

            const MergedRootFile &existingFile = existingIterator->second;

            if (existingFile.rootKey == rootKey)
            {
                continue;
            }

            if (!filesHaveSameContents(existingFile.filePath, entry.path()))
            {
                std::cerr << "Conflicting " << pAssetTypeName << " asset " << logicalName << " exists in both "
                          << existingFile.filePath << " and " << entry.path() << '\n';
                return false;
            }
        }
    }

    return true;
}

bool AssetFileSystem::validateMergedIconRoots(const std::filesystem::path &assetRoot) const
{
    return validateMergedPackageRoots(assetRoot, IconsDirectoryName, "icon");
}

bool AssetFileSystem::validateMergedAudioRoots(const std::filesystem::path &assetRoot) const
{
    return validateMergedPackageRoots(assetRoot, AudioDirectoryName, "audio");
}

bool AssetFileSystem::validateMergedMusicRoots(const std::filesystem::path &assetRoot) const
{
    return validateMergedPackageRoots(assetRoot, MusicDirectoryName, "music");
}

bool AssetFileSystem::mountMergedWorldPackageRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId,
    const char *pPackageDirectoryName)
{
    const std::string normalizedWorldId = normalizePackageId(activeWorldId, DefaultActiveWorldId);
    const std::filesystem::path activeWorldPackageRoot =
        assetRoot / WorldsDevelopmentRootName / normalizedWorldId / pPackageDirectoryName;
    const std::filesystem::path enginePackageRoot =
        assetRoot / EngineDevelopmentRootName / pPackageDirectoryName;
    std::vector<std::filesystem::path> packageRoots;

    if (std::filesystem::is_directory(activeWorldPackageRoot))
    {
        packageRoots.push_back(activeWorldPackageRoot);
    }

    if (std::filesystem::is_directory(enginePackageRoot))
    {
        packageRoots.push_back(enginePackageRoot);
    }

    const std::vector<std::filesystem::path> worldPackageRoots =
        collectExistingWorldPackageRoots(assetRoot, pPackageDirectoryName, m_unmountedWorldIds);

    for (const std::filesystem::path &worldPackageRoot : worldPackageRoots)
    {
        if (worldPackageRoot != activeWorldPackageRoot)
        {
            packageRoots.push_back(worldPackageRoot);
        }
    }

    for (const std::filesystem::path &packageRoot : packageRoots)
    {
        if (!mountSearchRootAt(packageRoot, "/" + std::string(pPackageDirectoryName), true))
        {
            return false;
        }
    }

    return true;
}

bool AssetFileSystem::mountMergedWorldIconRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, IconsDirectoryName);
}

bool AssetFileSystem::mountMergedWorldAudioRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, AudioDirectoryName);
}

bool AssetFileSystem::mountMergedWorldMusicRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, MusicDirectoryName);
}

bool AssetFileSystem::mountMergedWorldVideoRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, VideosDirectoryName);
}

bool AssetFileSystem::mountMergedWorldMapRuntimeRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId)
{
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, MapsDirectoryName)
        && mountMergedWorldPackageRoots(assetRoot, activeWorldId, EventsDirectoryName)
        && mountMergedWorldPackageRoots(assetRoot, activeWorldId, TexturesDirectoryName)
        && mountMergedWorldScaledPackageRoots(
            assetRoot,
            activeWorldId,
            TexturesDirectoryName,
            assetScaleTierForCategory(m_assetScaleProfile, AssetScaleCategory::Textures))
        && mountMergedWorldScaledPackageRoots(
            assetRoot,
            activeWorldId,
            SurfaceMaterialsDirectoryName,
            assetScaleTierForCategory(m_assetScaleProfile, AssetScaleCategory::Textures))
        && mountMergedWorldPackageRoots(assetRoot, activeWorldId, LegacyDirectoryName);
}

bool AssetFileSystem::mountMergedWorldScaledPackageRoots(
    const std::filesystem::path &assetRoot,
    const std::string &activeWorldId,
    const char *pPackageDirectoryName,
    AssetScaleTier assetScaleTier)
{
    if (assetScaleTier == AssetScaleTier::X1)
    {
        return true;
    }

    const std::string scaledPackageDirectoryName =
        std::string(pPackageDirectoryName) + assetScaleTierDirectorySuffix(assetScaleTier);
    return mountMergedWorldPackageRoots(assetRoot, activeWorldId, scaledPackageDirectoryName.c_str());
}

bool AssetFileSystem::exists(const std::string &virtualPath) const
{
    if (!isInitialized())
    {
        return false;
    }

    const std::vector<std::string> resolvedPaths = resolveVirtualPathCandidates(virtualPath);

    for (const std::string &resolvedPath : resolvedPaths)
    {
        if (PHYSFS_exists(resolvedPath.c_str()) != 0)
        {
            return true;
        }

        if (findCaseInsensitiveVirtualPath(resolvedPath))
        {
            return true;
        }
    }

    return false;
}

std::optional<std::string> AssetFileSystem::resolveExistingFilePath(const std::string &virtualPath) const
{
    if (!isInitialized())
    {
        return std::nullopt;
    }
    {
        std::lock_guard lock(m_pLookupCache->mutex);
        const auto file = m_pLookupCache->files.find(virtualPath);
        if (file != m_pLookupCache->files.end())
        {
            return file->second;
        }
    }
    std::optional<std::string> result;
    for (const std::string &candidate : resolveVirtualPathCandidates(virtualPath))
    {
        PHYSFS_Stat stat = {};
        if (PHYSFS_stat(candidate.c_str(), &stat) && stat.filetype == PHYSFS_FILETYPE_REGULAR)
        {
            result = candidate;
            break;
        }
        const std::optional<std::string> actualPath = findCaseInsensitiveVirtualPath(candidate);
        if (actualPath && PHYSFS_stat(actualPath->c_str(), &stat) && stat.filetype == PHYSFS_FILETYPE_REGULAR)
        {
            result = actualPath;
            break;
        }
    }
    std::lock_guard lock(m_pLookupCache->mutex);
    m_pLookupCache->files.emplace(virtualPath, result);
    return result;
}

std::optional<AssetFileInfo> AssetFileSystem::fileInfo(const std::string &virtualPath) const
{
    const std::optional<std::string> path = resolveExistingFilePath(virtualPath);
    PHYSFS_Stat stat = {};
    if (!path || !PHYSFS_stat(path->c_str(), &stat) || stat.filesize < 0)
    {
        return std::nullopt;
    }
    const char *pRoot = PHYSFS_getRealDir(path->c_str());
    const auto mount = std::find_if(m_searchMounts.begin(), m_searchMounts.end(),
        [pRoot](const SearchMount &entry) { return pRoot != nullptr && entry.root.string() == pRoot; });
    return AssetFileInfo{uint64_t(stat.filesize), stat.modtime, mount != m_searchMounts.end() && mount->archive,
        pRoot != nullptr ? std::filesystem::path(pRoot) : std::filesystem::path()};
}

std::vector<std::string> AssetFileSystem::enumerate(const std::string &virtualPath) const
{
    std::vector<std::string> entries;
    std::unordered_set<std::string> knownEntries;

    if (!isInitialized())
    {
        return entries;
    }

    {
        std::lock_guard lock(m_pLookupCache->mutex);
        const auto listing = m_pLookupCache->listings.find(virtualPath);
        if (listing != m_pLookupCache->listings.end())
        {
            return listing->second;
        }
    }

    const std::vector<std::string> resolvedPaths = resolveVirtualPathCandidates(virtualPath);

    for (const std::string &resolvedPath : resolvedPaths)
    {
        char **pEnumeratedEntries = PHYSFS_enumerateFiles(resolvedPath.c_str());
        std::unique_ptr<char *, PhysicsFsListDeleter> pEntryList(pEnumeratedEntries);

        if (pEnumeratedEntries == nullptr)
        {
            continue;
        }

        for (char **pEntry = pEnumeratedEntries; *pEntry != nullptr; ++pEntry)
        {
            if (knownEntries.insert(*pEntry).second)
            {
                entries.emplace_back(*pEntry);
            }
        }
    }

    // A world mounted only on request is not among the worlds (world.yml `mount: on_request`, not requested).
    std::string listedPath = m_unmountedWorldIds.empty() ? std::string() : normalizeVirtualPath(virtualPath);

    while (!listedPath.empty() && listedPath.back() == '/')
    {
        listedPath.pop_back();
    }

    if (listedPath == WorldsDevelopmentRootName)
    {
        std::erase_if(entries,
            [this](const std::string &entry)
            {
                return std::binary_search(m_unmountedWorldIds.begin(), m_unmountedWorldIds.end(), toLowerAscii(entry));
            });
    }

    std::sort(entries.begin(), entries.end());
    std::lock_guard lock(m_pLookupCache->mutex);
    m_pLookupCache->listings.try_emplace(virtualPath, entries);
    return entries;
}

std::optional<std::string> AssetFileSystem::readTextFile(const std::string &virtualPath) const
{
    const std::optional<std::vector<uint8_t>> fileBytes = readBinaryFile(virtualPath);

    if (!fileBytes)
    {
        return std::nullopt;
    }

    return std::string(fileBytes->begin(), fileBytes->end());
}

std::unique_ptr<AssetReadStream> AssetFileSystem::openReadStream(const std::string &virtualPath) const
{
    const std::optional<std::string> resolved = resolveExistingFilePath(virtualPath);
    return resolved ? openResolvedReadStream(*resolved) : nullptr;
}

std::unique_ptr<AssetReadStream> AssetFileSystem::openResolvedReadStream(const std::string &resolvedPath) const
{
    PHYSFS_File *pFile = PHYSFS_openRead(resolvedPath.c_str());
    if (pFile == nullptr)
    {
        return nullptr;
    }
    std::unique_ptr<AssetReadStream::Impl> pImpl = std::make_unique<AssetReadStream::Impl>();
    pImpl->pFile = pFile;
    pImpl->virtualPath = resolvedPath;
    return std::unique_ptr<AssetReadStream>(new AssetReadStream(std::move(pImpl)));
}

std::optional<std::vector<uint8_t>> AssetFileSystem::readBinaryFile(const std::string &virtualPath) const
{
    // Loading probe: a single file read slower than 25 ms is named with its wall time and size, so the slow files
    // behind a stage's read_ms are visible (the lock wait of the parallel load workers counts in the wall time).
    struct SlowReadProbe
    {
        const std::string &path;
        uint64_t startNanoseconds = steadyNowNanoseconds();
        int64_t bytesRead = -1;

        ~SlowReadProbe()
        {
            if (!diagnosticsEnabled() || bytesRead < 0)
            {
                return;
            }

            const uint64_t elapsedNanoseconds = steadyNowNanoseconds() - startNanoseconds;

            if (elapsedNanoseconds >= 25000000ULL)
            {
                std::cout << "[readslow] path=\"" << path << "\" ms=" << (elapsedNanoseconds / 1000000)
                          << " kb=" << ((bytesRead + 1023) / 1024) << '\n';
            }
        }
    } slowReadProbe{virtualPath};

    // The stream lives to the end of this block, so the archive is not open by anyone else until the read is done.
    const std::lock_guard<std::mutex> readLockGuard(readLock());

    std::unique_ptr<AssetReadStream> pStream = openReadStream(virtualPath);

    if (pStream == nullptr)
    {
        return std::nullopt;
    }

    const int64_t fileLength = pStream->length();

    if (fileLength < 0)
    {
        return std::nullopt;
    }

    std::vector<uint8_t> contents(static_cast<size_t>(fileLength));
    const int64_t bytesRead = pStream->read(contents.data(), contents.size());

    if (bytesRead != fileLength)
    {
        return std::nullopt;
    }

    slowReadProbe.bytesRead = bytesRead;
    return contents;
}

std::vector<std::string> AssetFileSystem::getSearchPaths() const
{
    std::vector<std::string> searchPaths;

    if (!isInitialized())
    {
        return searchPaths;
    }

    char **pRawSearchPaths = PHYSFS_getSearchPath();
    std::unique_ptr<char *, PhysicsFsListDeleter> pSearchPathList(pRawSearchPaths);

    if (pRawSearchPaths == nullptr)
    {
        return searchPaths;
    }

    for (char **pSearchPath = pRawSearchPaths; *pSearchPath != nullptr; ++pSearchPath)
    {
        searchPaths.emplace_back(*pSearchPath);
    }

    return searchPaths;
}

std::optional<std::filesystem::path> AssetFileSystem::resolvePhysicalPath(const std::string &virtualPath) const
{
    if (!isInitialized())
    {
        return std::nullopt;
    }

    const std::vector<std::string> resolvedPaths = resolveVirtualPathCandidates(virtualPath);

    for (const std::string &resolvedPath : resolvedPaths)
    {
        std::vector<std::string> physicalPathCandidates = {resolvedPath};

        const std::optional<std::string> caseInsensitivePath = findCaseInsensitiveVirtualPath(resolvedPath);

        if (caseInsensitivePath && *caseInsensitivePath != resolvedPath)
        {
            physicalPathCandidates.push_back(*caseInsensitivePath);
        }

        for (const SearchMount &searchMount : m_searchMounts)
        {
            if (searchMount.archive)
            {
                continue;
            }

            for (const std::string &physicalPathCandidate : physicalPathCandidates)
            {
                std::filesystem::path relativePath = physicalPathCandidate;

                if (!searchMount.mountPoint.empty())
                {
                    const std::string mountPointPrefix = searchMount.mountPoint + "/";

                    if (physicalPathCandidate == searchMount.mountPoint)
                    {
                        relativePath.clear();
                    }
                    else if (physicalPathCandidate.starts_with(mountPointPrefix))
                    {
                        relativePath = physicalPathCandidate.substr(mountPointPrefix.size());
                    }
                    else
                    {
                        continue;
                    }
                }

                const std::filesystem::path candidate =
                    searchMount.root / relativePath;

                if (std::filesystem::exists(candidate))
                {
                    std::error_code canonicalError;
                    const std::filesystem::path canonicalPath =
                        std::filesystem::weakly_canonical(candidate, canonicalError);
                    return canonicalError ? candidate.lexically_normal() : canonicalPath;
                }
            }
        }
    }

    return std::nullopt;
}

const std::filesystem::path &AssetFileSystem::getDevelopmentRoot() const
{
    return m_developmentRoot;
}

const std::string &AssetFileSystem::getActiveWorldId() const
{
    return m_activeWorldId;
}

bool AssetFileSystem::isWorldInstalled(const std::string &worldId) const
{
    const std::string normalizedWorldId = normalizePackageId(worldId, "");

    if (normalizedWorldId.empty())
    {
        return false;
    }

    // A development root or a single package mounts every world it has, so what is there is what is installed.
    if (exists("worlds/" + normalizedWorldId + "/world.yml"))
    {
        return true;
    }

    return std::find(m_installedWorldIds.begin(), m_installedWorldIds.end(), normalizedWorldId)
        != m_installedWorldIds.end();
}

bool AssetFileSystem::isWorldFullyMounted(const std::string &worldId) const
{
    const std::string normalizedWorldId = normalizePackageId(worldId, "");

    if (normalizedWorldId.empty())
    {
        return false;
    }

    // Everything but the listed worlds is open: a development root mounts every world it has, and a release mounts
    // every pack of its active world.
    return std::find(m_tablesOnlyWorldIds.begin(), m_tablesOnlyWorldIds.end(), normalizedWorldId)
        == m_tablesOnlyWorldIds.end();
}

const std::vector<std::string> &AssetFileSystem::installedWorldIds() const
{
    return m_installedWorldIds;
}

AssetScaleTier AssetFileSystem::getAssetScaleTier() const
{
    return m_assetScaleTier;
}

AssetScaleTier AssetFileSystem::getAssetScaleTier(AssetScaleCategory assetScaleCategory) const
{
    return assetScaleTierForCategory(m_assetScaleProfile, assetScaleCategory);
}

AssetScaleTier AssetFileSystem::getAssetScaleTierForVirtualPath(const std::string &virtualPath) const
{
    const std::string normalized = normalizeVirtualPath(virtualPath);
    const AssetScaleCategory category = assetScaleCategoryForVirtualPath(normalized);
    if (category == AssetScaleCategory::Icons && !m_iconPackages.empty())
    {
        std::string package = "engine";
        if (normalized.starts_with("worlds/"))
        {
            package = normalized.substr(0, normalized.find('/', 7));
        }
        for (const auto &[root, tier] : m_iconPackages)
        {
            if (root == package)
            {
                return tier;
            }
        }
    }
    return getAssetScaleTier(category);
}

bool AssetFileSystem::languagePacksMissing() const
{
    return m_languagePacksMissing;
}

uint64_t AssetFileSystem::missingLanguagePackBytes(const std::string &languageId) const
{
    for (const auto &[language, bytes] : m_missingLanguageBytes)
    {
        if (language == languageId)
        {
            return bytes;
        }
    }

    return 0;
}

const AssetScaleProfile &AssetFileSystem::getAssetScaleProfile() const
{
    return m_assetScaleProfile;
}

void AssetFileSystem::shutdown()
{
    refreshLookupCache();
    if (!isInitialized())
    {
        return;
    }

    PHYSFS_deinit();
    m_isInitialized = false;
    m_basePath.clear();
    m_developmentRoot.clear();
    m_activeWorldId = DefaultActiveWorldId;
    m_assetScaleTier = AssetScaleTier::X1;
    m_assetScaleProfile = createUniformAssetScaleProfile(AssetScaleTier::X1);
    m_installedContentOptions = {};
    m_iconPackages.clear();
    m_searchMounts.clear();
    m_installedWorldIds.clear();
    m_tablesOnlyWorldIds.clear();
    m_privateModFiles.clear();
    m_privateModIcons.clear();
    m_privateModTextures.clear();
    m_privateModOverlay.clear();
    m_androidApkAssetRoot = false;
    m_languagePacksMissing = false;
    m_missingLanguageBytes.clear();
}

bool AssetFileSystem::isInitialized() const
{
    return m_isInitialized;
}

bool AssetFileSystem::validateTierDirectories(const std::filesystem::path &assetRoot) const
{
    struct RequiredTieredDirectory
    {
        AssetScaleCategory category;
        const char *pPackageDirectoryName;
        const char *pLegacyDirectoryName;
    };

    constexpr std::array<RequiredTieredDirectory, 2> RequiredTieredDirectories = {
        RequiredTieredDirectory{AssetScaleCategory::Textures, "textures", "Data/bitmaps"},
        RequiredTieredDirectory{AssetScaleCategory::Icons, "icons", "Data/icons"}
    };

    for (const RequiredTieredDirectory &requiredDirectory : RequiredTieredDirectories)
    {
        const AssetScaleTier assetScaleTier =
            assetScaleTierForCategory(m_assetScaleProfile, requiredDirectory.category);

        if (assetScaleTier == AssetScaleTier::X1
            || (requiredDirectory.category == AssetScaleCategory::Icons && m_assetScaleProfile.preferRestoredIcons))
        {
            continue;
        }

        const bool packageDirectoryExists = packageDirectoryExistsForTier(
            assetRoot,
            requiredDirectory.pPackageDirectoryName,
            assetScaleTier,
            m_unmountedWorldIds);
        const bool legacyDirectoryExists = requiredDirectory.pLegacyDirectoryName[0] != '\0'
            && legacyDirectoryExistsForTier(assetRoot, requiredDirectory.pLegacyDirectoryName, assetScaleTier);
        if (!packageDirectoryExists && !legacyDirectoryExists)
        {
            std::cerr << "Selected " << requiredDirectory.pPackageDirectoryName << " asset tier "
                      << assetScaleTierToString(assetScaleTier)
                      << " is missing required directory under " << assetRoot << '\n';
            return false;
        }
    }

    return true;
}

bool AssetFileSystem::validateTierDirectoriesInMountedPackages() const
{
    struct RequiredTieredDirectory
    {
        AssetScaleCategory category;
        const char *pPackageDirectoryName;
        const char *pLegacyDirectoryName;
    };

    constexpr std::array<RequiredTieredDirectory, 2> RequiredTieredDirectories = {
        RequiredTieredDirectory{AssetScaleCategory::Textures, "textures", "Data/bitmaps"},
        RequiredTieredDirectory{AssetScaleCategory::Icons, "icons", "Data/icons"}
    };

    for (const RequiredTieredDirectory &requiredDirectory : RequiredTieredDirectories)
    {
        const AssetScaleTier assetScaleTier =
            assetScaleTierForCategory(m_assetScaleProfile, requiredDirectory.category);

        if (assetScaleTier == AssetScaleTier::X1
            || (requiredDirectory.category == AssetScaleCategory::Icons && m_assetScaleProfile.preferRestoredIcons))
        {
            continue;
        }

        const std::string scaledPackageDirectoryName =
            std::string(requiredDirectory.pPackageDirectoryName) + assetScaleTierDirectorySuffix(assetScaleTier);
        const std::filesystem::path legacyPath(requiredDirectory.pLegacyDirectoryName);
        const std::filesystem::path parentPath = legacyPath.parent_path();
        const std::string scaledLegacyDirectoryName =
            legacyPath.filename().string() + assetScaleTierDirectorySuffix(assetScaleTier);
        const std::filesystem::path scaledLegacyPath = parentPath.empty()
            ? std::filesystem::path(scaledLegacyDirectoryName)
            : parentPath / scaledLegacyDirectoryName;

        if (exists(scaledPackageDirectoryName) || exists(scaledLegacyPath.generic_string()))
        {
            continue;
        }

        std::cerr << "Selected " << requiredDirectory.pPackageDirectoryName << " asset tier "
                  << assetScaleTierToString(assetScaleTier)
                  << " is missing required directory in mounted asset packages\n";
        return false;
    }

    return true;
}

bool AssetFileSystem::loadIconPackagePolicy()
{
    const std::optional<std::string> text = readTextFile("engine/icon_packages.txt");
    if (!text)
    {
        return true;
    }
    std::istringstream stream(*text);
    std::string line;
    std::unordered_set<std::string> packages;
    while (std::getline(stream, line))
    {
        std::istringstream fields(line);
        std::string package;
        std::string tierName;
        std::string extra;
        if (!(fields >> package) || package.starts_with("#"))
        {
            continue;
        }
        fields >> tierName;
        const std::optional<AssetScaleTier> tier = parseAssetScaleTier(tierName);
        const bool validWorld = package.starts_with("worlds/") && package.size() > 7
            && package.find('/', 7) == std::string::npos && package.find("..") == std::string::npos;
        if ((!validWorld && package != "engine") || !tier || (fields >> extra)
            || !packages.insert(package).second)
        {
            std::cerr << "Invalid icon package policy: " << line << '\n';
            return false;
        }
        m_iconPackages.emplace_back(package, *tier);
    }
    if (!packages.contains("engine"))
    {
        std::cerr << "Icon package policy must declare the engine root\n";
        return false;
    }
    // Match ordinary package precedence: active world, base, then the other declared worlds.
    std::stable_sort(m_iconPackages.begin(), m_iconPackages.end(), [this](const auto &left, const auto &right)
    {
        const auto priority = [this](const std::string &package)
        {
            return package == "worlds/" + m_activeWorldId ? 0 : package == "engine" ? 1 : 2;
        };
        return priority(left.first) < priority(right.first);
    });
    refreshLookupCache();
    return true;
}

std::string AssetFileSystem::resolveVirtualPath(const std::string &virtualPath) const
{
    const std::vector<std::string> candidates = resolveVirtualPathCandidates(virtualPath);
    return candidates.empty() ? std::string() : candidates.front();
}

std::vector<std::string> AssetFileSystem::resolveVirtualPathCandidates(const std::string &virtualPath) const
{
    std::vector<std::string> resolvedPaths;
    std::unordered_set<std::string> knownPaths;
    const std::string normalizedPath = normalizeVirtualPath(virtualPath);

    // A content mod's folder: only a declared file, as the mod spells it; no alias, tier or other package. On Android
    // its cooked counterpart alone, where the mod has one: the desktop file is no fallback (BC is not sampled there).
    if (!normalizedPath.empty() && normalizedPath.front() == '@' && isPrivateModVirtualPath(normalizedPath))
    {
        const std::string key = toLowerAscii(normalizedPath);
        const auto overlay = m_privateModOverlay.find(key);
        const auto file = m_privateModFiles.find(key);

        if (overlay != m_privateModOverlay.end())
        {
            resolvedPaths.push_back(overlay->second);
        }
        else if (file != m_privateModFiles.end())
        {
            resolvedPaths.push_back(file->second);
        }

        return resolvedPaths;
    }

    const bool packageQualified = normalizedPath.starts_with("engine/") || normalizedPath.starts_with("worlds/");
    if (!m_iconPackages.empty())
    {
        std::string package;
        std::string relative = normalizedPath;
        if (normalizedPath.starts_with("engine/"))
        {
            package = "engine";
            relative = normalizedPath.substr(7);
        }
        else if (normalizedPath.starts_with("worlds/"))
        {
            const size_t separator = normalizedPath.find('/', 7);
            if (separator != std::string::npos)
            {
                package = normalizedPath.substr(0, separator);
                relative = normalizedPath.substr(separator + 1);
            }
        }
        if (relative.starts_with("Data/"))
        {
            relative = relative.substr(5);
        }
        const size_t separator = relative.find('/');
        const std::string directory = relative.substr(0, separator);
        if (directory == "icons" || directory == "icons_x2" || directory == "icons_x4")
        {
            const std::string suffix = separator == std::string::npos ? "" : relative.substr(separator);
            for (const auto &[root, tier] : m_iconPackages)
            {
                if (!package.empty() && root != package)
                {
                    continue;
                }
                resolvedPaths.push_back(root + "/icons" + assetScaleTierDirectorySuffix(tier) + suffix);
            }
            // No native or other-package fallback for a qualified icon request.
            dropUnmountedWorldPaths(resolvedPaths);
            return resolvedPaths;
        }
    }
    const std::vector<std::string> aliasCandidates = expandPackageAliasCandidates(normalizedPath);

    const auto appendCandidate = [&resolvedPaths, &knownPaths](const std::string &candidate)
    {
        if (knownPaths.insert(candidate).second)
        {
            resolvedPaths.push_back(candidate);
        }
    };

    const auto appendPackageCandidates =
        [this, &appendCandidate, packageQualified](const std::string &candidate)
    {
        if (!packageQualified)
        {
            // Once per package, in mount precedence; a package's content packs share its root. A language's packs,
            // mounted in front of all others, would put their package first (an MM7 game read MM8's world.yml).
            for (const SearchMount &mount : m_searchMounts)
            {
                if (mount.archive && !mount.languagePack && !mount.privateMod)
                {
                    appendCandidate(
                        mount.packageMountPoint.empty() ? candidate : mount.packageMountPoint + "/" + candidate);
                }
            }
        }
        appendCandidate(candidate);
    };

    const auto appendPathWithTierFallbacks =
        [this, &appendPackageCandidates](const std::string &candidate)
    {
        appendPackageCandidates(remapTieredVirtualPath(candidate, m_assetScaleProfile));
        appendPackageCandidates(baseTieredVirtualPath(candidate));
    };

    if (packageQualified)
    {
        appendPathWithTierFallbacks(normalizedPath);
    }

    for (const std::string &candidate : aliasCandidates)
    {
        appendPathWithTierFallbacks(candidate);
    }

    if (!packageQualified)
    {
        appendPathWithTierFallbacks(normalizedPath);
    }

    dropUnmountedWorldPaths(resolvedPaths);
    return resolvedPaths;
}

void AssetFileSystem::dropUnmountedWorldPaths(std::vector<std::string> &paths) const
{
    if (m_unmountedWorldIds.empty())
    {
        return;
    }

    // The development root is mounted whole, so worlds/<id>/... of a world mounted only on request would still be read.
    std::erase_if(paths,
        [this](const std::string &path)
        {
            if (path.size() <= 7 || toLowerAscii(path.substr(0, 7)) != "worlds/")
            {
                return false;
            }

            const size_t separator = path.find('/', 7);
            const std::string worldId = toLowerAscii(path.substr(7, separator == std::string::npos ? std::string::npos
                                                                                                  : separator - 7));
            return std::binary_search(m_unmountedWorldIds.begin(), m_unmountedWorldIds.end(), worldId);
        });
}

std::string AssetFileSystem::normalizeVirtualPath(const std::string &virtualPath)
{
    std::string normalizedPath = virtualPath;
    std::replace(normalizedPath.begin(), normalizedPath.end(), '\\', '/');

    while (!normalizedPath.empty() && normalizedPath.front() == '/')
    {
        normalizedPath.erase(normalizedPath.begin());
    }

    return normalizedPath;
}

std::string AssetFileSystem::normalizePackageId(
    const std::string &packageId,
    const std::string &defaultPackageId)
{
    std::string normalizedPackageId = packageId;

    normalizedPackageId.erase(
        normalizedPackageId.begin(),
        std::find_if(
            normalizedPackageId.begin(),
            normalizedPackageId.end(),
            [](char character)
            {
                return !std::isspace(static_cast<unsigned char>(character));
            }));
    normalizedPackageId.erase(
        std::find_if(
            normalizedPackageId.rbegin(),
            normalizedPackageId.rend(),
            [](char character)
            {
                return !std::isspace(static_cast<unsigned char>(character));
            }).base(),
        normalizedPackageId.end());

    for (char &character : normalizedPackageId)
    {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

        if (character == '\\' || character == '/')
        {
            character = '_';
        }
    }

    return normalizedPackageId.empty() ? defaultPackageId : normalizedPackageId;
}

std::vector<std::string> AssetFileSystem::expandPackageAliasCandidates(const std::string &virtualPath)
{
    std::vector<std::string> candidates;

    const auto addAliases = [&virtualPath, &candidates](const auto &aliases)
    {
        for (const VirtualPathAlias &alias : aliases)
        {
            const std::string legacyPrefix = alias.pLegacyPrefix;

            if (virtualPath == legacyPrefix)
            {
                candidates.emplace_back(alias.pPackagePrefix);
                continue;
            }

            const std::string legacyDirectoryPrefix = legacyPrefix + "/";

            if (virtualPath.starts_with(legacyDirectoryPrefix))
            {
                candidates.emplace_back(
                    std::string(alias.pPackagePrefix) + virtualPath.substr(legacyPrefix.size()));
            }
        }
    };

    addAliases(PackagePathAliases);
    addAliases(RootPathAliases);
    return candidates;
}

AssetScaleCategory AssetFileSystem::assetScaleCategoryForVirtualPath(const std::string &virtualPath)
{
    if (virtualPath.starts_with("engine/"))
    {
        return assetScaleCategoryForVirtualPath(virtualPath.substr(7));
    }
    if (virtualPath.starts_with("worlds/"))
    {
        const size_t separator = virtualPath.find('/', 7);
        if (separator != std::string::npos)
        {
            return assetScaleCategoryForVirtualPath(virtualPath.substr(separator + 1));
        }
    }

    if (virtualPath == SkyTextureDirectoryName
        || virtualPath.starts_with(std::string(SkyTextureDirectoryName) + "/"))
    {
        return AssetScaleCategory::Sky;
    }

    for (const TieredAssetDirectory &tieredDirectory : TieredAssetDirectories)
    {
        const std::string canonicalDirectory = tieredDirectory.pCanonicalDirectory;

        if (virtualPath == canonicalDirectory)
        {
            return tieredDirectory.category;
        }

        const std::string directoryPrefix = canonicalDirectory + "/";

        if (virtualPath.starts_with(directoryPrefix))
        {
            return tieredDirectory.category;
        }
    }

    return AssetScaleCategory::Textures;
}

std::string AssetFileSystem::baseTieredVirtualPath(const std::string &virtualPath)
{
    if (virtualPath == SkyTextureDirectoryName
        || virtualPath.starts_with(std::string(SkyTextureDirectoryName) + "/"))
    {
        if (virtualPath == SkyTextureDirectoryName)
        {
            return TexturesDirectoryName;
        }

        return std::string(TexturesDirectoryName) + virtualPath.substr(std::string(SkyTextureDirectoryName).size());
    }

    return virtualPath;
}

std::string AssetFileSystem::remapTieredVirtualPath(
    const std::string &virtualPath,
    const AssetScaleProfile &assetScaleProfile)
{
    if (virtualPath.starts_with("engine/"))
    {
        return "engine/" + remapTieredVirtualPath(virtualPath.substr(7), assetScaleProfile);
    }
    if (virtualPath.starts_with("worlds/"))
    {
        const size_t separator = virtualPath.find('/', 7);
        if (separator != std::string::npos)
        {
            return virtualPath.substr(0, separator + 1)
                + remapTieredVirtualPath(virtualPath.substr(separator + 1), assetScaleProfile);
        }
    }
    if (virtualPath == SkyTextureDirectoryName
        || virtualPath.starts_with(std::string(SkyTextureDirectoryName) + "/"))
    {
        const AssetScaleTier assetScaleTier =
            assetScaleTierForCategory(assetScaleProfile, AssetScaleCategory::Sky);
        const std::string remappedDirectory =
            std::string(TexturesDirectoryName) + assetScaleTierDirectorySuffix(assetScaleTier);

        if (virtualPath == SkyTextureDirectoryName)
        {
            return remappedDirectory;
        }

        return remappedDirectory + virtualPath.substr(std::string(SkyTextureDirectoryName).size());
    }

    for (const TieredAssetDirectory &tieredDirectory : TieredAssetDirectories)
    {
        const std::string canonicalDirectory = tieredDirectory.pCanonicalDirectory;

        if (virtualPath != canonicalDirectory && !virtualPath.starts_with(canonicalDirectory + "/"))
        {
            continue;
        }

        const AssetScaleTier assetScaleTier =
            assetScaleTierForCategory(assetScaleProfile, tieredDirectory.category);

        if (assetScaleTier == AssetScaleTier::X1)
        {
            return virtualPath;
        }

        const std::string directorySuffix = assetScaleTierDirectorySuffix(assetScaleTier);

        if (virtualPath == canonicalDirectory)
        {
            return canonicalDirectory + directorySuffix;
        }

        return canonicalDirectory + directorySuffix + virtualPath.substr(canonicalDirectory.size());
    }

    return virtualPath;
}
}
