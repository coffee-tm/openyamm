#pragma once

#include <bgfx/bgfx.h>
#include <cstddef>
#include <filesystem>

namespace OpenYAMM::Game
{
// Prints "[shader-id] <name> hash=0x<hash> bytes=<n>" once per shader name, with the murmur2 hash bgfx reports for
// the same bytes in the GL renderer's [glshader]/[glprog] lines. Every loader (runtime programs, the outdoor
// renderer, IndoorRenderer, the menu) reports through this so a render-thread compile can be joined to its name.
void reportShaderSourceHash(const char *pName, const void *pData, size_t size);
std::filesystem::path getShaderPath(bgfx::RendererType::Enum rendererType, const char *pShaderName);
bgfx::ProgramHandle loadRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName);
// The outdoor renderer's loader (logs each shader byte count on a miss under the Switch memory probe). Both entry
// points share one process-wide program cache keyed by the vertex+fragment shader pair.
bgfx::ProgramHandle loadOutdoorRuntimeProgram(const char *pVertexShaderName, const char *pFragmentShaderName);
}
