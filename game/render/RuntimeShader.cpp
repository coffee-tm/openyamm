#include "game/render/RuntimeShader.h"

#include "engine/BgfxContext.h"
#include "engine/SwitchMemoryProbe.h"
#include "engine/SwitchTrace.h"

#include <bx/hash.h>
#include <SDL3/SDL.h>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace OpenYAMM::Game
{
namespace
{
// std::filesystem::exists(path) throws when the call fails for any reason other than "not there", and one of the
// roots below is "romfs:/" on Switch. An NRO with no embedded ROMFS - every build from this repository - and an
// emulator that reports romfs:/ as SDL_GetBasePath() both have no romfs device at all, so the plain exists() fails
// with ENODEV and takes the process down before the SD-card roots that do hold the shaders are ever tried.
// Ask with an error code and read "cannot tell" as "not there".
bool shaderExists(const std::filesystem::path &path)
{
    std::error_code error;
    return std::filesystem::exists(path, error);
}

#if defined(OPENYAMM_SWITCH)
// Where Mesa keeps compiled shaders. GameApplication asks for sdmc:/switch/openyamm/cache/mesa through
// MESA_SHADER_CACHE_DIR, but devkitPro's newlib has no setenv (the Switch compat shim stubs it out), so Mesa 26
// (mesa-switch) falls back to its own Switch default, sdmc:/.mesa. bgfx's own program-binary cache (log lines
// [prog-binary], keyed by shader pair) keeps its blobs in sdmc:/switch/openyamm/cache/programs instead. Counting the
// files is how to tell a cache that works from one that silently does not: a driver built without the disk cache
// reports no error, it simply compiles again, and the card stays empty. A directory that never grows while [glprog]
// reports seconds says the seconds will be paid on every map of every session.
void countShaderCacheFiles(const char *pDirectory, uint64_t &files, uint64_t &bytes)
{
    std::error_code error;
    if (!std::filesystem::exists(pDirectory, error) || error)
    {
        return;
    }
    std::filesystem::recursive_directory_iterator iterator(pDirectory, error);
    if (error)
    {
        return;
    }
    const std::filesystem::recursive_directory_iterator end;
    while (!error && iterator != end)
    {
        const std::filesystem::directory_entry &entry = *iterator;
        std::error_code entryError;
        // file_size() on a failing entry returns uintmax_t(-1): adding that unchecked turned the byte total into
        // 18446744073709551614 in build 233. Count only an entry whose type and size both came back clean.
        if (entry.is_regular_file(entryError) && !entryError)
        {
            const std::uintmax_t size = entry.file_size(entryError);
            if (!entryError)
            {
                ++files;
                bytes += static_cast<uint64_t>(size);
            }
        }
        iterator.increment(error);
    }
}

void reportShaderCacheIfChanged(const char *pWhen)
{
    static uint64_t lastFiles = ~uint64_t(0);
    static uint64_t lastBytes = ~uint64_t(0);

    uint64_t files = 0;
    uint64_t bytes = 0;
    countShaderCacheFiles("sdmc:/.mesa", files, bytes);
    countShaderCacheFiles("sdmc:/switch/openyamm/cache/mesa", files, bytes);
    countShaderCacheFiles("sdmc:/switch/openyamm/cache/programs", files, bytes);

    if (files == lastFiles && bytes == lastBytes)
    {
        return;
    }
    lastFiles = files;
    lastBytes = bytes;
    std::cout << "[shader-cache] " << pWhen << " files=" << files << " bytes=" << bytes
              << (files == 0 ? " (nothing written: every map compiles from scratch)" : "") << std::endl;
}
#endif

// Compiled programs live for the process, not for one view: every map load builds the same ~45 outdoor programs, and
// Mesa compiles their GLSL on the render thread again for each new program object (the card's disk cache never grew:
// [shader-cache] reported files=0 after every compile). Keying by the shader pair means a switch back to a map, or a
// second view of the same map, gets the linked program straight back. The cache owns the handles; views release
// theirs through BgfxContext::releaseProgramHandle(), which leaves retained handles alone.
std::map<std::string, bgfx::ProgramHandle> g_cachedPrograms;
bool g_programCacheHookRegistered = false;

void clearCachedProgramsOnBgfxShutdown()
{
    g_cachedPrograms.clear();
    g_programCacheHookRegistered = false;
}

template <typename Loader>
bgfx::ProgramHandle loadCachedProgram(
    const char *pVertexShaderName, const char *pFragmentShaderName, Loader &&loadUncached)
{
    if (!g_programCacheHookRegistered)
    {
        Engine::BgfxContext::setRetainedProgramReleaseHook(&clearCachedProgramsOnBgfxShutdown);
        g_programCacheHookRegistered = true;
    }
    const std::string key = std::string(pVertexShaderName) + '+' + pFragmentShaderName;
    const auto found = g_cachedPrograms.find(key);
    if (found != g_cachedPrograms.end() && bgfx::isValid(found->second))
    {
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        std::cout << "[prog-cache] hit " << key << std::endl;
#endif
        return found->second;
    }

    const bgfx::ProgramHandle program = loadUncached();
    if (bgfx::isValid(program))
    {
        Engine::BgfxContext::retainProgramHandle(program);
        g_cachedPrograms[key] = program;
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
        std::cout << "[prog-cache] miss " << key << " handle=" << program.idx << std::endl;
#endif
    }
    return program;
}
}

void reportShaderSourceHash(const char *pName, const void *pData, size_t size)
{
    if (!Engine::diagnosticsEnabled())
    {
        return;
    }
    static std::unordered_set<std::string> reported;
    if (!reported.insert(pName).second)
    {
        return;
    }
    const uint32_t hash = bx::hash<bx::HashMurmur2A>(pData, static_cast<uint32_t>(size));
    std::cout << "[shader-id] " << pName << " hash=0x" << std::hex << hash << std::dec
              << " bytes=" << size << std::endl;
}

std::filesystem::path getShaderPath(bgfx::RendererType::Enum rendererType, const char *pShaderName)
{
    const std::filesystem::path configuredShaderRoot = OPENYAMM_BGFX_SHADER_DIR;
    std::string rendererDirectory;

    switch (rendererType)
    {
    case bgfx::RendererType::Direct3D11:
        rendererDirectory = "dxbc";
        break;

    case bgfx::RendererType::OpenGL:
        rendererDirectory = "glsl";
        break;

    case bgfx::RendererType::OpenGLES:
        rendererDirectory = "essl";
        break;

    case bgfx::RendererType::Vulkan:
        rendererDirectory = "spirv";
        break;

    case bgfx::RendererType::Metal:
        rendererDirectory = "metal";
        break;

    default:
        return {};
    }

    const std::filesystem::path shaderName =
        std::filesystem::path(rendererDirectory) / (std::string(pShaderName) + ".bin");

    if (configuredShaderRoot.is_absolute())
    {
        return configuredShaderRoot / shaderName;
    }

    // The SD card comes first. On Switch the shaders sit beside the NRO as runtime/shaders, and the process working
    // directory is the user data folder (sdmc:/switch/openyamm), so these roots are the ones that actually hold the
    // files. SDL_GetBasePath() is "romfs:/" there, and an NRO without an embedded ROMFS has nothing under it - asking
    // it first used to decide the whole lookup, so a shader that only lives in the base path is now the last resort.
    std::vector<std::filesystem::path> candidates;

    std::error_code workingDirectoryError;
    const std::filesystem::path workingDirectory = std::filesystem::current_path(workingDirectoryError);

    if (!workingDirectoryError)
    {
        candidates.push_back(workingDirectory / configuredShaderRoot / shaderName);
        candidates.push_back(workingDirectory / "assets" / configuredShaderRoot / shaderName);
        // An early Switch package shipped the shaders in a bare shaders/ folder.
        candidates.push_back(workingDirectory / "shaders" / shaderName);
    }

    if (const char *pBasePath = SDL_GetBasePath())
    {
        const std::filesystem::path executableRoot = pBasePath;
        candidates.push_back(executableRoot / configuredShaderRoot / shaderName);
        candidates.push_back(executableRoot / ".." / configuredShaderRoot / shaderName);
    }

    for (const std::filesystem::path &candidate : candidates)
    {
        if (shaderExists(candidate))
        {
#if OPENYAMM_SWITCH_TRACE
            // Once is enough: the root a build resolves from is the first thing to check when a shader set is suspect.
            static bool reportedRoot = false;
            if (!reportedRoot)
            {
                reportedRoot = true;
                std::cout << "[shader] " << pShaderName << " -> " << candidate << std::endl;
            }
#endif
            return candidate;
        }
    }

    // Nothing matched: name every root once. "Failed to read shader: romfs:/runtime/shaders/essl/..." on its own does
    // not say whether the file is missing from the package or whether the root was never right for this build.
    std::cerr << "Shader " << pShaderName << " not found, looked in:";
    for (const std::filesystem::path &candidate : candidates)
    {
        std::cerr << "\n  " << candidate;
    }
    std::cerr << std::endl;

    return candidates.empty() ? configuredShaderRoot / shaderName : candidates.front();
}


bgfx::ProgramHandle loadRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName)
{
    return loadCachedProgram(pVertexShaderName, pFragmentShaderName, [&]() -> bgfx::ProgramHandle
    {
        // The two halves of a load cost very different things: createShader is where the driver compiles the GLSL text
        // (Mesa's frontend and NIR on the console), createProgram is where it links the pair. Timing them together would
        // hide a 2 s compile behind a 10 ms link, so both are kept.
        const auto loadShader = [](const char *pName, uint64_t &bytesLoaded, int64_t &compileMilliseconds) -> bgfx::ShaderHandle
        {
            const std::filesystem::path path = getShaderPath(bgfx::getRendererType(), pName);
            std::ifstream stream(path, std::ios::binary);
            const std::vector<char> bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
            if (bytes.empty())
            {
                std::cerr << "Failed to read shader: " << path << '\n';
                return BGFX_INVALID_HANDLE;
            }
            reportShaderSourceHash(pName, bytes.data(), bytes.size());
            bytesLoaded = uint64_t(bytes.size());
#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
            // Printed before the driver sees the source: on the Switch build the ESSL programs are GLSL text that the
            // driver compiles at createShader, and that compiler is the deepest call chain in the load, so the last line
            // here names the shader whose compilation did not come back.
            std::cout << "[shader] " << pName << " " << bytes.size() << " B" << std::endl;
#endif
            const auto compileBegin = std::chrono::steady_clock::now();
            const bgfx::ShaderHandle handle = bgfx::createShader(bgfx::copy(bytes.data(), uint32_t(bytes.size())));
#if defined(OPENYAMM_SWITCH)
            compileMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - compileBegin).count();
#else
            (void)compileBegin;
#endif
            return handle;
        };
#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
        std::cout << "[prog] " << pVertexShaderName << '+' << pFragmentShaderName << std::endl;
#endif
#if defined(OPENYAMM_SWITCH)
        // The reading before this program: the pair of lines around a compile is what says whether the card's cache grew.
        reportShaderCacheIfChanged("before");
#endif
        const auto programBegin = std::chrono::steady_clock::now();
        uint64_t vertexBytes = 0;
        uint64_t fragmentBytes = 0;
        int64_t vertexCompileMilliseconds = 0;
        int64_t fragmentCompileMilliseconds = 0;
        const bgfx::ShaderHandle vertex = loadShader(pVertexShaderName, vertexBytes, vertexCompileMilliseconds);
        const bgfx::ShaderHandle fragment = loadShader(pFragmentShaderName, fragmentBytes, fragmentCompileMilliseconds);
        if (!bgfx::isValid(vertex) || !bgfx::isValid(fragment))
        {
            if (bgfx::isValid(vertex))
            {
                bgfx::destroy(vertex);
            }
            if (bgfx::isValid(fragment))
            {
                bgfx::destroy(fragment);
            }
            return BGFX_INVALID_HANDLE;
        }
        const auto linkBegin = std::chrono::steady_clock::now();
        const bgfx::ProgramHandle program = bgfx::createProgram(vertex, fragment, true);
        const int64_t linkMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - linkBegin).count();
#if defined(OPENYAMM_SWITCH) && OPENYAMM_SWITCH_TRACE
        std::cout << "[prog] ok " << pVertexShaderName << '+' << pFragmentShaderName
                  << " valid=" << (bgfx::isValid(program) ? 1 : 0) << std::endl;
#endif
#if defined(OPENYAMM_SWITCH)
        // One line per program, always, because the total is what decides whether a map's first load is worth attacking:
        // 40 programs at 300 ms each is twelve seconds that no draw-call work can reach. The four numbers separate a
        // compile (cache miss) from a link, and a second run of the same map that still reports large vs_ms/fs_ms is a
        // cache that is not being read.
        const int64_t totalMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - programBegin).count();
        std::cout << "[shader-cost] " << pVertexShaderName << '+' << pFragmentShaderName
                  << " vs_bytes=" << vertexBytes << " fs_bytes=" << fragmentBytes
                  << " vs_ms=" << vertexCompileMilliseconds << " fs_ms=" << fragmentCompileMilliseconds
                  << " link_ms=" << linkMilliseconds << " total_ms=" << totalMilliseconds << std::endl;
        reportShaderCacheIfChanged("after");
