#pragma once

#include "engine/AssetFileSystem.h"
#include "engine/SpriteAtlas.h"
#include "game/render/BillboardOpacityMask.h"
#include "game/render/OriginalSprites.h"
#include "game/render/SpriteAtlasCook.h"

#include <bgfx/bgfx.h>
#include <bx/math.h>

#include <algorithm>
#include <map>
#include <cmath>
#include <functional>
#include <unordered_set>

namespace OpenYAMM::Game
{
class SpriteFrameTable;

struct SpriteBillboardTexture
{
    std::string textureName;
    int16_t paletteId = 0;
    float width = 0;
    float height = 0;
    float canvasWidth = 0;
    float canvasHeight = 0;
    int physicalWidth = 0;
    int physicalHeight = 0;
    BillboardOpacityMask opacityMask;
    bgfx::TextureHandle textureHandle = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle maskHandle = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle lookupHandle = BGFX_INVALID_HANDLE;
    std::array<float, 4> atlasRect = {};
    std::array<float, 4> atlasTexel = {};
    std::array<float, 4> chroma = {};
    std::array<float, 4> secondChroma = {};
    std::array<float, 4> thirdChroma = {};
    std::array<float, 4> fourthChroma = {};
    float offsetX = 0;
    float offsetY = 0;
    bool atlas = false;
    // An atlas of palette indices: lookupHandle is its palette, there is no mask.
    bool indexed = false;
    bool retained = false;
};

// Coordinates relative to the existing actor's native bottom-anchored logical canvas.
inline bx::Vec3 spriteBillboardCenter(
    float x, float y, float z, const bx::Vec3 &cameraRight, const bx::Vec3 &cameraUp,
    const SpriteBillboardTexture &texture, float scale, bool mirrored)
{
    const float horizontal = texture.offsetX * scale * (mirrored ? -1.0f : 1.0f);
    const float vertical = (texture.height * 0.5f + texture.offsetY) * scale;
    return {x + cameraRight.x * horizontal + cameraUp.x * vertical,
        y + cameraRight.y * horizontal + cameraUp.y * vertical,
        z + cameraRight.z * horizontal + cameraUp.z * vertical};
}

// Atlas outlines are two screen pixels wide, with room for their half-pixel antialiased edge.
// Standalone native bitmaps keep their existing logical-pixel outline geometry.
inline float spriteOutlineWorldPadding(const SpriteBillboardTexture &texture, float spriteScale,
    float viewDepth, float projectionY, int viewportHeight)
{
    if (!texture.atlas)
    {
        return 2.0f * spriteScale;
    }
    const float denominator = std::abs(projectionY) * std::max(viewportHeight, 1);
    return 2.75f * 2.0f * std::abs(viewDepth) / std::max(denominator, 0.001f);
}

class SpriteAtlasCache
{
public:
    struct Statistics
    {
        size_t uploadedPages = 0;
        size_t residentPages = 0;
        size_t residentBytes = 0;
        size_t peakPreparationBytes = 0;
        size_t peakPreparationJobs = 0;
        // Pages freed to stay inside the budget, and loads refused because even freeing every idle page was not
        // enough. A resident figure that sits at the budget with refused climbing is the reading that says the
        // budget is under the working set; evicted climbing on its own means it is only just above it.
        size_t evictedPages = 0;
        size_t evictedPackages = 0;
        size_t refusedLoads = 0;
        // Loads turned away because the page had already been evicted and re-uploaded twice in the last second. That
        // is the reading that separates "the budget is a little tight, one page cycles" from "the level draws more
        // than the budget holds and every frame pays for it"; the second is worse than a missing sprite.
        size_t throttledLoads = 0;
    };
    Statistics statistics() const;
    bool hasProgram() const { return bgfx::isValid(m_program); }
    // Once per frame, before anything draws. A page touched after this call is pinned for the rest of the frame, so a
    // load later in the same frame cannot free the texture the frame is about to sample.
    void beginFrame() { ++m_frame; }

