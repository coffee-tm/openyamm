#include "game/render/SpriteAtlasCache.h"

#include "engine/Diagnostics.h"
#include "engine/ImageAssetLoader.h"
#include "engine/SwitchMemoryProbe.h"
#include "game/render/TextureFiltering.h"
#include "game/render/SpriteAtlasMipmaps.h"
#include "game/tables/SpriteTables.h"

#include <iostream>
#include <chrono>
#include <deque>
#include <future>
#include <thread>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace OpenYAMM::Game
{
namespace
{
// Thrown when the budget could not be satisfied. Kept apart from the asset errors because it is not a defect: the
// page is fine, it just does not fit this frame, and the caller has to retry rather than blacklist the sprite.
struct SpriteAtlasBudgetExceeded
{
};

// Retention cap per platform. Android keeps 256 MB because the atlas is what it caches most and a re-upload is a
// hitch; the console has no swap and the driver's textures share the pool with the heap, so 128 MB is both the
// retention target and the hard ceiling: past it a page is evicted, and if none can be, the page is not created.
constexpr size_t spriteAtlasBudget()
{
#if defined(__ANDROID__)
    return 256 * 1024 * 1024;
#elif defined(OPENYAMM_SWITCH)
    return 128 * 1024 * 1024;
#else
    return 768 * 1024 * 1024;
#endif
}
}

SpriteAtlasCache::Statistics SpriteAtlasCache::statistics() const
{
    Statistics result = m_statistics;
    result.residentBytes = m_residentBytes;
    for (const auto &[name, package] : m_packages)
    {
        for (const Page &page : package.pages)
        {
            result.residentPages += bgfx::isValid(page.base);
        }
    }
    return result;
}

void SpriteAtlasCache::beginLevel(const Engine::AssetFileSystem &assets, std::function<void()> progress)
{
    if (m_generation != assets.contentGeneration())
    {
        for (auto &[name, package] : m_packages)
        {
            releasePackage(package, true);
        }
        m_packages.clear();
        m_failed.clear();
        m_generation = assets.contentGeneration();
    }
    ++m_level;
    m_statistics = {};
    m_progress = std::move(progress);
}

void SpriteAtlasCache::releasePackage(Package &package, bool destroyGpu)
{
    if (destroyGpu)
    {
        for (const auto &[variant, lookup] : package.lookups)
        {
            bgfx::destroy(lookup);
        }
        for (Page &page : package.pages)
        {
            if (bgfx::isValid(page.base))
            {
                bgfx::destroy(page.base);
            }
            if (bgfx::isValid(page.mask))
            {
                bgfx::destroy(page.mask);
            }
        }
    }
    m_residentBytes -= package.gpuBytes;
}

bool SpriteAtlasCache::trim(size_t incomingBytes)
{
    const size_t budget = spriteAtlasBudget();
    // First the cheap move: a whole package of another level, which frees its lookup textures as well.
    while (m_residentBytes + incomingBytes > budget)
    {
        auto oldest = m_packages.end();
        for (auto entry = m_packages.begin(); entry != m_packages.end(); ++entry)
        {
            if (entry->second.lastUse != m_level
                && (oldest == m_packages.end() || entry->second.lastUse < oldest->second.lastUse))
            {
                oldest = entry;
            }
        }
        if (oldest == m_packages.end())
        {
            break;
        }
        releasePackage(oldest->second, true);
        m_packages.erase(oldest);
    }
    // Then pages of this level. Every package of the current level shares lastUse == m_level, so the pass above can
    // never reach them; that is how one level grew past the budget until the driver stopped allocating.
    while (m_residentBytes + incomingBytes > budget)
    {
        if (!evictOldestPage())
        {
            return false;
        }
    }
    return true;
}

bool SpriteAtlasCache::evictOldestPage()
{
    // Only pages nothing sampled this frame: the page just selected is what the frame draws, so freeing a page that
    // was selected earlier in the same frame would blank a billboard mid-frame instead of a frame later.
    Package *pOldest = nullptr;
    int oldestIndex = -1;
    for (auto &[name, package] : m_packages)
    {
        for (int index = 0; index < int(package.pages.size()); ++index)
        {
            const Page &page = package.pages[index];
            if (page.gpuBytes == 0 || page.lastUse >= m_frame)
            {
                continue;
            }
            if (pOldest == nullptr || page.lastUse < pOldest->pages[oldestIndex].lastUse)
            {
                pOldest = &package;
                oldestIndex = index;
            }
        }
    }
    if (pOldest == nullptr)
    {
        return false;
    }
    releasePage(*pOldest, oldestIndex);
    return true;
}

void SpriteAtlasCache::releasePage(Package &package, int index)
{
    Page &page = package.pages[index];
    if (bgfx::isValid(page.base))
    {
        bgfx::destroy(page.base);
    }
    if (bgfx::isValid(page.mask))
    {
        bgfx::destroy(page.mask);
    }
    page.base = BGFX_INVALID_HANDLE;
    page.mask = BGFX_INVALID_HANDLE;
    // The rectangle and opacity tables stay: they come from the cooked manifest, cost nothing on the device, and the
    // page can be published again without re-reading them.
    if (page.gpuBytes != 0)
    {
        m_residentBytes -= page.gpuBytes;
        package.gpuBytes -= page.gpuBytes;
        page.gpuBytes = 0;
    }
    ++m_statistics.evictedPages;
}

void SpriteAtlasCache::setProgram(bgfx::ProgramHandle program)
{
    m_program = program;
}

void SpriteAtlasCache::setOutlineProgram(bgfx::ProgramHandle program)
{
    m_outlineProgram = program;
    m_outlineSampler = bgfx::createUniform("s_texColor", bgfx::UniformType::Sampler);
}

bool SpriteAtlasCache::load(const Engine::AssetFileSystem &assets, const std::string &name, int16_t variant,
    SpriteBillboardTexture &texture)
{
    const std::string key = name + ":" + std::to_string(variant);
    if (m_failed.contains(key))
    {
        return false;
    }
    try
    {
        const std::optional<Engine::SpriteAtlasReference> reference = Engine::parseSpriteAtlasReference(name);
        if (!reference || !bgfx::isValid(m_program))
        {
            throw std::runtime_error("Invalid atlas reference or unavailable atlas shader");
        }
        Package &package = findPackage(assets, reference->package);
        const std::string &root = package.root;
        const Engine::SpriteAtlas &atlas = package.atlas;
        if (!atlas.frames.contains(reference->frame) || !atlas.variants.contains(variant))
        {
            throw std::runtime_error("Atlas frame or variant is not declared");
        }
        const Engine::SpriteAtlasFrame &frame = atlas.frames.at(reference->frame);
        const int appearanceId = frame.paletteOverrides.contains(variant) ? frame.paletteOverrides.at(variant) : variant;
        const Engine::SpriteAtlasVariant &appearance = atlas.variants.at(appearanceId);
        if (!appearance.lookup.empty() && !package.lookups.contains(appearanceId))
        {
            const std::optional<std::vector<uint8_t>> bytes = assets.readBinaryFile(root + appearance.lookup);
            const size_t expected = size_t(appearance.lookupSize[0]) * appearance.lookupSize[1] * 4 * sizeof(float);
            if (!bytes || bytes->size() != expected)
            {
                throw std::runtime_error("Invalid sprite lookup byte count: " + appearance.lookup);
            }
            for (size_t offset = 0; offset < expected; offset += sizeof(float))
            {
                float value;
                std::memcpy(&value, bytes->data() + offset, sizeof(float));
                if (!std::isfinite(value) || std::abs(value) > 64)
                {
                    throw std::runtime_error("Invalid sprite lookup value: " + appearance.lookup);
                }
            }
            const bgfx::TextureHandle lookup = bgfx::createTexture2D(
                uint16_t(appearance.lookupSize[0]), uint16_t(appearance.lookupSize[1]), false, 1,
                bgfx::TextureFormat::RGBA32F, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP
                    | BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIP_POINT,
                bgfx::copy(bytes->data(), uint32_t(bytes->size())));
            if (!bgfx::isValid(lookup))
            {
                throw std::runtime_error("Unable to allocate sprite palette lookup");
            }
            package.lookups.emplace(appearanceId, lookup);
            package.gpuBytes += expected;
            m_residentBytes += expected;
        }
        Page &page = package.pages[frame.page];
        page.lastUse = m_frame;
        package.lastUse = m_level;
        if (!bgfx::isValid(page.base))
        {
            publishPage(package, frame.page, preparePage(assets, package, frame.page,
                bgfx::getCaps()->limits.maxTextureSize));
        }
        if (!bgfx::isValid(m_maskSampler))
        {
            m_maskSampler = bgfx::createUniform("s_spriteMask", bgfx::UniformType::Sampler);
            m_lookupSampler = bgfx::createUniform("s_spriteLookup", bgfx::UniformType::Sampler);
            m_rectUniform = bgfx::createUniform("u_spriteAtlasRect", bgfx::UniformType::Vec4);
            m_texelUniform = bgfx::createUniform("u_spriteAtlasTexel", bgfx::UniformType::Vec4);
            m_chromaUniform = bgfx::createUniform("u_spriteChroma", bgfx::UniformType::Vec4);
            m_secondChromaUniform = bgfx::createUniform("u_spriteSecondChroma", bgfx::UniformType::Vec4);
            m_thirdChromaUniform = bgfx::createUniform("u_spriteThirdChroma", bgfx::UniformType::Vec4);
            m_fourthChromaUniform = bgfx::createUniform("u_spriteFourthChroma", bgfx::UniformType::Vec4);
        }
        const std::array<int, 4> &rect = frame.rectangle;
        const float tier = atlas.pixelsPerLogicalPixel;
        texture.textureName = name;
        texture.paletteId = variant;
        texture.width = frame.drawSize[0] / tier;
        texture.height = frame.drawSize[1] / tier;
        texture.canvasWidth = float(atlas.logicalCanvas[0]);
        texture.canvasHeight = float(atlas.logicalCanvas[1]);
        texture.physicalWidth = rect[2];
        texture.physicalHeight = rect[3];
        texture.offsetX = (frame.cropOrigin[0] + frame.drawSize[0] * 0.5f) / tier - atlas.logicalPivot[0];
        texture.offsetY = float(atlas.logicalCanvas[1]) - (frame.cropOrigin[1] + frame.drawSize[1]) / tier;
        const std::array<int, 4> &gpuRect = page.rectangles.at(reference->frame);
        texture.atlasRect = {float(gpuRect[0]) / page.size[0], float(gpuRect[1]) / page.size[1],
            float(gpuRect[2]) / page.size[0], float(gpuRect[3]) / page.size[1]};
        texture.atlasTexel = {1.0f / page.size[0], 1.0f / page.size[1], float(SpriteAtlasMaxMip), atlas.brightnessMultiplier};
        texture.chroma = appearance.chroma;
        texture.secondChroma = appearance.secondChroma;
        texture.thirdChroma = appearance.thirdChroma;
        texture.fourthChroma = appearance.fourthChroma;
        texture.textureHandle = page.base;
        texture.maskHandle = page.mask;
        texture.lookupHandle = appearance.lookup.empty() ? page.mask : package.lookups.at(appearanceId);
        texture.opacityMask = page.opacity.at(reference->frame);
        texture.atlas = true;
        return true;
    }
    catch (const SpriteAtlasBudgetExceeded &)
    {
        // Retryable on purpose: m_failed is only cleared when the content generation changes, so putting a budget
        // refusal in there would hide the sprite for the rest of the session instead of until the next frame.
        if (Engine::diagnosticsEnabled())
        {
            std::cerr << "[SpriteAtlas] " << key << ": budget full, retrying on a later frame\n";
        }
        return false;
    }
    catch (const std::exception &exception)
    {
        m_failed.insert(key);
        std::cerr << "[SpriteAtlas] " << key << ": " << exception.what() << '\n';
        return false;
    }
}

SpriteAtlasCache::Package &SpriteAtlasCache::findPackage(
    const Engine::AssetFileSystem &assets, const std::string &name)
{
    auto existing = m_packages.find(name);
    if (existing == m_packages.end())
    {
        Package package;
        package.root = "engine/sprites_new/" + name + "/";
        const std::optional<std::string> text = assets.readTextFile(package.root + "manifest.json");
        std::string error;
        const std::optional<Engine::SpriteAtlas> atlas = text ? Engine::SpriteAtlas::parse(*text, error) : std::nullopt;
        if (!atlas || atlas->schemaVersion != SpriteAtlasCookVersion)
        {
            throw std::runtime_error("Cannot load " + package.root
                + "manifest.json (requires cooked schema 2): " + error);
        }
        package.manifestHash = spriteAtlasContentHash(
            std::span(reinterpret_cast<const uint8_t *>(text->data()), text->size()));
        package.atlas = *atlas;
        package.pages.resize(atlas->pages.size());
        existing = m_packages.emplace(name, std::move(package)).first;
    }
    existing->second.lastUse = m_level;
    return existing->second;
}

PreparedSpriteAtlasPage SpriteAtlasCache::preparePage(const Engine::AssetFileSystem &assets,
    const Package &package, int index, int maxTextureSize) const
{
    const Engine::SpriteAtlasPage &description = package.atlas.pages.at(index);
    const std::string path = package.root + description.texture;
    const std::optional<Engine::AssetFileInfo> cooked = assets.fileInfo(path);
    if (!cooked || cooked->size > SpriteAtlasCookByteLimit)
    {
        throw std::runtime_error("Missing/invalid " + path + "; build openyamm_cook_sprite_atlases");
    }
    const std::optional<std::vector<uint8_t>> bytes = assets.readBinaryFile(path);
    if (!bytes)
    {
        throw std::runtime_error("Cannot read " + path);
    }
    return decodeCookedSpriteAtlasPage(*bytes, package.atlas, index,
        package.manifestHash, maxTextureSize);
}

void SpriteAtlasCache::publishPage(Package &package, int index, PreparedSpriteAtlasPage prepared)
{
    Page &page = package.pages.at(index);
    const bgfx::TextureFormat::Enum baseFormat = Engine::textureBlockFormat(prepared.baseCodec);
    const bgfx::TextureFormat::Enum maskFormat = Engine::textureBlockFormat(prepared.maskCodec);
    for (bgfx::TextureFormat::Enum format : {baseFormat, maskFormat})
    {
        const uint32_t caps = bgfx::getCaps()->formats[format];
        if (!(caps & BGFX_CAPS_FORMAT_TEXTURE_2D) || (caps & BGFX_CAPS_FORMAT_TEXTURE_2D_EMULATED))
        {
            throw std::runtime_error("GPU cannot sample this sprite texture profile natively: "
                + package.atlas.textureProfile);
        }
    }
    page.size = {prepared.levels.front().width, prepared.levels.front().height};
    // bgfx allocates the full mip chain; include its small unsampled tail in the cache budget.
    bgfx::TextureInfo baseInfo;
    bgfx::TextureInfo maskInfo;
    bgfx::calcTextureSize(baseInfo, uint16_t(page.size[0]), uint16_t(page.size[1]), 1, false, true, 1, baseFormat);
    bgfx::calcTextureSize(maskInfo, uint16_t(page.size[0]), uint16_t(page.size[1]), 1, false, true, 1, maskFormat);
    const size_t gpuBytes = size_t(baseInfo.storageSize) + maskInfo.storageSize;

    if (OpenYAMM::Engine::diagnosticsEnabled())
    {
        // One line per page, at the frame it is published, because the GL errors in the last log came from here: a
        // page is created with a full mip chain and then uploaded with the part of it the cooked file carries, and a
        // texture whose chain is only partly written fails every draw that samples it - which is what the renderer
        // logged, twice, in the two frames a page was publishable. Whether the two counts agree is the question, and
        // nothing else prints them.
        std::cout << "[atlas] page=" << index << " size=" << page.size[0] << 'x' << page.size[1]
                  << " created_mips=" << baseInfo.numMips
                  << " cooked_mips=" << prepared.levels.size()
                  << " base_fmt=" << static_cast<int>(baseFormat)
                  << " mask_fmt=" << static_cast<int>(maskFormat)
                  << " gpu_kb=" << (gpuBytes / 1024)
                  << '\n';
    }

    if (!trim(gpuBytes))
    {
        // Nothing idle is left to free and the page does not fit. Not creating it is the whole point of the cap: a
        // texture the driver cannot back is what turned a full heap into a dead session.
        ++m_statistics.refusedLoads;
        throw SpriteAtlasBudgetExceeded{};
    }
    page.base = bgfx::createTexture2D(uint16_t(page.size[0]), uint16_t(page.size[1]), true, 1,
        baseFormat, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    page.mask = bgfx::createTexture2D(uint16_t(page.size[0]), uint16_t(page.size[1]), true, 1,
        maskFormat, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    if (!bgfx::isValid(page.base) || !bgfx::isValid(page.mask))
    {
        if (bgfx::isValid(page.base))
        {
            bgfx::destroy(page.base);
        }
        if (bgfx::isValid(page.mask))
        {
            bgfx::destroy(page.mask);
        }
        page.base = BGFX_INVALID_HANDLE;
        page.mask = BGFX_INVALID_HANDLE;
        throw std::runtime_error("Unable to allocate atlas textures");
    }
    for (uint8_t mip = 0; mip < prepared.levels.size(); ++mip)
    {
        const SpriteAtlasTextureLevel &level = prepared.levels[mip];
        bgfx::updateTexture2D(page.base, 0, mip, 0, 0, uint16_t(level.width), uint16_t(level.height),
            bgfx::copy(level.baseBlocks.data(), uint32_t(level.baseBlocks.size())));
        bgfx::updateTexture2D(page.mask, 0, mip, 0, 0, uint16_t(level.width), uint16_t(level.height),
            bgfx::copy(level.maskBlocks.data(), uint32_t(level.maskBlocks.size())));
    }
    page.rectangles = std::move(prepared.rectangles);
    page.opacity = std::move(prepared.opacity);

#if defined(OPENYAMM_SWITCH_MEMORY_PROBE)
    Engine::SwitchProbe::reportTexture("sprite-atlas", uint64_t(page.size[0]), uint64_t(page.size[1]), 0,
                                       gpuBytes);
#endif
    page.gpuBytes = gpuBytes;
    page.lastUse = m_frame;
    package.gpuBytes += gpuBytes;
    m_residentBytes += gpuBytes;
    ++m_statistics.uploadedPages;
    if (m_progress)
    {
        m_progress();
    }
}

void SpriteAtlasCache::preloadPackage(const Engine::AssetFileSystem &assets, const std::string &name)
{
    if (m_failed.contains(name))
    {
        return;
    }
    try
    {
        const std::optional<Engine::SpriteAtlasReference> reference = Engine::parseSpriteAtlasReference(name);
        if (!reference || !hasProgram())
        {
            return;
        }
        Package &package = findPackage(assets, reference->package);
        if (package.preloaded)
        {
            return;
        }
        struct Pending
        {
            int index;
            size_t bytes;
            std::future<PreparedSpriteAtlasPage> future;
        };
        std::deque<Pending> pending;
        const size_t workers = std::clamp(size_t(std::thread::hardware_concurrency() / 2), size_t(1), size_t(2));
#if defined(OPENYAMM_SWITCH)
        // Uncompressed bytes in flight. The decode workers hold whole pages of CPU heap before a single one reaches
        // the driver, and here the heap and the texture pool are the same memory: at 256 MB two workers could hold a
        // quarter of a gigabyte the texture budget never sees. Three pages in flight keep the upload fed.
        constexpr size_t byteBudget = 64 * 1024 * 1024;
#else
        constexpr size_t byteBudget = 256 * 1024 * 1024;
#endif
        size_t pendingBytes = 0;
        size_t next = 0;
        const int maxTextureSize = bgfx::getCaps()->limits.maxTextureSize;
        while (next < package.pages.size() || !pending.empty())
        {
            while (next < package.pages.size() && pending.size() < workers)
            {
                if (bgfx::isValid(package.pages[next].base))
                {
                    ++next;
                    continue;
                }
                const std::string path = package.root + package.atlas.pages[next].texture;
                std::unique_ptr<Engine::AssetReadStream> stream = assets.openReadStream(path);
                std::array<uint8_t, SpriteAtlasCookHeaderBytes> header;
                if (!stream || stream->length() < 0
                    || stream->read(header.data(), header.size()) != int64_t(header.size()))
                {
                    throw std::runtime_error("Missing/truncated " + path);
                }
                const size_t bytes = cookedSpriteAtlasPreparationBytes(header, size_t(stream->length()));
                if (!pending.empty() && pendingBytes + bytes > byteBudget)
                {
                    break;
                }
                const int index = int(next++);
                pending.push_back({index, bytes, std::async(std::launch::async,
                    [this, &assets, &package, index, maxTextureSize]()
                    {
                        return preparePage(assets, package, index, maxTextureSize);
                    })});
                pendingBytes += bytes;
                m_statistics.peakPreparationBytes = std::max(m_statistics.peakPreparationBytes, pendingBytes);
                m_statistics.peakPreparationJobs = std::max(m_statistics.peakPreparationJobs, pending.size());
            }
            if (pending.empty())
            {
                continue;
            }
            Pending &job = pending.front();
            while (job.future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
            {
                if (m_progress)
                {
                    m_progress();
                }
            }
            publishPage(package, job.index, job.future.get());
            pendingBytes -= job.bytes;
            pending.pop_front();
        }
        SpriteBillboardTexture texture;
        // Variant lookups are small and must not first appear during combat or an animation change.
        for (const auto &[id, appearance] : package.atlas.variants)
        {
            load(assets, name, int16_t(id), texture);
        }
        package.preloaded = true;
    }
    catch (const SpriteAtlasBudgetExceeded &)
    {
        // The pages that did fit stay usable and the rest load on demand, so the package is left un-preloaded rather
        // than marked failed.
        if (Engine::diagnosticsEnabled())
        {
            std::cerr << "[SpriteAtlas] " << name << ": budget full while warming, leaving the rest for demand loads\n";
        }
    }
    catch (const std::exception &exception)
    {
        m_failed.insert(name);
        std::cerr << "[SpriteAtlas] " << name << ": " << exception.what() << '\n';
    }
}

void SpriteAtlasCache::preload(
    const Engine::AssetFileSystem &assets, const SpriteFrameTable &frames, uint16_t spriteId)
{
    if (spriteId == 0)
    {
        return;
    }
    for (size_t index = spriteId; index <= std::numeric_limits<uint16_t>::max(); ++index)
    {
        const SpriteFrameEntry *pFrame = frames.getFrame(uint16_t(index), 0);
        if (pFrame == nullptr)
        {
            break;
        }
        for (int octant = 0; octant < 8; ++octant)
        {
            const std::string name = SpriteFrameTable::resolveTexture(*pFrame, octant).textureName;
            if (Engine::parseSpriteAtlasReference(name))
            {
                preloadPackage(assets, name);
            }
        }
        if (!SpriteFrameTable::hasFlag(pFrame->flags, SpriteFrameFlag::HasMore))
        {
            break;
        }
    }
}

bgfx::ProgramHandle SpriteAtlasCache::bind(
    const SpriteBillboardTexture &texture, bgfx::ProgramHandle nativeProgram) const
{
    if (!texture.atlas)
    {
        return nativeProgram;
    }
    bindTexture(1, m_maskSampler, texture.maskHandle, TextureFilterProfile::Billboard,
        BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    bgfx::setTexture(2, m_lookupSampler, texture.lookupHandle,
        BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_MIN_POINT
            | BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIP_POINT);
    bgfx::setUniform(m_rectUniform, texture.atlasRect.data());
    std::array<float, 4> texel = texture.atlasTexel;
    if (!textureFilteringEnabled())
    {
        texel[2] = 0;
    }
    bgfx::setUniform(m_texelUniform, texel.data());
    bgfx::setUniform(m_chromaUniform, texture.chroma.data());
    bgfx::setUniform(m_secondChromaUniform, texture.secondChroma.data());
    bgfx::setUniform(m_thirdChromaUniform, texture.thirdChroma.data());
    bgfx::setUniform(m_fourthChromaUniform, texture.fourthChroma.data());
    return m_program;
}

bgfx::ProgramHandle SpriteAtlasCache::bindOutline(
    const SpriteBillboardTexture &texture, bgfx::ProgramHandle nativeProgram) const
{
    if (!texture.atlas)
    {
        return nativeProgram;
    }
    // Linear alpha sampling smooths the contour independently of the art filtering preference.
    bgfx::setTexture(0, m_outlineSampler, texture.textureHandle, BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    bgfx::setUniform(m_rectUniform, texture.atlasRect.data());
    bgfx::setUniform(m_texelUniform, texture.atlasTexel.data());
    return m_outlineProgram;
}

void SpriteAtlasCache::clear(bool destroyGpu)
{
    for (auto &[name, package] : m_packages)
    {
        releasePackage(package, destroyGpu);
    }

    if (destroyGpu)
    {
        for (bgfx::UniformHandle uniform : {
            m_maskSampler, m_lookupSampler, m_rectUniform, m_texelUniform, m_chromaUniform, m_secondChromaUniform,
            m_thirdChromaUniform, m_fourthChromaUniform, m_outlineSampler})
        {
            if (bgfx::isValid(uniform))
            {
                bgfx::destroy(uniform);
            }
        }
        if (bgfx::isValid(m_outlineProgram))
        {
            bgfx::destroy(m_outlineProgram);
        }
        if (bgfx::isValid(m_program))
        {
            bgfx::destroy(m_program);
        }
    }
    m_packages.clear();
    m_failed.clear();
    m_progress = {};
    m_program = BGFX_INVALID_HANDLE;
    m_outlineProgram = BGFX_INVALID_HANDLE;
    m_outlineSampler = BGFX_INVALID_HANDLE;
    m_maskSampler = BGFX_INVALID_HANDLE;
    m_lookupSampler = BGFX_INVALID_HANDLE;
    m_rectUniform = BGFX_INVALID_HANDLE;
    m_texelUniform = BGFX_INVALID_HANDLE;
    m_chromaUniform = BGFX_INVALID_HANDLE;
    m_secondChromaUniform = BGFX_INVALID_HANDLE;
    m_thirdChromaUniform = BGFX_INVALID_HANDLE;
    m_fourthChromaUniform = BGFX_INVALID_HANDLE;
}
}
