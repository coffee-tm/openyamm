#pragma once

#include <bgfx/bgfx.h>
#include <filesystem>

namespace OpenYAMM::Game
{
std::filesystem::path getShaderPath(bgfx::RendererType::Enum rendererType, const char *pShaderName);
bgfx::ProgramHandle loadRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName);
// The outdoor renderer's loader (logs each shader byte count on a miss under the Switch memory probe). Both entry
// points share one process-wide program cache keyed by the vertex+fragment shader pair.
bgfx::ProgramHandle loadOutdoorRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName);
}