    // Keeps the last maps' atlases within a budget.
    void beginLevel(const Engine::AssetFileSystem &assets, std::function<void()> progress);
    // Chooses the set the monsters' atlases are read from and releases the other's: with 3D monsters none stays loaded.
    // True when that changed: the caller then drops every texture it took from load().
    bool showOriginalSprites(OriginalSpriteSet set);
    void setProgram(bgfx::ProgramHandle program);
    void setOutlineProgram(bgfx::ProgramHandle program);
    // The same two for indexed atlases (the original monster sprites).
    void setIndexedPrograms(bgfx::ProgramHandle program, bgfx::ProgramHandle outlineProgram);
    bool load(const Engine::AssetFileSystem &assets, const std::string &name, int16_t variant,
        SpriteBillboardTexture &texture);
    // Warm every page of packages referenced by this animation during map loading.
    void preload(const Engine::AssetFileSystem &assets, const SpriteFrameTable &frames, uint16_t spriteId);
    void preloadPackage(const Engine::AssetFileSystem &assets, const std::string &name);
    bgfx::ProgramHandle bind(const SpriteBillboardTexture &texture, bgfx::ProgramHandle nativeProgram) const;
    bgfx::ProgramHandle bindOutline(const SpriteBillboardTexture &texture, bgfx::ProgramHandle nativeProgram) const;
    void clear(bool destroyGpu);

private:
    struct Page
    {
        bgfx::TextureHandle base = BGFX_INVALID_HANDLE;
        bgfx::TextureHandle mask = BGFX_INVALID_HANDLE;
        std::unordered_map<std::string, BillboardOpacityMask> opacity;
        std::unordered_map<std::string, std::array<int, 4>> rectangles;
        std::array<int, 2> size = {};
        // Bytes this page holds in the driver, and the frame it was last selected in. The package keeps a total too:
        // a page has to be releasable on its own, or one level larger than the budget has nothing to give back.
        size_t gpuBytes = 0;
        uint64_t lastUse = 0;
        // How many times the page has been freed, and the frame of the last one. A page freed and needed again on the
        // next frame is the sign that the working set does not fit: re-uploading it every frame costs more than the
        // sprite is worth, so load() stops asking after the second round trip and the sprite stays out until the
        // level changes.
        uint32_t evictCount = 0;
        uint64_t evictFrame = 0;
    };
    struct Package
    {
        Engine::SpriteAtlas atlas;
        std::vector<Page> pages;
        std::map<int, bgfx::TextureHandle> lookups;
        bool preloaded = false;
        uint64_t manifestHash = 0;
        std::string root;
        uint64_t lastUse = 0;
        // The frame this package was last selected in. Whole-package eviction inside the current level sorts by this:
        // a package nothing has drawn for a while is the one whose pages are cheapest to give back.
        uint64_t lastFrameUse = 0;
        size_t gpuBytes = 0;
    };
    void releasePackage(Package &package, bool destroyGpu);
    void releasePage(Package &package, int index);
    // Frees whole packages of other levels, then whole packages of this level nothing drew recently, then single
    // pages nothing used this frame. False when even that does not fit, so publishPage can refuse the page instead of
    // handing the driver a texture it cannot back. pPinned is the package being published: evicting it would pull the
    // Page the caller is holding out from under it, so its pages are only ever freed one at a time.
    bool trim(size_t incomingBytes, const Package *pPinned);
    bool evictOldestPackage(const Package *pPinned);
    bool evictOldestPage();
    Package &findPackage(const Engine::AssetFileSystem &assets, const std::string &name);
    PreparedSpriteAtlasPage preparePage(const Engine::AssetFileSystem &assets,
        const Package &package, int index, int maxTextureSize) const;
    void publishPage(Package &package, int index, PreparedSpriteAtlasPage prepared);
    void finishPage(Package &package, Page &page, PreparedSpriteAtlasPage prepared, size_t gpuBytes);
    void bindIndices(const SpriteBillboardTexture &texture) const;
    std::map<std::string, Package> m_packages;
    std::unordered_set<std::string> m_failed;
    uint64_t m_generation = 0;
    uint64_t m_level = 0;
    uint64_t m_frame = 0;

    OriginalSpriteSet m_originalSprites = OriginalSpriteSet::Off;
    size_t m_residentBytes = 0;
    Statistics m_statistics;
    std::function<void()> m_progress;
    bgfx::ProgramHandle m_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle m_outlineProgram = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle m_indexedProgram = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle m_indexedOutlineProgram = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_outlineSampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_maskSampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_lookupSampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_rectUniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_texelUniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_chromaUniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_secondChromaUniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_thirdChromaUniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_fourthChromaUniform = BGFX_INVALID_HANDLE;
};
}
