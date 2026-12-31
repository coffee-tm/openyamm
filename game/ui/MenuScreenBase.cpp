#include "game/ui/MenuScreenBase.h"
#include "engine/BgfxContext.h"
#include "engine/ImageAssetLoader.h"
#include "engine/render/CookedTexture.h"
#include "engine/Utf8Text.h"
#include "game/render/RuntimeShader.h"
#include "game/render/TextureFiltering.h"
#include "game/ui/UiLayoutManager.h"

#include <SDL3/SDL.h>
#include <bx/math.h>

#include <algorithm>
#include <cmath>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace OpenYAMM::Game
{
namespace
{
// [MenuPerf] once a second while a menu screen renders: frames, the time inside renderFrame() and inside its final
// draw-list submit (flushDrawList), the submitted draw-list commands/vertices and dynamic texture uploads. The rest
// of a menu frame's cost (bgfx::frame and the GL driver) shows in [FramePerf]/[GameFramePerf]; together they say
// whether a slow menu is CPU drawing, submission or the driver.
uint64_t menuTextureUploadCount = 0;

struct MenuPerfCounters
{
    uint64_t windowStartNanoseconds = 0;
    uint64_t frames = 0;
    uint64_t totalFrameNanoseconds = 0;
    uint64_t totalFlushNanoseconds = 0;
    uint64_t maxFlushNanoseconds = 0;
    uint64_t totalCommands = 0;
    uint64_t totalVertices = 0;
    uint64_t uploadsAtWindowStart = 0;

    void record(uint64_t frameNanoseconds, uint64_t flushNanoseconds, uint64_t commands, uint64_t vertices)
    {
        const uint64_t nowNanoseconds = SDL_GetTicksNS();

        if (windowStartNanoseconds == 0)
        {
            windowStartNanoseconds = nowNanoseconds;
            uploadsAtWindowStart = menuTextureUploadCount;
        }

        ++frames;
        totalFrameNanoseconds += frameNanoseconds;
        totalFlushNanoseconds += flushNanoseconds;
        maxFlushNanoseconds = std::max(maxFlushNanoseconds, flushNanoseconds);
        totalCommands += commands;
        totalVertices += vertices;

        if (nowNanoseconds - windowStartNanoseconds < 1000ULL * 1000 * 1000)
        {
            return;
        }

        std::cout << "[MenuPerf] frames=" << frames
                  << " avg_frame_us=" << totalFrameNanoseconds / frames / 1000
                  << " avg_flush_us=" << totalFlushNanoseconds / frames / 1000
                  << " max_flush_us=" << maxFlushNanoseconds / 1000
                  << " avg_cmds=" << totalCommands / frames
                  << " avg_vertices=" << totalVertices / frames
                  << " texture_uploads=" << (menuTextureUploadCount - uploadsAtWindowStart)
                  << std::endl;
        *this = {};
    }
};

MenuPerfCounters menuPerfCounters;

std::string toLowerCopy(const std::string &value)
{
    std::string normalized = value;

    for (char &character : normalized)
    {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    return normalized;
}

bool isIndependentOutlineFont(const std::string &fontName)
{
    const std::string name = toLowerCopy(fontName);
    return name.starts_with("menu_") || name == "fondamento" || name == "alegreya_semibold";
}

// The draw list's vertex: HudVertex as bgfx reads it (x, y and the alpha cut as the position), the same layout the
// HUD's draw list uses for vs_hud / fs_hud.
const bgfx::VertexLayout &menuDrawListVertexLayout()
{
    static const bgfx::VertexLayout layout = []()
    {
        bgfx::VertexLayout result;
        result.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
            .end();
        return result;
    }();

    return layout;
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

    std::vector<std::filesystem::path> candidates;

    if (const char *pBasePath = SDL_GetBasePath())
    {
        const std::filesystem::path executableRoot = pBasePath;
        candidates.push_back(executableRoot / configuredShaderRoot / shaderName);
        candidates.push_back(executableRoot / ".." / configuredShaderRoot / shaderName);
    }

    // Switch: the game assets live on a ROMFS/PhysFS device or under the SD-card asset root, neither of which
    // SDL_GetBasePath() reports. The working directory is the user data folder, whose "assets" is the default SD root.
    candidates.push_back(std::filesystem::path("romfs:/") / configuredShaderRoot / shaderName);

    std::error_code workingDirectoryError;
    const std::filesystem::path workingDirectory = std::filesystem::current_path(workingDirectoryError);

    if (!workingDirectoryError)
    {
        candidates.push_back(workingDirectory / configuredShaderRoot / shaderName);
        candidates.push_back(workingDirectory / "assets" / configuredShaderRoot / shaderName);
    }

    std::error_code existsError;

    for (const std::filesystem::path &candidate : candidates)
    {
        if (std::filesystem::exists(candidate, existsError))
        {
            return candidate;
        }
    }

    return candidates.empty() ? configuredShaderRoot / shaderName : candidates.front();
}

std::vector<uint8_t> readBinaryFile(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);

    if (!input)
    {
        return {};
    }

    input.seekg(0, std::ios::end);
    const std::streamsize size = input.tellg();
    input.seekg(0, std::ios::beg);

    if (size <= 0)
    {
        return {};
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(size));

    if (!input.read(reinterpret_cast<char *>(bytes.data()), size))
    {
        return {};
    }

    return bytes;
}

bgfx::ShaderHandle loadShader(const char *pShaderName)
{
    const std::filesystem::path shaderPath = getShaderPath(bgfx::getRendererType(), pShaderName);

    if (shaderPath.empty())
    {
        return BGFX_INVALID_HANDLE;
    }

    const std::vector<uint8_t> shaderBytes = readBinaryFile(shaderPath);

    if (shaderBytes.empty())
    {
        std::cerr << "MenuScreenBase could not read shader: " << shaderPath << '\n';
        return BGFX_INVALID_HANDLE;
    }

    reportShaderSourceHash(pShaderName, shaderBytes.data(), shaderBytes.size());
    const bgfx::Memory *pMemory = bgfx::copy(shaderBytes.data(), static_cast<uint32_t>(shaderBytes.size()));
    return bgfx::createShader(pMemory);
}

bgfx::ProgramHandle loadProgram(const char *pVertexShaderName, const char *pFragmentShaderName)
{
    const bgfx::ShaderHandle vertexShader = loadShader(pVertexShaderName);
    const bgfx::ShaderHandle fragmentShader = loadShader(pFragmentShaderName);

    if (!bgfx::isValid(vertexShader) || !bgfx::isValid(fragmentShader))
    {
        if (bgfx::isValid(vertexShader))
        {
            bgfx::destroy(vertexShader);
        }

        if (bgfx::isValid(fragmentShader))
        {
            bgfx::destroy(fragmentShader);
        }

        return BGFX_INVALID_HANDLE;
    }

    return bgfx::createProgram(vertexShader, fragmentShader, true);
}

std::optional<std::vector<uint8_t>> loadTexturePixelsBgra(
    const std::vector<uint8_t> &bytes,
    const std::string &path,
    int &width,
    int &height)
{
    Engine::ImageDecodeOptions decodeOptions = {};
    decodeOptions.applyMagentaTransparencyKey = true;
    decodeOptions.applyTealTransparencyKey = true;
    std::optional<Engine::ImagePixelsBgra> image = Engine::decodeImagePixelsBgra(bytes, path, decodeOptions);

    if (!image)
    {
        return std::nullopt;
    }

    // Preserve legacy menu color keys, including PNG replacements with PCX/BMP names.
    const std::string lowerPath = toLowerCopy(path);
    const bool isPcx = lowerPath.ends_with(".pcx");
    const bool isBmp = lowerPath.ends_with(".bmp");
    if (isPcx || isBmp)
    {
        for (size_t offset = 0; offset < image->pixels.size(); offset += 4)
        {
            const uint8_t blue = image->pixels[offset];
            const uint8_t green = image->pixels[offset + 1];
            const uint8_t red = image->pixels[offset + 2];
            const bool isPinkKey = red >= 248 && green >= 48 && green <= 64 && blue >= 248;
            const bool isBlueKey = isPcx && red <= 8 && green <= 8 && blue >= 248;
            if (isPinkKey || isBlueKey)
            {
                image->pixels[offset + 3] = 0;
            }
        }
    }

    width = image->width;
    height = image->height;
    return std::move(image->pixels);
}
}

bgfx::VertexLayout MenuScreenBase::MenuVertex::ms_layout;
std::vector<MenuScreenBase::TextureHandle> MenuScreenBase::s_textureHandles;
std::vector<MenuScreenBase::DynamicTextureHandle> MenuScreenBase::s_dynamicTextureHandles;
std::unordered_map<std::string, size_t> MenuScreenBase::s_textureIndexByName;
int MenuScreenBase::s_fontFrameWidth = 0;
int MenuScreenBase::s_fontFrameHeight = 0;
std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
    MenuScreenBase::s_directoryEntriesByPath;
std::unordered_map<std::string, std::optional<std::string>> MenuScreenBase::s_resolvedTexturePaths;
uint64_t MenuScreenBase::s_assetContentGeneration = 0;

void MenuScreenBase::MenuVertex::init()
{
    ms_layout.begin()
        .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
        .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
        .end();
}

MenuScreenBase::MenuScreenBase(const Engine::AssetFileSystem &assetFileSystem)
    : m_pAssetFileSystem(&assetFileSystem)
{
}

MenuScreenBase::~MenuScreenBase()
{
    destroyRendererResources();
}

void MenuScreenBase::shutdownSharedResources()
{
    releaseSharedTextures();
    SharedFontCache::release(Engine::BgfxContext::isBgfxInitialized());
}

void MenuScreenBase::releaseSharedTextures()
{
    const bool destroyGpu = Engine::BgfxContext::isBgfxInitialized();

    for (TextureHandle &textureHandle : s_textureHandles)
    {
        if (destroyGpu && bgfx::isValid(textureHandle.handle))
        {
            bgfx::destroy(textureHandle.handle);
        }
    }

    for (DynamicTextureHandle &textureHandle : s_dynamicTextureHandles)
    {
        if (destroyGpu && bgfx::isValid(textureHandle.handle))
        {
            bgfx::destroy(textureHandle.handle);
        }
    }

    s_textureHandles.clear();
    s_textureIndexByName.clear();
    s_resolvedTexturePaths.clear();
    s_dynamicTextureHandles.clear();
    s_directoryEntriesByPath.clear();
}

void MenuScreenBase::releaseTexturesIfAssetsChanged()
{
    // Menu art lives for the whole run; a world switch or an asset edit changes what its names resolve to.
    if (m_pAssetFileSystem != nullptr && m_pAssetFileSystem->contentGeneration() != s_assetContentGeneration)
    {
        releaseSharedTextures();
        s_assetContentGeneration = m_pAssetFileSystem->contentGeneration();
    }
}

void MenuScreenBase::renderFrame(
    int width,
    int height,
    const GameplayInputFrame &inputFrame,
    float deltaSeconds)
{
    const uint64_t menuPerfFrameBeginNanoseconds = SDL_GetTicksNS();
    m_frameWidth = width;
    m_frameHeight = height;
    m_pInputFrame = &inputFrame;
    m_mouseWheelDelta = inputFrame.mouseWheelDelta;
    ensureRendererInitialized();
    releaseTexturesIfAssetsChanged();
    resizeFontCache(width, height);
    m_drawList.clear();

    m_mouseX = inputFrame.pointerX;
    m_mouseY = inputFrame.pointerY;
    m_leftMouseDown = inputFrame.leftMouseButton.held;
    m_rightMouseDown = inputFrame.rightMouseButton.held;

    bgfx::setViewRect(m_renderViewId, 0, 0, static_cast<uint16_t>(width), static_cast<uint16_t>(height));

    bgfx::setViewMode(m_renderViewId, bgfx::ViewMode::Sequential);
    bgfx::setViewClear(m_renderViewId, m_clearBackground ? BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH : BGFX_CLEAR_NONE,
                       0x000000ffu, 1.0f, 0);

    bgfx::touch(m_renderViewId);
    bgfx::dbgTextClear();

    float projectionMatrix[16];
    bx::mtxOrtho(
        projectionMatrix,
        0.0f,
        static_cast<float>(width),
        static_cast<float>(height),
        0.0f,
        0.0f,
        1000.0f,
        0.0f,
        bgfx::getCaps()->homogeneousDepth);
    bgfx::setViewTransform(m_renderViewId, nullptr, projectionMatrix);

    drawScreen(deltaSeconds);

#if defined(OPENYAMM_SWITCH)
    // The console has no system pointer, so a pad-driven cursor would move invisibly and the player could not tell
    // where a press lands. Draw a small crosshair: white while hovering, amber while the button is held.
    {
        constexpr float CursorArm = 10.0f;
        constexpr float CursorThickness = 2.0f;
        const uint32_t cursorShadow = 0xc0000000u;
        const uint32_t cursorColor = m_leftMouseDown ? 0xff00a0ffu : 0xffffffffu;
        const Rect cursorHorizontal{m_mouseX - CursorArm, m_mouseY - CursorThickness * 0.5f,
            CursorArm * 2.0f, CursorThickness};
        const Rect cursorVertical{m_mouseX - CursorThickness * 0.5f, m_mouseY - CursorArm,
            CursorThickness, CursorArm * 2.0f};
        const Rect cursorHorizontalShadow{cursorHorizontal.x - 1.0f, cursorHorizontal.y - 1.0f,
            cursorHorizontal.width + 2.0f, cursorHorizontal.height + 2.0f};
        const Rect cursorVerticalShadow{cursorVertical.x - 1.0f, cursorVertical.y - 1.0f,
            cursorVertical.width + 2.0f, cursorVertical.height + 2.0f};

        drawSolidRect(cursorHorizontalShadow, cursorShadow);
        drawSolidRect(cursorVerticalShadow, cursorShadow);
        drawSolidRect(cursorHorizontal, cursorColor);
        drawSolidRect(cursorVertical, cursorColor);
    }
#endif

    const uint64_t menuPerfCommands = m_drawList.commands().size();
    const uint64_t menuPerfVertices = m_drawList.vertices().size();
    const uint64_t menuPerfFlushBeginNanoseconds = SDL_GetTicksNS();
    flushDrawList();
    const uint64_t menuPerfFlushNanoseconds = SDL_GetTicksNS() - menuPerfFlushBeginNanoseconds;

    menuPerfCounters.record(
        SDL_GetTicksNS() - menuPerfFrameBeginNanoseconds,
        menuPerfFlushNanoseconds,
        menuPerfCommands,
        menuPerfVertices);

    m_leftMouseDownPrevious = m_leftMouseDown;
    m_rightMouseDownPrevious = m_rightMouseDown;
    m_pInputFrame = nullptr;
}

const Engine::AssetFileSystem &MenuScreenBase::assetFileSystem() const
{
    return *m_pAssetFileSystem;
}

int MenuScreenBase::frameWidth() const
{
    return m_frameWidth;
}

int MenuScreenBase::frameHeight() const
{
    return m_frameHeight;
}

float MenuScreenBase::mouseX() const
{
    return m_mouseX;
}

float MenuScreenBase::mouseY() const
{
    return m_mouseY;
}

float MenuScreenBase::mouseWheelDelta() const
{
    return m_mouseWheelDelta;
}

bool MenuScreenBase::leftMouseDown() const
{
    return m_leftMouseDown;
}

bool MenuScreenBase::leftMouseJustPressed() const
{
    return m_leftMouseDown && !m_leftMouseDownPrevious;
}

bool MenuScreenBase::leftMouseJustReleased() const
{
    return !m_leftMouseDown && m_leftMouseDownPrevious;
}

bool MenuScreenBase::rightMouseDown() const
{
    return m_rightMouseDown;
}

bool MenuScreenBase::rightMouseJustPressed() const
{
    return m_rightMouseDown && !m_rightMouseDownPrevious;
}

bool MenuScreenBase::rightMouseJustReleased() const
{
    return !m_rightMouseDown && m_rightMouseDownPrevious;
}

bool MenuScreenBase::isScancodeHeld(SDL_Scancode scancode) const
{
    return m_pInputFrame != nullptr && m_pInputFrame->isScancodeHeld(scancode);
}

const GameplayInputFrame &MenuScreenBase::inputFrame() const
{
    return *m_pInputFrame;
}

void MenuScreenBase::setRenderViewId(uint16_t viewId)
{
    m_renderViewId = viewId;
}

void MenuScreenBase::setClearBackground(bool clearBackground)
{
    m_clearBackground = clearBackground;
}

void MenuScreenBase::drawTexture(const std::string &textureName, const Rect &rect)
{
    drawTextureColor(textureName, rect, 0xffffffffu);
}

void MenuScreenBase::drawTextureRegion(const std::string &textureName, const SourceRect &sourceRect, const Rect &rect)
{
    drawTextureRegionColor(textureName, sourceRect, rect, 0xffffffffu);
}

void MenuScreenBase::drawTextureColor(const std::string &textureName, const Rect &rect, uint32_t colorAbgr)
{
    drawTextureRegionColor(textureName, SourceRect{}, rect, colorAbgr);
}

void MenuScreenBase::drawPixelsBgra(
    const std::string &cacheKey,
    int width,
    int height,
    const std::vector<uint8_t> &pixelsBgra,
    const Rect &rect)
{
    if (width <= 0 || height <= 0 || pixelsBgra.empty())
    {
        return;
    }

    m_drawTint = 0xffffffffu;
    const bgfx::TextureHandle textureHandle = ensureDynamicTexture(cacheKey, width, height, pixelsBgra);

    if (!bgfx::isValid(textureHandle))
    {
        return;
    }

    const HudDrawState state =
        drawListState(textureHandle, TextureFilterProfile::Ui, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    const float left = rect.x;
    const float right = rect.x + rect.width;
    const float top = rect.y;
    const float bottom = rect.y + rect.height;
    addDrawQuad(
        state,
        {{
            {left, top, HudAlphaCutNone, 0.0f, 0.0f, 0xffffffffu},
            {right, top, HudAlphaCutNone, 1.0f, 0.0f, 0xffffffffu},
            {right, bottom, HudAlphaCutNone, 1.0f, 1.0f, 0xffffffffu},
            {left, bottom, HudAlphaCutNone, 0.0f, 1.0f, 0xffffffffu},
        }});
}

void MenuScreenBase::drawTextureHandle(
    bgfx::TextureHandle textureHandle, const Rect &rect, bool flipVertically, bool blendAlpha)
{
    (void)blendAlpha;
    m_drawTint = 0xffffffffu;
    if (!bgfx::isValid(textureHandle))
    {
        return;
    }

    const HudDrawState state =
        drawListState(textureHandle, TextureFilterProfile::Ui, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    const float left = rect.x;
    const float right = rect.x + rect.width;
    const float top = rect.y;
    const float bottom = rect.y + rect.height;
    const float topV = flipVertically ? 1.0f : 0.0f;
    const float bottomV = flipVertically ? 0.0f : 1.0f;
    addDrawQuad(
        state,
        {{
            {left, top, HudAlphaCutNone, 0.0f, topV, 0xffffffffu},
            {right, top, HudAlphaCutNone, 1.0f, topV, 0xffffffffu},
            {right, bottom, HudAlphaCutNone, 1.0f, bottomV, 0xffffffffu},
            {left, bottom, HudAlphaCutNone, 0.0f, bottomV, 0xffffffffu},
        }});
}

void MenuScreenBase::drawTextureRegionColor(
    const std::string &textureName,
    const SourceRect &sourceRect,
    const Rect &rect,
    uint32_t colorAbgr,
    float rotationRadians)
{
    const TextureHandle *pTexture = ensureTexture(textureName);

    if (pTexture == nullptr)
    {
        return;
    }

    const bgfx::TextureHandle textureHandle = pTexture->handle;
    m_drawTint = colorAbgr;

    if (!bgfx::isValid(textureHandle))
    {
        return;
    }

    const HudDrawState state =
        drawListState(textureHandle, pTexture->filterProfile, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    const float left = rect.x;
    const float right = rect.x + rect.width;
    const float top = rect.y;
    const float bottom = rect.y + rect.height;
    const bool useSourceRect = sourceRect.width > 0.0f && sourceRect.height > 0.0f;
    const float uScale = pTexture->uScale / static_cast<float>(pTexture->width);
    const float vScale = pTexture->vScale / static_cast<float>(pTexture->height);
    const float u0 = useSourceRect ? sourceRect.x * uScale : 0.0f;
    const float v0 = useSourceRect ? sourceRect.y * vScale : 0.0f;
    const float u1 = useSourceRect ? (sourceRect.x + sourceRect.width) * uScale : pTexture->uScale;
    const float v1 = useSourceRect ? (sourceRect.y + sourceRect.height) * vScale : pTexture->vScale;
    std::array<HudVertex, 4> corners = {{
        {left, top, HudAlphaCutNone, u0, v0, colorAbgr},
        {right, top, HudAlphaCutNone, u1, v0, colorAbgr},
        {right, bottom, HudAlphaCutNone, u1, v1, colorAbgr},
        {left, bottom, HudAlphaCutNone, u0, v1, colorAbgr},
    }};

    if (rotationRadians != 0.0f)
    {
        const float centerX = rect.x + rect.width * 0.5f;
        const float centerY = rect.y + rect.height * 0.5f;
        const float sine = std::sin(rotationRadians);
        const float cosine = std::cos(rotationRadians);
        for (HudVertex &corner : corners)
        {
            const float x = corner.x - centerX;
            const float y = corner.y - centerY;
            corner.x = centerX + cosine * x - sine * y;
            corner.y = centerY + sine * x + cosine * y;
        }
    }

    addDrawQuad(state, corners);
}

HudDrawState MenuScreenBase::drawListState(
    bgfx::TextureHandle texture, TextureFilterProfile filterProfile, uint32_t extraFlags) const
{
    HudDrawState state = {};
    state.textureIndex = texture.idx;
    state.samplerFlags = textureBindingSamplerFlags(filterProfile, extraFlags);

    if (m_clipRect)
    {
        const Rect &rect = *m_clipRect;
        state.clipped = true;
        state.scissorX = static_cast<uint16_t>(std::max(0.0f, rect.x));
        state.scissorY = static_cast<uint16_t>(std::max(0.0f, rect.y));
        state.scissorWidth = static_cast<uint16_t>(std::max(0.0f, rect.width));
        state.scissorHeight = static_cast<uint16_t>(std::max(0.0f, rect.height));
    }

    return state;
}

void MenuScreenBase::addDrawQuad(const HudDrawState &state, const std::array<HudVertex, 4> &corners)
{
    m_drawList.addQuad(state, corners);
}

void MenuScreenBase::flushDrawList()
{
    if (m_drawList.empty())
    {
        return;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(m_drawList.vertices().size());
    const uint32_t indexCount = static_cast<uint32_t>(m_drawList.indices().size());
    bgfx::TransientVertexBuffer vertices = {};
    bgfx::TransientIndexBuffer indices = {};

    // Without room in the transient buffers the frame's batch is dropped whole rather than drawn in part.
    if (bgfx::isValid(m_drawListProgramHandle)
        && bgfx::isValid(m_textureUniformHandle)
        && bgfx::getAvailTransientVertexBuffer(vertexCount, menuDrawListVertexLayout()) >= vertexCount
        && bgfx::getAvailTransientIndexBuffer(indexCount) >= indexCount)
    {
        bgfx::allocTransientVertexBuffer(&vertices, vertexCount, menuDrawListVertexLayout());
        bgfx::allocTransientIndexBuffer(&indices, indexCount);
        std::memcpy(vertices.data, m_drawList.vertices().data(), static_cast<size_t>(vertexCount) * sizeof(HudVertex));
        std::memcpy(indices.data, m_drawList.indices().data(), static_cast<size_t>(indexCount) * sizeof(uint16_t));

        for (const HudDrawCommand &command : m_drawList.commands())
        {
            bgfx::setVertexBuffer(0, &vertices, command.firstVertex, command.vertexCount);
            bgfx::setIndexBuffer(&indices, command.firstIndex, command.indexCount);
            bgfx::setTexture(0, m_textureUniformHandle, bgfx::TextureHandle{command.state.textureIndex},
                command.state.samplerFlags);

            if (command.state.clipped)
            {
                bgfx::setScissor(command.state.scissorX, command.state.scissorY, command.state.scissorWidth,
                    command.state.scissorHeight);
            }

            bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_BLEND_ALPHA | BGFX_STATE_MSAA);
            bgfx::submit(m_renderViewId, m_drawListProgramHandle);
        }
    }

    m_drawList.clear();
}

std::optional<MenuScreenBase::TextureSize> MenuScreenBase::textureSize(const std::string &textureName)
{
    const TextureHandle *pTexture = ensureTexture(textureName);

    if (pTexture == nullptr || pTexture->width <= 0 || pTexture->height <= 0)
    {
        return std::nullopt;
    }

    return TextureSize{
        static_cast<float>(pTexture->width),
        static_cast<float>(pTexture->height)
    };
}

std::optional<MenuScreenBase::TexturePixelsBgra> MenuScreenBase::texturePixelsBgra(const std::string &textureName)
{
    const TextureHandle *pTexture = ensureTexture(textureName);

    if (pTexture == nullptr
        || pTexture->physicalWidth <= 0
        || pTexture->physicalHeight <= 0
        || pTexture->bgraPixels.empty())
    {
        return std::nullopt;
    }

    return TexturePixelsBgra{
        pTexture->physicalWidth,
        pTexture->physicalHeight,
        pTexture->width,
        pTexture->height,
        pTexture->bgraPixels
    };
}

bool MenuScreenBase::drawText(
    const std::string &fontName,
    const std::string &text,
    float pixelX,
    float pixelY,
    uint32_t colorAbgr,
    float scale,
    bool drawShadow,
    TextLayer layer)
{
    // Colour codes split the line into runs, each drawn in its own colour; the caller's alpha still applies.
    if (text.find('\f') != std::string::npos)
    {
        std::optional<uint32_t> runColor;
        std::string run;
        float penX = pixelX;
        bool drawn = true;
        const auto drawRun = [&]()
        {
            const uint32_t color =
                runColor ? (*runColor & 0x00ffffffu) | (colorAbgr & 0xff000000u) : colorAbgr;
            drawn = drawText(fontName, run, penX, pixelY, color, scale, drawShadow, layer) && drawn;
            penX += measureTextWidth(fontName, run, scale);
            run.clear();
        };

        for (size_t index = 0; index < text.size() && text[index] != '\r' && text[index] != '\n'; ++index)
        {
            std::optional<uint32_t> codeColor;

            if (GameplayHudCommon::readTextColorCode(text, index, codeColor))
            {
                drawRun();
                runColor = codeColor;
                index += GameplayHudCommon::TextColorCodeLength - 1;
            }
            else
            {
                run.push_back(text[index]);
            }
        }

        drawRun();
        return drawn;
    }

    const FontHandle *pFont = ensureTextFont(fontName, scale);

    if (pFont == nullptr || !bgfx::isValid(pFont->mainTextureHandle))
    {
        return false;
    }

    const bgfx::TextureHandle mainTextureHandle = pFont->mainTextureHandle;

    if (!bgfx::isValid(mainTextureHandle))
    {
        return false;
    }

    const bool pixelSized = isIndependentOutlineFont(fontName);
    if (pixelSized)
    {
        pixelY = std::round(pixelY);
    }

    // The quads of the line's glyphs, laid out once for the shadow and the text. Glyph geometry is in raster pixels;
    // a Unicode face's raster differs from its layout height.
    struct GlyphQuad
    {
        float left = 0.0f;
        float top = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        float u0 = 0.0f;
        float v0 = 0.0f;
        float u1 = 0.0f;
        float v1 = 0.0f;
    };
    std::vector<GlyphQuad> quads;
    const float glyphScale = scale * pFont->layoutScale;
    const float atlasWidth = static_cast<float>(pFont->atlasWidth / pFont->atlasScale);
    const float atlasHeight = static_cast<float>(pFont->atlasHeight / pFont->atlasScale);
    float pen = 0.0f;
    uint32_t previous = 0;

    for (const uint32_t character : Engine::Utf8::codePoints(text))
    {
        if (character == '\r' || character == '\n')
        {
            break;
        }

        const int glyph = pFont->glyphIndex(character);

        if (glyph < 0)
        {
            pen += static_cast<float>(pFont->atlasCellWidth);
            continue;
        }

        pen += pFont->kerning(previous, character);
        const FontGlyphMetrics &metrics = pFont->glyph(glyph);

        if (metrics.width > 0)
        {
            const Engine::FontGlyphPlacement place = pFont->placement(glyph);
            quads.push_back(GlyphQuad{
                pixelX + (pen + metrics.leftSpacing - pFont->atlasPadding) * glyphScale,
                pixelY + place.top * glyphScale,
                place.width * glyphScale,
                place.height * glyphScale,
                place.x / atlasWidth,
                place.y / atlasHeight,
                (place.x + place.width) / atlasWidth,
                (place.y + place.height) / atlasHeight});
        }

        pen += metrics.advance();
        previous = character;
    }

    if (quads.empty())
    {
        return true;
    }

    const bool withShadow = drawShadow && bgfx::isValid(pFont->shadowTextureHandle);
    const TextureFilterProfile filter =
        pixelSized || pFont->atlasScale > 1 ? TextureFilterProfile::SmoothText : TextureFilterProfile::Text;
    // A quad per glyph, in the draw list; its corners follow the shadow's and the text's own offset.
    const auto addQuads =
        [&](bgfx::TextureHandle texture, float offset, uint32_t colorAbgr)
        {
            const HudDrawState state = drawListState(texture, filter, BGFX_SAMPLER_NONE);

            for (const GlyphQuad &quad : quads)
            {
                // Pixel-sized faces snap each glyph, shadow included, to whole pixels.
                const float left = pixelSized ? std::round(quad.left + offset) : quad.left + offset;
                const float right = left + quad.width;
                const float top = quad.top + offset;
                const float bottom = top + quad.height;
                addDrawQuad(
                    state,
                    {{
                        {left, top, HudAlphaCutNone, quad.u0, quad.v0, colorAbgr},
                        {right, top, HudAlphaCutNone, quad.u1, quad.v0, colorAbgr},
                        {right, bottom, HudAlphaCutNone, quad.u1, quad.v1, colorAbgr},
                        {left, bottom, HudAlphaCutNone, quad.u0, quad.v1, colorAbgr},
                    }});
            }
        };

    if (withShadow && layer != TextLayer::Main)
    {
        // Black: a Unicode face's shadow is its white glyph atlas (the other faces' shadow atlases are black).
        m_drawTint = 0xff000000u;
        addQuads(pFont->shadowTextureHandle, std::max(1.0f, scale), 0xff000000u);
    }

    if (layer != TextLayer::Shadow)
    {
        m_drawTint = colorAbgr;
        addQuads(mainTextureHandle, 0.0f, colorAbgr);
    }

    return true;
}

float MenuScreenBase::measureTextWidth(const std::string &fontName, const std::string &text, float scale)
{
    const FontHandle *pFont = ensureTextFont(fontName, scale);

    if (pFont == nullptr)
    {
        return 0.0f;
    }

    float pen = 0.0f;
    uint32_t previous = 0;
    std::optional<uint32_t> ignoredColor;

    for (size_t index = 0; index < text.size();)
    {
        // Colour codes take no room.
        if (GameplayHudCommon::readTextColorCode(text, index, ignoredColor))
        {
            index += GameplayHudCommon::TextColorCodeLength;
            continue;
        }

        const uint32_t character = Engine::Utf8::next(text, index);

        if (character == '\r' || character == '\n')
        {
            break;
        }

        const int glyph = pFont->glyphIndex(character);

        if (glyph < 0)
        {
            pen += static_cast<float>(pFont->atlasCellWidth);
            continue;
        }

        pen += pFont->kerning(previous, character) + pFont->glyph(glyph).advance();
        previous = character;
    }

    return pen * scale * pFont->layoutScale;
}

int MenuScreenBase::fontHeight(const std::string &fontName)
{
    const FontHandle *pFont = ensureFont(fontName);
    return pFont != nullptr ? pFont->fontHeight : 0;
}

MenuScreenBase::ButtonState MenuScreenBase::drawButton(const ButtonVisualSet &visuals, const Rect &rect)
{
    ButtonState state = {};
    state.hovered = hitTest(rect);
    state.pressed = state.hovered && leftMouseDown();
    state.clicked = state.hovered && leftMouseJustReleased();

    const std::string *pTextureName = &visuals.defaultTextureName;

    if (state.pressed && !visuals.pressedTextureName.empty())
    {
        pTextureName = &visuals.pressedTextureName;
    }
    else if (state.hovered && !visuals.highlightedTextureName.empty())
    {
        pTextureName = &visuals.highlightedTextureName;
    }

    if (!pTextureName->empty())
    {
        drawTexture(*pTextureName, rect);
    }

    return state;
}

void MenuScreenBase::drawDebugText(int pixelX, int pixelY, uint8_t color, const std::string &text) const
{
    bgfx::dbgTextPrintf(
        static_cast<uint16_t>(std::max(0, pixelX / 8)),
        static_cast<uint16_t>(std::max(0, pixelY / 16)),
        color,
        "%s",
        text.c_str());
}

bool MenuScreenBase::hitTest(const Rect &rect) const
{
    return m_mouseX >= rect.x && m_mouseX < rect.x + rect.width
        && m_mouseY >= rect.y && m_mouseY < rect.y + rect.height;
}

void MenuScreenBase::drawViewportSidePanels(const std::string &textureName, float logicalWidth, float logicalHeight)
{
    if (m_frameWidth <= 0 || m_frameHeight <= 0 || logicalWidth <= 0.0f || logicalHeight <= 0.0f)
    {
        return;
    }

    constexpr float MaxUiScale = 8.0f;
    const float baseScale = std::min(
        std::min(
            static_cast<float>(m_frameWidth) / logicalWidth,
            static_cast<float>(m_frameHeight) / logicalHeight),
        MaxUiScale);
    const float viewportWidth = logicalWidth * baseScale;
    const float viewportX = (static_cast<float>(m_frameWidth) - viewportWidth) * 0.5f;

    if (viewportX <= 0.5f)
    {
        return;
    }

    drawTexture(
        textureName,
        Rect{
            0.0f,
            0.0f,
            viewportX,
            static_cast<float>(m_frameHeight)
        });

    const float rightX = viewportX + viewportWidth;
    const float rightWidth = static_cast<float>(m_frameWidth) - rightX;

    if (rightWidth > 0.5f)
    {
        drawTexture(
            textureName,
            Rect{
                rightX,
                0.0f,
                rightWidth,
                static_cast<float>(m_frameHeight)
            });
    }
}

void MenuScreenBase::preloadTexture(const std::string &textureName)
{
    if (textureName.empty() || !Engine::BgfxContext::isBgfxInitialized())
    {
        return;
    }

    ensureRendererInitialized();
    releaseTexturesIfAssetsChanged();
    ensureTexture(textureName);
}

void MenuScreenBase::preloadFont(const std::string &fontName)
{
    if (fontName.empty() || !Engine::BgfxContext::isBgfxInitialized())
    {
        return;
    }

    ensureRendererInitialized();
    ensureFont(fontName);
}

void MenuScreenBase::preloadLayoutAssets(const UiLayoutManager &layoutManager)
{
    for (const auto &elementPair : layoutManager.elements())
    {
        const UiLayoutManager::LayoutElement &element = elementPair.second;
        preloadTexture(element.primaryAsset);
        preloadTexture(element.hoverAsset);
        preloadTexture(element.pressedAsset);
        preloadTexture(element.secondaryAsset);
        preloadTexture(element.tertiaryAsset);
        preloadTexture(element.quaternaryAsset);
        preloadTexture(element.quinaryAsset);
        preloadFont(element.fontName);
    }
}

void MenuScreenBase::ensureRendererInitialized()
{
    if (m_rendererInitialized)
    {
        return;
    }

    MenuVertex::init();
    m_textureUniformHandle = bgfx::createUniform("s_texColor", bgfx::UniformType::Sampler);
    m_tintUniformHandle = bgfx::createUniform("u_menuTint", bgfx::UniformType::Vec4);
    m_texturedProgramHandle = loadProgram("vs_shadowmaps_texture", "fs_menu_tint");
    // The batched draw list's program: the texture times the vertex colour (vs_hud / fs_hud, as on the HUD).
    m_drawListProgramHandle = loadProgram("vs_hud", "fs_hud");
    m_rendererInitialized = bgfx::isValid(m_textureUniformHandle) && bgfx::isValid(m_texturedProgramHandle)
        && bgfx::isValid(m_drawListProgramHandle);

    if (!m_rendererInitialized)
    {
        std::cerr << "MenuScreenBase renderer initialization failed\n";
    }
}

void MenuScreenBase::destroyRendererResources()
{
    if (Engine::BgfxContext::isBgfxInitialized() && bgfx::isValid(m_texturedProgramHandle))
    {
        bgfx::destroy(m_texturedProgramHandle);
        m_texturedProgramHandle = BGFX_INVALID_HANDLE;
    }

    if (Engine::BgfxContext::isBgfxInitialized() && bgfx::isValid(m_textureUniformHandle))
    {
        bgfx::destroy(m_textureUniformHandle);
        m_textureUniformHandle = BGFX_INVALID_HANDLE;
    }

    if (Engine::BgfxContext::isBgfxInitialized() && bgfx::isValid(m_tintUniformHandle))
    {
        bgfx::destroy(m_tintUniformHandle);
        m_tintUniformHandle = BGFX_INVALID_HANDLE;
    }

    if (Engine::BgfxContext::isBgfxInitialized() && bgfx::isValid(m_drawListProgramHandle))
    {
        bgfx::destroy(m_drawListProgramHandle);
        m_drawListProgramHandle = BGFX_INVALID_HANDLE;
    }
    m_drawList.clear();
    m_rendererInitialized = false;
}

const MenuScreenBase::TextureHandle *MenuScreenBase::findTexture(const std::string &textureName) const
{
    const std::string normalized = toLowerCopy(textureName);
    const std::unordered_map<std::string, size_t>::const_iterator it = s_textureIndexByName.find(normalized);
    return it != s_textureIndexByName.end() ? &s_textureHandles[it->second] : nullptr;
}

const MenuScreenBase::TextureHandle *MenuScreenBase::ensureTexture(const std::string &textureName)
{
    if (const TextureHandle *pExisting = findTexture(textureName))
    {
        return pExisting;
    }

    const std::optional<std::string> resolvedPath = resolveTexturePath(textureName);

    if (!resolvedPath)
    {
        std::cerr << "MenuScreenBase could not resolve texture: " << textureName << '\n';
        return nullptr;
    }

    const std::optional<std::vector<uint8_t>> bytes = m_pAssetFileSystem->readBinaryFile(*resolvedPath);

    if (!bytes || bytes->empty())
    {
        std::cerr << "MenuScreenBase could not read texture bytes: " << *resolvedPath << '\n';
        return nullptr;
    }

    if (Engine::hasCookedTextureSignature(*bytes))
    {
        return ensureCookedTexture(textureName, *resolvedPath, *bytes);
    }

    int width = 0;
    int height = 0;
    const std::optional<std::vector<uint8_t>> pixels = loadTexturePixelsBgra(*bytes, *resolvedPath, width, height);

    if (!pixels || width <= 0 || height <= 0)
    {
        std::cerr << "MenuScreenBase could not decode texture: " << *resolvedPath << '\n';
        return nullptr;
    }

    TextureHandle textureHandle = {};
    textureHandle.normalizedTextureName = toLowerCopy(textureName);
    const Engine::AssetScaleTier loadedTier = Engine::assetScaleTierFromResolvedPath(*resolvedPath);
    textureHandle.width = Engine::scalePhysicalPixelsToLogical(width, loadedTier);
    textureHandle.height = Engine::scalePhysicalPixelsToLogical(height, loadedTier);
    textureHandle.physicalWidth = width;
    textureHandle.physicalHeight = height;
    textureHandle.bgraPixels = *pixels;
    textureHandle.handle = createBgraTexture2D(
        uint16_t(width),
        uint16_t(height),
        textureHandle.bgraPixels.data(),
        uint32_t(textureHandle.bgraPixels.size()),
        TextureFilterProfile::Ui,
        BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP
    );

    if (!bgfx::isValid(textureHandle.handle))
    {
        std::cerr << "MenuScreenBase could not create bgfx texture: "
                  << *resolvedPath
                  << " size="
                  << width
                  << "x"
                  << height
                  << '\n';
        return nullptr;
    }

    s_textureHandles.push_back(std::move(textureHandle));
    s_textureIndexByName[s_textureHandles.back().normalizedTextureName] = s_textureHandles.size() - 1;
    return &s_textureHandles.back();
}

// HUD art cooked by tools/cook_ui_textures.py (the Obsidian illustrations have no PNG at runtime).
const MenuScreenBase::TextureHandle *MenuScreenBase::ensureCookedTexture(
    const std::string &textureName, const std::string &resolvedPath, const std::vector<uint8_t> &bytes)
{
    TextureHandle textureHandle = {};
    textureHandle.normalizedTextureName = toLowerCopy(textureName);
    textureHandle.filterProfile = textureHandle.normalizedTextureName.starts_with("obsidian_")
        ? TextureFilterProfile::UiIllustration
        : TextureFilterProfile::Ui;
    try
    {
        const Engine::CookedTexture cooked = Engine::decodeCookedTexture(bytes);
        const int width = cooked.contentWidth != 0 ? cooked.contentWidth : cooked.width;
        const int height = cooked.contentHeight != 0 ? cooked.contentHeight : cooked.height;
        const Engine::AssetScaleTier loadedTier = Engine::assetScaleTierFromResolvedPath(resolvedPath);
        textureHandle.width = Engine::scalePhysicalPixelsToLogical(width, loadedTier);
        textureHandle.height = Engine::scalePhysicalPixelsToLogical(height, loadedTier);
        textureHandle.physicalWidth = width;
        textureHandle.physicalHeight = height;
        textureHandle.uScale = float(width) / float(cooked.width);
        textureHandle.vScale = float(height) / float(cooked.height);
        textureHandle.handle = createCookedTexture2D(
            cooked, textureHandle.filterProfile, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    }
    catch (const std::exception &exception)
    {
        std::cerr << "MenuScreenBase could not load cooked texture " << resolvedPath << ": " << exception.what()
                  << '\n';
        return nullptr;
    }

    if (!bgfx::isValid(textureHandle.handle))
    {
        std::cerr << "MenuScreenBase could not create bgfx texture: " << resolvedPath << '\n';
        return nullptr;
    }

    s_textureHandles.push_back(std::move(textureHandle));
    s_textureIndexByName[s_textureHandles.back().normalizedTextureName] = s_textureHandles.size() - 1;
    return &s_textureHandles.back();
}

const MenuScreenBase::FontHandle *MenuScreenBase::findFont(const std::string &fontName, int pixelHeight) const
{
    return SharedFontCache::find(fontName, isIndependentOutlineFont(fontName) ? pixelHeight : 0);
}

const MenuScreenBase::FontHandle *MenuScreenBase::ensureTextFont(const std::string &fontName, float &scale)
{
    const FontHandle *pFont = ensureFont(fontName);
    if (pFont != nullptr && isIndependentOutlineFont(fontName))
    {
        const int pixelHeight = std::max(1, int(std::lround(pFont->fontHeight * scale)));
        // Measurement and rendering use the same face at the same physical size.
        // Never minify a larger atlas.
        if (pixelHeight != pFont->fontHeight)
        {
            pFont = ensureFont(fontName, pixelHeight);
        }
        scale = 1.0f;
    }
    return pFont;
}

void MenuScreenBase::resizeFontCache(int width, int height)
{
    if (width == s_fontFrameWidth && height == s_fontFrameHeight)
    {
        return;
    }
    s_fontFrameWidth = width;
    s_fontFrameHeight = height;
    // Resizing must not accumulate every intermediate raster size. Keep only the base layout faces.
    SharedFontCache::releaseRasterSizes();
}

const MenuScreenBase::FontHandle *MenuScreenBase::ensureFont(const std::string &fontName, int pixelHeight)
{
    if (const FontHandle *pExisting = findFont(fontName, pixelHeight))
    {
        return pExisting;
    }
    if (m_pAssetFileSystem == nullptr)
    {
        return nullptr;
    }
    SharedFontCache::ensure(
        *m_pAssetFileSystem, {{fontName, isIndependentOutlineFont(fontName) ? pixelHeight : 0}});
    return findFont(fontName, pixelHeight);
}

namespace
{
uint32_t dynamicTextureChecksum(const std::vector<uint8_t> &pixels)
{
    uint32_t hash = 2166136261u;

    for (const uint8_t pixel : pixels)
    {
        hash ^= pixel;
        hash *= 16777619u;
    }

    return hash;
}
}

bgfx::TextureHandle MenuScreenBase::ensureDynamicTexture(
    const std::string &cacheKey,
    int width,
    int height,
    const std::vector<uint8_t> &pixelsBgra)
{
    if (width <= 0 || height <= 0 || pixelsBgra.empty())
    {
        return BGFX_INVALID_HANDLE;
    }

    const uint32_t checksum = dynamicTextureChecksum(pixelsBgra);

    for (DynamicTextureHandle &textureHandle : s_dynamicTextureHandles)
    {
        if (textureHandle.cacheKey != cacheKey)
        {
            continue;
        }

        if (!bgfx::isValid(textureHandle.handle)
            || textureHandle.width != width
            || textureHandle.height != height)
        {
            if (bgfx::isValid(textureHandle.handle))
            {
                bgfx::destroy(textureHandle.handle);
            }

            textureHandle.width = width;
            textureHandle.height = height;
            textureHandle.handle = createEmptyBgraTexture2D(
                uint16_t(width),
                uint16_t(height),
                TextureFilterProfile::Ui,
                BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_TEXTURE_BLIT_DST);
            textureHandle.contentChecksum = 0;
        }

        if (!bgfx::isValid(textureHandle.handle))
        {
            return BGFX_INVALID_HANDLE;
        }

        // The menu's solid rects all sample one white texel, drawn through the draw list dozens of times a frame; an
        // unconditional upload here cost the GL render thread ~0.3 ms a call, so only new pixels are sent.
        if (textureHandle.contentChecksum != checksum)
        {
            ++menuTextureUploadCount;
            bgfx::updateTexture2D(
                textureHandle.handle,
                0,
                0,
                0,
                0,
                static_cast<uint16_t>(width),
                static_cast<uint16_t>(height),
                copyBgraTextureUploadMemory(pixelsBgra.data(), static_cast<uint32_t>(pixelsBgra.size())));
            textureHandle.contentChecksum = checksum;
        }

        return textureHandle.handle;
    }

    DynamicTextureHandle textureHandle = {};
    textureHandle.cacheKey = cacheKey;
    textureHandle.width = width;
    textureHandle.height = height;
    textureHandle.contentChecksum = checksum;
    textureHandle.handle = createEmptyBgraTexture2D(
        uint16_t(width),
        uint16_t(height),
        TextureFilterProfile::Ui,
        BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_TEXTURE_BLIT_DST);

    if (!bgfx::isValid(textureHandle.handle))
    {
        return BGFX_INVALID_HANDLE;
    }

    ++menuTextureUploadCount;
    bgfx::updateTexture2D(
        textureHandle.handle,
        0,
        0,
        0,
        0,
        static_cast<uint16_t>(width),
        static_cast<uint16_t>(height),
        copyBgraTextureUploadMemory(pixelsBgra.data(), static_cast<uint32_t>(pixelsBgra.size())));
    s_dynamicTextureHandles.push_back(std::move(textureHandle));
    return s_dynamicTextureHandles.back().handle;
}

std::optional<std::string> MenuScreenBase::resolveTexturePath(const std::string &textureName)
{
    // Menu art, and art a package names by its own path (a world's new-game card: "worlds/<id>/ui/...", a mod's
    // ending: "@mods/<id>/assets/endings/...").
    if (textureName.starts_with("hud_x2/") || textureName.starts_with("worlds/") || textureName.starts_with("engine/")
        || textureName.starts_with("@mods/"))
    {
        return m_pAssetFileSystem->resolveExistingFilePath(textureName);
    }
    return Engine::findCookedOrImageAssetPath(
        *m_pAssetFileSystem, "Data/icons", textureName, s_directoryEntriesByPath, s_resolvedTexturePaths);
}

void MenuScreenBase::setClipRect(const std::optional<Rect> &rect)
{
    m_clipRect = rect;
}

void MenuScreenBase::applyClipRect() const
{
    const float tint[] = {float(m_drawTint & 255) / 255, float((m_drawTint >> 8) & 255) / 255,
                          float((m_drawTint >> 16) & 255) / 255, float(m_drawTint >> 24) / 255};
    bgfx::setUniform(m_tintUniformHandle, tint);
    if (m_clipRect)
    {
        const Rect &rect = *m_clipRect;
        bgfx::setScissor(uint16_t(std::max(0.0f, rect.x)), uint16_t(std::max(0.0f, rect.y)),
                         uint16_t(std::max(0.0f, rect.width)), uint16_t(std::max(0.0f, rect.height)));
    }
}

void MenuScreenBase::drawSolidRect(const Rect &rect, uint32_t colorAbgr)
{
    // One white texel tinted by the vertex colour: every solid rect of a frame shares one draw.
    const bgfx::TextureHandle white = ensureDynamicTexture("menu-white", 1, 1, {255, 255, 255, 255});

    if (!bgfx::isValid(white))
    {
        return;
    }

    const HudDrawState state =
        drawListState(white, TextureFilterProfile::Ui, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    m_drawTint = colorAbgr;
    const float left = rect.x;
    const float right = rect.x + rect.width;
    const float top = rect.y;
    const float bottom = rect.y + rect.height;
    addDrawQuad(
        state,
        {{
            {left, top, HudAlphaCutNone, 0.0f, 0.0f, colorAbgr},
            {right, top, HudAlphaCutNone, 1.0f, 0.0f, colorAbgr},
            {right, bottom, HudAlphaCutNone, 1.0f, 1.0f, colorAbgr},
            {left, bottom, HudAlphaCutNone, 0.0f, 1.0f, colorAbgr},
        }});
}

void MenuScreenBase::drawEllipseOutline(const Rect &rect, float thickness, uint32_t colorAbgr)
{
    constexpr int Segments = 128;
    constexpr float TwoPi = 6.283185307f;
    if (rect.width <= 0 || rect.height <= 0)
    {
        return;
    }
    const bgfx::TextureHandle white = ensureDynamicTexture("menu-white", 1, 1, {255, 255, 255, 255});
    if (!bgfx::isValid(white))
    {
        return;
    }
    const HudDrawState state =
        drawListState(white, TextureFilterProfile::Ui, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    const HudDrawList::Primitive primitive = m_drawList.add(state, Segments * 6, Segments * 6);
    if (primitive.pVertices == nullptr)
    {
        return;
    }
    m_drawTint = colorAbgr;
    HudVertex *pVertices = primitive.pVertices;
    const float rx = rect.width / 2;
    const float ry = rect.height / 2;
    const float innerX = std::max(0.0f, rx - thickness);
    const float innerY = std::max(0.0f, ry - thickness);
    for (int i = 0; i < Segments; ++i)
    {
        const float a = i * TwoPi / Segments;
        const float b = (i + 1) * TwoPi / Segments;
        const HudVertex corners[] = {
            {rect.x + rx + rx * std::cos(a), rect.y + ry + ry * std::sin(a), HudAlphaCutNone, 0.5f, 0.5f, colorAbgr},
            {rect.x + rx + rx * std::cos(b), rect.y + ry + ry * std::sin(b), HudAlphaCutNone, 0.5f, 0.5f, colorAbgr},
            {rect.x + rx + innerX * std::cos(b), rect.y + ry + innerY * std::sin(b), HudAlphaCutNone, 0.5f, 0.5f,
                colorAbgr},
            {rect.x + rx + innerX * std::cos(a), rect.y + ry + innerY * std::sin(a), HudAlphaCutNone, 0.5f, 0.5f,
                colorAbgr}};
        for (int j = 0; j < 6; ++j)
        {
            pVertices[i * 6 + j] = corners[std::array{0, 1, 2, 0, 2, 3}[j]];
        }
    }
    for (int i = 0; i < Segments * 6; ++i)
    {
        primitive.pIndices[i] = static_cast<uint16_t>(primitive.firstVertex + i);
    }
}

} // namespace OpenYAMM::Game
