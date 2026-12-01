#include "game/render/RuntimeShader.h"

#include <SDL3/SDL.h>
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
            // Once is enough: the root a build resolves from is the first thing to check when a shader set is suspect.
            static bool reportedRoot = false;
            if (!reportedRoot)
            {
                reportedRoot = true;
                std::cout << "[shader] " << pShaderName << " -> " << candidate << std::endl;
            }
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
    const auto loadShader = [](const char *pName) -> bgfx::ShaderHandle
    {
        const std::filesystem::path path = getShaderPath(bgfx::getRendererType(), pName);
        std::ifstream stream(path, std::ios::binary);
        const std::vector<char> bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        if (bytes.empty())
        {
            std::cerr << "Failed to read shader: " << path << '\n';
            return BGFX_INVALID_HANDLE;
        }
#if defined(OPENYAMM_SWITCH)
        // Printed before the driver sees the source: on the Switch build the ESSL programs are GLSL text that the
        // driver compiles at createShader, and that compiler is the deepest call chain in the load, so the last line
        // here names the shader whose compilation did not come back.
        std::cout << "[shader] " << pName << " " << bytes.size() << " B" << std::endl;
#endif
        return bgfx::createShader(bgfx::copy(bytes.data(), uint32_t(bytes.size())));
    };
#if defined(OPENYAMM_SWITCH)
    std::cout << "[prog] " << pVertexShaderName << '+' << pFragmentShaderName << std::endl;
#endif
    const bgfx::ShaderHandle vertex = loadShader(pVertexShaderName);
    const bgfx::ShaderHandle fragment = loadShader(pFragmentShaderName);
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
    const bgfx::ProgramHandle program = bgfx::createProgram(vertex, fragment, true);
#if defined(OPENYAMM_SWITCH)
    std::cout << "[prog] ok " << pVertexShaderName << '+' << pFragmentShaderName
              << " valid=" << (bgfx::isValid(program) ? 1 : 0) << std::endl;
#endif
    return program;
}
}
