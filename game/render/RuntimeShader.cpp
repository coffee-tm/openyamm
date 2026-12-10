#include "game/render/RuntimeShader.h"

#include "engine/SwitchTrace.h"

#include <SDL3/SDL.h>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>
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
// Where Mesa was told to keep compiled shaders (GameApplication points both cache variables here before the window
// exists). Counting the files is the only way to tell a cache that works from one that silently does not: a driver
// built without the disk cache reports no error, it simply compiles again, and the card stays empty. A directory that
// never grows while [shader-cost] reports seconds says the seconds will be paid on every map of every session.
void reportShaderCacheIfChanged(const char *pWhen)
{
    static uint64_t lastFiles = ~uint64_t(0);
    static uint64_t lastBytes = ~uint64_t(0);

    const std::filesystem::path directory = "sdmc:/switch/openyamm/cache/mesa";
    std::error_code error;
    uint64_t files = 0;
    uint64_t bytes = 0;
    if (std::filesystem::exists(directory, error))
    {
        for (const std::filesystem::directory_entry &entry : std::filesystem::recursive_directory_iterator(directory, error))
        {
            if (!entry.is_regular_file(error))
            {
                continue;
            }
            ++files;
            bytes += static_cast<uint64_t>(entry.file_size(error));
        }
    }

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
}
}