#endif
        return program;
    });
}

bgfx::ProgramHandle loadOutdoorRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName)
{
    return loadCachedProgram(pVertexShaderName, pFragmentShaderName, [&]() -> bgfx::ProgramHandle
    {
        const auto loadShaderHandle = [](const char *pShaderName) -> bgfx::ShaderHandle
        {
            const std::filesystem::path shaderPath = getShaderPath(bgfx::getRendererType(), pShaderName);
            if (shaderPath.empty())
            {
                return BGFX_INVALID_HANDLE;
            }
            std::ifstream stream(shaderPath, std::ios::binary);
            const std::vector<uint8_t> shaderBytes((std::istreambuf_iterator<char>(stream)),
                std::istreambuf_iterator<char>());
            if (shaderBytes.empty())
            {
                std::cerr << "Failed to read shader: " << shaderPath << '\n';
                return BGFX_INVALID_HANDLE;
            }
            reportShaderSourceHash(pShaderName, shaderBytes.data(), shaderBytes.size());
            const bgfx::Memory *pShaderMemory =
                bgfx::copy(shaderBytes.data(), static_cast<uint32_t>(shaderBytes.size()));
#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
            // These programs are built on the way into the first world frame, and unlike the water program they printed
            // nothing. On the Switch build the ESSL pair is GLSL text that Mesa compiles inside createShader/createProgram,
            // which is the deepest call chain here, so the last line names the program whose compile did not come back.
            std::cout << "[prog] " << pShaderName << ' ' << shaderBytes.size() << " B tid=0x" << std::hex
                      << static_cast<uint64_t>(Engine::SwitchProbe::threadId()) << std::dec << std::endl;
#endif
            return bgfx::createShader(pShaderMemory);
        };
        const bgfx::ShaderHandle vertexShaderHandle = loadShaderHandle(pVertexShaderName);
        const bgfx::ShaderHandle fragmentShaderHandle = loadShaderHandle(pFragmentShaderName);
        if (!bgfx::isValid(vertexShaderHandle) || !bgfx::isValid(fragmentShaderHandle))
        {
            std::cerr << "Failed to create outdoor shaders: " << pVertexShaderName << " ("
                      << bgfx::isValid(vertexShaderHandle) << ") + " << pFragmentShaderName << " ("
                      << bgfx::isValid(fragmentShaderHandle) << ")\n";
            if (bgfx::isValid(vertexShaderHandle))
            {
                bgfx::destroy(vertexShaderHandle);
            }
            if (bgfx::isValid(fragmentShaderHandle))
            {
                bgfx::destroy(fragmentShaderHandle);
            }
            return bgfx::ProgramHandle{bgfx::kInvalidHandle};
        }
        const bgfx::ProgramHandle program = bgfx::createProgram(vertexShaderHandle, fragmentShaderHandle, true);
        if (!bgfx::isValid(program))
        {
            std::cerr << "Failed to link outdoor shaders: " << pVertexShaderName << " + " << pFragmentShaderName << '\n';
        }
        return program;
    });
}
}
