#include "game/render/TextureFiltering.h"

#if defined(OPENYAMM_SWITCH)
#include "engine/BgfxContext.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace OpenYAMM::Game
{
namespace
{
bool g_textureFilteringEnabled = true;
TextureFilteringConfig g_textureFilteringConfig = {};

bool profileUsesMipmaps(TextureFilterProfile profile)
{
    // Smooth text atlases are rasterized at four times the logical size; without mips, small labels alias.
    return profile == TextureFilterProfile::Terrain
        || profile == TextureFilterProfile::BModel
        || profile == TextureFilterProfile::Sky
        || profile == TextureFilterProfile::UiIllustration
        || profile == TextureFilterProfile::SmoothText;
}

bool profileNeedsTransparentEdgeBleed(TextureFilterProfile profile)
{
    switch (profile)
    {
        case TextureFilterProfile::Billboard:
        case TextureFilterProfile::Ui:
        case TextureFilterProfile::UiIllustration:
            return true;

        case TextureFilterProfile::Terrain:
        case TextureFilterProfile::BModel:
        case TextureFilterProfile::Lightmap:
        case TextureFilterProfile::Sky:
        case TextureFilterProfile::Text:
        case TextureFilterProfile::SmoothText:
            return false;
    }

    return false;
}

TextureFilterMode textureFilterModeForProfile(TextureFilterProfile profile)
{
    switch (profile)
    {
        case TextureFilterProfile::Terrain:
            return g_textureFilteringConfig.terrain;

        case TextureFilterProfile::BModel:
            return g_textureFilteringConfig.bmodel;

        case TextureFilterProfile::Lightmap:
            return g_textureFilteringConfig.bmodel;

        case TextureFilterProfile::Sky:
            return g_textureFilteringConfig.sky;

        case TextureFilterProfile::Billboard:
            return g_textureFilteringConfig.billboard;

        case TextureFilterProfile::Ui:
        case TextureFilterProfile::UiIllustration:
            return g_textureFilteringConfig.ui;

        case TextureFilterProfile::Text:
            return g_textureFilteringConfig.text;

        case TextureFilterProfile::SmoothText:
            return TextureFilterMode::Linear;
    }

    return TextureFilterMode::Linear;
}

uint64_t textureFilterSamplerFlagsForMode(TextureFilterMode mode)
{
    switch (mode)
    {
        case TextureFilterMode::Nearest:
            return BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIP_POINT;

        case TextureFilterMode::Linear:
            return BGFX_SAMPLER_NONE;

        case TextureFilterMode::Anisotropic:
            return BGFX_SAMPLER_MIN_ANISOTROPIC | BGFX_SAMPLER_MAG_ANISOTROPIC;
    }

    return BGFX_SAMPLER_NONE;
}

std::vector<uint8_t> convertBgraToRgba(const uint8_t *pPixels, uint32_t pixelBytes)
{
    std::vector<uint8_t> rgbaPixels(pixelBytes);

    for (uint32_t byteOffset = 0; byteOffset + 3 < pixelBytes; byteOffset += 4)
    {
        rgbaPixels[byteOffset + 0] = pPixels[byteOffset + 2];
        rgbaPixels[byteOffset + 1] = pPixels[byteOffset + 1];
        rgbaPixels[byteOffset + 2] = pPixels[byteOffset + 0];
        rgbaPixels[byteOffset + 3] = pPixels[byteOffset + 3];
    }

    return rgbaPixels;
}

// Hands the pixels to bgfx instead of copying them; bgfx frees them once uploaded. Large atlases spend more time in
// the copy than in their mip chain.
const bgfx::Memory *takeBgraTextureUploadMemory(std::vector<uint8_t> &&pixels)
{
    if (pixels.empty())
    {
        return nullptr;
    }

#if defined(__ANDROID__)
    std::vector<uint8_t> rgbaPixels = convertBgraToRgba(pixels.data(), static_cast<uint32_t>(pixels.size()));
    pixels = std::move(rgbaPixels);
#endif
    std::unique_ptr<std::vector<uint8_t>> pOwned = std::make_unique<std::vector<uint8_t>>(std::move(pixels));
    const bgfx::Memory *pMemory = bgfx::makeRef(
        pOwned->data(),
        static_cast<uint32_t>(pOwned->size()),
        [](void *, void *pUserData)
        {
            std::unique_ptr<std::vector<uint8_t>>(static_cast<std::vector<uint8_t> *>(pUserData));
        },
        pOwned.get());
    pOwned.release();
    return pMemory;
}

// Hands a page of uint32_t BGRA texels (the land-shade buffers are megabytes) to bgfx without copying them: the
// vector's storage moves into the release callback and is freed after the upload has been consumed.
const bgfx::Memory *takeBgraPixelsUploadMemory(std::vector<uint32_t> &&pixels)
{
    if (pixels.empty())
    {
        return nullptr;
    }
    std::unique_ptr<std::vector<uint32_t>> pOwned = std::make_unique<std::vector<uint32_t>>(std::move(pixels));
    const bgfx::Memory *pMemory = bgfx::makeRef(
        reinterpret_cast<const uint8_t *>(pOwned->data()),
        static_cast<uint32_t>(pOwned->size() * sizeof(uint32_t)),
        [](void *, void *pUserData)
        {
            std::unique_ptr<std::vector<uint32_t>>(static_cast<std::vector<uint32_t> *>(pUserData));
        },
        pOwned.get());
    pOwned.release();
    return pMemory;
}

// One byte per texel, so the Android channel swap in takeBgraTextureUploadMemory does not apply (it would read the
// coverage of four texels as one BGRA texel).
const bgfx::Memory *takeCoverageTextureUploadMemory(std::vector<uint8_t> &&pixels)
{
    if (pixels.empty())
    {
        return nullptr;
    }

    std::unique_ptr<std::vector<uint8_t>> pOwned = std::make_unique<std::vector<uint8_t>>(std::move(pixels));
    const bgfx::Memory *pMemory = bgfx::makeRef(
        pOwned->data(),
        static_cast<uint32_t>(pOwned->size()),
        [](void *, void *pUserData)
        {
            std::unique_ptr<std::vector<uint8_t>>(static_cast<std::vector<uint8_t> *>(pUserData));
        },
        pOwned.get());
    pOwned.release();
    return pMemory;
}

// Half-resolution levels by 2x2 box filtering of one byte per texel. Coverage is an area fraction, so averaging four
// texels is what the smaller level means; the colour work prepareBgraMipChain does (transparent edge bleed) has
// nothing to work on here.
std::vector<BgraMipLevel> prepareCoverageMipChain(uint16_t width, uint16_t height, std::vector<uint8_t> &&pixels)
{
    std::vector<BgraMipLevel> levels;
    levels.push_back({width, height, std::move(pixels)});

    while (levels.back().width > 1 || levels.back().height > 1)
    {
        const BgraMipLevel &source = levels.back();
        const uint16_t nextWidth = std::max<uint16_t>(1, uint16_t(source.width / 2));
        const uint16_t nextHeight = std::max<uint16_t>(1, uint16_t(source.height / 2));
        BgraMipLevel next;
        next.width = nextWidth;
        next.height = nextHeight;
        next.pixels.resize(size_t(nextWidth) * size_t(nextHeight));

        for (uint16_t y = 0; y < nextHeight; ++y)
        {
            const size_t row0 = size_t(std::min<uint16_t>(uint16_t(y * 2), uint16_t(source.height - 1)));
            const size_t row1 = size_t(std::min<uint16_t>(uint16_t(y * 2 + 1), uint16_t(source.height - 1)));
            for (uint16_t x = 0; x < nextWidth; ++x)
            {
                const size_t column0 = std::min<uint16_t>(uint16_t(x * 2), uint16_t(source.width - 1));
                const size_t column1 = std::min<uint16_t>(uint16_t(x * 2 + 1), uint16_t(source.width - 1));
                const unsigned sum = unsigned(source.pixels[row0 * source.width + column0])
                    + unsigned(source.pixels[row0 * source.width + column1])
                    + unsigned(source.pixels[row1 * source.width + column0])
                    + unsigned(source.pixels[row1 * source.width + column1]);
                next.pixels[size_t(y) * nextWidth + x] = uint8_t((sum + 2) / 4);
            }
        }

        levels.push_back(std::move(next));
    }

    return levels;
}

// The pool that runs out is the driver's, not the C heap: on the console the texture pool and the applet's malloc
// arena are separate budgets (a run holding 1.8 GB of free C heap still failed a 16 MB upload), and the C heap cannot
// be handed to it - every [reclaim] of that run trimmed 0 bytes, because the free space sat between live blocks.
// So the one lever left is the size of the request itself. Once the driver has refused an upload for want of a
// contiguous block, every later upload whose top level is big enough to be a risk is sent one level down: a quarter
// of the bytes, and that texture alone at half its resolution.
constexpr uint32_t SwitchHalfResolutionUploadBytes = 4u * 1024u * 1024u;

bool switchTexturePoolExhaustedOnce()
{
#if defined(OPENYAMM_SWITCH)
    // Read after a frame has been submitted: bgfx runs the GL calls on its own thread, so a create cannot see its own
    // failure. What it can do is notice that one happened at all, and never ask for that size again.
    return Engine::glAllocOutOfMemoryCount() != 0;
#else
    return false;
#endif
}

// 0 normally; 1 when the chain starts large and the driver has already refused a block that size.
uint8_t firstUploadLevel(const std::vector<BgraMipLevel> &levels, bool coverageOnly)
{
    // Coverage atlases are text: half of it is unreadable, and they are already one byte per texel.
    if (coverageOnly || levels.size() < 2 || !switchTexturePoolExhaustedOnce())
    {
        return 0;
    }

    if (levels.front().pixels.size() < SwitchHalfResolutionUploadBytes)
    {
        return 0;
    }

    static std::atomic<uint32_t> reported{0};

    if (reported.fetch_add(1, std::memory_order_relaxed) < 12)
    {
        std::cout << "[texdown] " << levels.front().width << "x" << levels.front().height
                  << " top_bytes=" << levels.front().pixels.size()
                  << " -> " << levels[1].width << "x" << levels[1].height
                  << " (the driver refused a block this large once)\n" << std::flush;
    }

    return 1;
}

// Consumes the levels' pixels once the texture exists.
bgfx::TextureHandle createBgraTextureWithMipChain(
    std::vector<BgraMipLevel> &mipLevels,
    TextureFilterProfile profile,
    uint64_t extraFlags,
    bgfx::TextureFormat::Enum uploadFormat = bgfx::TextureFormat::Unknown,
    bool coverageOnly = false)
{
    if (mipLevels.empty())
    {
        return BGFX_INVALID_HANDLE;
    }

    const bgfx::TextureFormat::Enum format =
        uploadFormat == bgfx::TextureFormat::Unknown ? bgraTextureUploadFormat() : uploadFormat;
    const uint8_t firstLevel = firstUploadLevel(mipLevels, coverageOnly);

    const bgfx::TextureHandle textureHandle = bgfx::createTexture2D(
        mipLevels[firstLevel].width,
        mipLevels[firstLevel].height,
        true,
        1,
        format,
        textureFilterSamplerFlags(profile) | extraFlags);

    if (!bgfx::isValid(textureHandle))
    {
        return BGFX_INVALID_HANDLE;
    }

    for (uint8_t mipLevelIndex = 0; mipLevelIndex + firstLevel < mipLevels.size(); ++mipLevelIndex)
    {
        BgraMipLevel &mipLevel = mipLevels[size_t(mipLevelIndex) + firstLevel];
        bgfx::updateTexture2D(
            textureHandle,
            0,
            mipLevelIndex,
            0,
            0,
            mipLevel.width,
            mipLevel.height,
            coverageOnly ? takeCoverageTextureUploadMemory(std::move(mipLevel.pixels))
                         : takeBgraTextureUploadMemory(std::move(mipLevel.pixels)));
    }

    return textureHandle;
}
}

uint64_t textureFilterSamplerFlags(TextureFilterProfile profile)
{
    return textureFilterSamplerFlagsForMode(textureFilterModeForProfile(profile));
}

bool textureFilteringEnabled()
{
    return g_textureFilteringEnabled;
}

void setTextureFilteringEnabled(bool enabled)
{
    g_textureFilteringEnabled = enabled;
    g_textureFilteringConfig.enabled = enabled;
}

void setTextureFilteringConfig(const TextureFilteringConfig &config)
{
    g_textureFilteringConfig = config;
    g_textureFilteringEnabled = config.enabled;
}

bool toggleTextureFilteringEnabled()
{
    g_textureFilteringEnabled = !g_textureFilteringEnabled;
    g_textureFilteringConfig.enabled = g_textureFilteringEnabled;
    return g_textureFilteringEnabled;
}

uint32_t textureBindingSamplerFlags(TextureFilterProfile profile, uint32_t extraFlags)
{
    uint64_t profileFlags = textureFilterSamplerFlags(profile);

    if (!g_textureFilteringEnabled)
    {
        profileFlags = BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIP_POINT;
    }

    return uint32_t(profileFlags) | extraFlags;
}

bgfx::TextureFormat::Enum bgraTextureUploadFormat()
{
#if defined(__ANDROID__)
    return bgfx::TextureFormat::RGBA8;
#else
    return bgfx::TextureFormat::BGRA8;
#endif
}

const bgfx::Memory *copyBgraTextureUploadMemory(const uint8_t *pPixels, uint32_t pixelBytes)
{
    if (pPixels == nullptr || pixelBytes == 0)
    {
        return nullptr;
    }

#if defined(__ANDROID__)
    const std::vector<uint8_t> rgbaPixels = convertBgraToRgba(pPixels, pixelBytes);
    return bgfx::copy(rgbaPixels.data(), static_cast<uint32_t>(rgbaPixels.size()));
#else
    return bgfx::copy(pPixels, pixelBytes);
#endif
}

bool prepareBgraTexturePixelsForUploadInPlace(
    uint16_t width,
    uint16_t height,
    std::vector<uint8_t> &pixels,
    TextureFilterProfile profile)
{
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t expectedPixelBytes = pixelCount * 4;

    if (!profileNeedsTransparentEdgeBleed(profile)
        || pixelCount == 0
        || pixels.size() < expectedPixelBytes
        || !Engine::hasMixedBgraTransparency(pixels.data(), pixelCount))
    {
        return false;
    }

    Engine::bleedTransparentBgraEdgeColors(width, height, pixels);
    return true;
}

void bindTexture(
    uint8_t stage,
    bgfx::UniformHandle sampler,
    bgfx::TextureHandle textureHandle,
    TextureFilterProfile profile,
    uint32_t extraFlags)
{
    bgfx::setTexture(stage, sampler, textureHandle, textureBindingSamplerFlags(profile, extraFlags));
}

// L2 for the uploads that carry no mip chain. The 183 failures were nine 2048x2048 requests and every one of them
// went through here: createBgraTexture2D calls bgfx::createTexture2D directly when the profile has no mips, so
// firstUploadLevel (the mip-chain lever) never saw one. Same rule as the chain: once the driver has refused one
// large block, send a half-size copy - a quarter of the bytes - instead of the top level. A half-size BGRA copy is
// a 2x2 box average per channel; normalised texture coordinates still cover the whole image, only sharpness is lost.
bool downscaleBgraUploadForExhaustedPool(
    uint16_t &width,
    uint16_t &height,
    const uint8_t *&pPixels,
    uint32_t &pixelBytes,
    std::vector<uint8_t> &storage,
    bool coverageOnly)
{
    if (coverageOnly
    ||  !switchTexturePoolExhaustedOnce()
    ||  pixelBytes < SwitchHalfResolutionUploadBytes
    ||  width < 2 || height < 2
    ||  size_t(pixelBytes) < size_t(width) * size_t(height) * 4)
    {
        return false;
    }

    const uint16_t halfWidth  = std::max<uint16_t>(1, uint16_t(width / 2));
    const uint16_t halfHeight = std::max<uint16_t>(1, uint16_t(height / 2));
    storage.assign(size_t(halfWidth) * size_t(halfHeight) * 4, 0);

    for (uint16_t y = 0; y < halfHeight; ++y)
    {
        const size_t row0 = size_t(std::min<uint16_t>(uint16_t(y * 2), uint16_t(height - 1)));
        const size_t row1 = size_t(std::min<uint16_t>(uint16_t(y * 2 + 1), uint16_t(height - 1)));
        for (uint16_t x = 0; x < halfWidth; ++x)
        {
            const size_t column0 = std::min<size_t>(size_t(x) * 2, size_t(width - 1)) * 4;
            const size_t column1 = std::min<size_t>(size_t(x) * 2 + 1, size_t(width - 1)) * 4;
            for (size_t channel = 0; channel < 4; ++channel)
            {
                const unsigned sum = unsigned(pPixels[row0 * size_t(width) * 4 + column0 + channel])
                    + unsigned(pPixels[row0 * size_t(width) * 4 + column1 + channel])
                    + unsigned(pPixels[row1 * size_t(width) * 4 + column0 + channel])
                    + unsigned(pPixels[row1 * size_t(width) * 4 + column1 + channel]);
                storage[(size_t(y) * size_t(halfWidth) + size_t(x)) * 4 + channel] = uint8_t((sum + 2) / 4);
            }
        }
    }

    static std::atomic<uint32_t> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 12)
    {
        std::cout << "[texdown] " << width << "x" << height
                  << " top_bytes=" << pixelBytes
                  << " -> " << halfWidth << "x" << halfHeight
                  << " (no mip chain; the driver refused a block this large once)\n" << std::flush;
    }

    width = halfWidth;
    height = halfHeight;
    pPixels = storage.data();
    pixelBytes = static_cast<uint32_t>(storage.size());
    return true;
}

bgfx::TextureHandle createBgraTexture2D(
    uint16_t width,
    uint16_t height,
    const uint8_t *pPixels,
    uint32_t pixelBytes,
    TextureFilterProfile profile,
    uint64_t extraFlags,
    BgraTexturePixelPreparation pixelPreparation,
    uint16_t *pUploadedWidth,
    uint16_t *pUploadedHeight)
{
    if (pPixels == nullptr || pixelBytes == 0)
    {
        return BGFX_INVALID_HANDLE;
    }

    std::vector<uint8_t> uploadPixels;

    if (pixelPreparation == BgraTexturePixelPreparation::Required
        && profileNeedsTransparentEdgeBleed(profile))
    {
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);

        if (pixelBytes >= pixelCount * 4 && Engine::hasMixedBgraTransparency(pPixels, pixelCount))
        {
            uploadPixels.assign(pPixels, pPixels + pixelBytes);
            Engine::bleedTransparentBgraEdgeColors(width, height, uploadPixels);
        }
    }

    const uint8_t *pUploadPixels = uploadPixels.empty() ? pPixels : uploadPixels.data();

    if (profileUsesMipmaps(profile))
    {
        std::vector<BgraMipLevel> mipLevels =
            prepareBgraMipChain(width, height, std::span<const uint8_t>(pUploadPixels, pixelBytes));
        const bgfx::TextureHandle mipTextureHandle = createBgraTextureWithMipChain(mipLevels, profile, extraFlags);

        if (bgfx::isValid(mipTextureHandle))
        {
            if (pUploadedWidth != nullptr)
            {
                *pUploadedWidth = width;
            }
            if (pUploadedHeight != nullptr)
            {
                *pUploadedHeight = height;
            }
            return mipTextureHandle;
        }
    }

    uint16_t uploadWidth  = width;
    uint16_t uploadHeight = height;
    uint32_t uploadBytes  = pixelBytes;
    std::vector<uint8_t> downscaledPixels;
    downscaleBgraUploadForExhaustedPool(uploadWidth, uploadHeight, pUploadPixels, uploadBytes, downscaledPixels, false);

    const bgfx::Memory *pUploadMemory = copyBgraTextureUploadMemory(pUploadPixels, uploadBytes);
    if (pUploadMemory == nullptr)
    {
        return BGFX_INVALID_HANDLE;
    }
    if (pUploadedWidth != nullptr)
    {
        *pUploadedWidth = uploadWidth;
    }
    if (pUploadedHeight != nullptr)
    {
        *pUploadedHeight = uploadHeight;
    }
    return bgfx::createTexture2D(
        uploadWidth,
        uploadHeight,
        false,
        1,
        bgraTextureUploadFormat(),
        textureFilterSamplerFlags(profile) | extraFlags,
        pUploadMemory);
}

PreparedBgraTexture prepareBgraTexture2D(
    uint16_t width,
    uint16_t height,
    const uint8_t *pPixels,
    uint32_t pixelBytes,
    TextureFilterProfile profile,
    BgraTexturePixelPreparation pixelPreparation)
{
    if (pPixels == nullptr || pixelBytes == 0)
    {
        return {};
    }

    return prepareBgraTexture2D(
        width, height, std::vector<uint8_t>(pPixels, pPixels + pixelBytes), profile, pixelPreparation);
}

PreparedBgraTexture prepareBgraTexture2D(
    uint16_t width,
    uint16_t height,
    std::vector<uint8_t> pixels,
    TextureFilterProfile profile,
    BgraTexturePixelPreparation pixelPreparation)
{
    PreparedBgraTexture prepared;

    if (pixels.empty())
    {
        return prepared;
    }

    if (pixelPreparation == BgraTexturePixelPreparation::Required)
    {
        prepareBgraTexturePixelsForUploadInPlace(width, height, pixels, profile);
    }

    if (profileUsesMipmaps(profile))
    {
        prepared.levels = prepareBgraMipChain(width, height, std::move(pixels));
        prepared.mips = !prepared.levels.empty();
    }

    if (prepared.levels.empty())
    {
        prepared.levels.push_back({width, height, std::move(pixels)});
    }

    return prepared;
}

PreparedBgraTexture prepareCoverageTexture2D(
    uint16_t width,
    uint16_t height,
    std::vector<uint8_t> pixels,
    TextureFilterProfile profile)
{
    const size_t texelCount = size_t(width) * size_t(height);

    // No one-channel sampling on this GPU: keep the four-byte path, which the shader draws exactly as before. The
    // choice is made here rather than at the draw because this is the last point that still holds the BGRA pixels.
    if (width == 0 || height == 0 || pixels.size() < texelCount * 4
        || (bgfx::getCaps()->formats[bgfx::TextureFormat::R8] & BGFX_CAPS_FORMAT_TEXTURE_2D) == 0)
    {
        return prepareBgraTexture2D(width, height, std::move(pixels), profile,
            BgraTexturePixelPreparation::AlreadyPrepared);
    }

    // In place: the write index i always trails the read index 4 * i + 3, so no texel is read after it is overwritten.
    for (size_t i = 0; i < texelCount; ++i)
    {
        pixels[i] = pixels[i * 4 + 3];
    }
    pixels.resize(texelCount);
    // Give the three dropped bytes back before the mip chain copies the level: the atlas is the largest single
    // buffer this port holds at load time, and the copy would otherwise pay for it twice.
    pixels.shrink_to_fit();

    PreparedBgraTexture prepared;
    prepared.coverageOnly = true;

    if (profileUsesMipmaps(profile))
    {
        prepared.levels = prepareCoverageMipChain(width, height, std::move(pixels));
        prepared.mips = !prepared.levels.empty();
    }

    if (prepared.levels.empty())
    {
        prepared.levels.push_back({width, height, std::move(pixels)});
    }

    return prepared;
}

bgfx::TextureHandle createPreparedBgraTexture2D(
    const PreparedBgraTexture &prepared, TextureFilterProfile profile, uint64_t extraFlags)
{
    PreparedBgraTexture copy = prepared;
    return createPreparedBgraTexture2D(std::move(copy), profile, extraFlags);
}

bgfx::TextureHandle createPreparedBgraTexture2D(
    PreparedBgraTexture &&prepared, TextureFilterProfile profile, uint64_t extraFlags)
{
    if (prepared.levels.empty())
    {
        return BGFX_INVALID_HANDLE;
    }

    const bgfx::TextureFormat::Enum uploadFormat = prepared.coverageOnly
        ? bgfx::TextureFormat::R8
        : bgraTextureUploadFormat();

    if (prepared.mips)
    {
        const bgfx::TextureHandle mipTextureHandle =
            createBgraTextureWithMipChain(prepared.levels, profile, extraFlags, uploadFormat,
                prepared.coverageOnly);

        if (bgfx::isValid(mipTextureHandle))
        {
            return mipTextureHandle;
        }
    }

    BgraMipLevel &top = prepared.levels.front();
    if (!prepared.coverageOnly)
    {
        uint16_t uploadWidth  = top.width;
        uint16_t uploadHeight = top.height;
        const uint8_t *pUploadPixels = top.pixels.data();
        uint32_t uploadBytes = static_cast<uint32_t>(top.pixels.size());
        std::vector<uint8_t> downscaledPixels;
        if (downscaleBgraUploadForExhaustedPool(uploadWidth, uploadHeight, pUploadPixels, uploadBytes, downscaledPixels, false))
        {
            return bgfx::createTexture2D(
                uploadWidth,
                uploadHeight,
                false,
                1,
                uploadFormat,
                textureFilterSamplerFlags(profile) | extraFlags,
                takeBgraTextureUploadMemory(std::move(downscaledPixels)));
        }
    }
    return bgfx::createTexture2D(
        top.width,
        top.height,
        false,
        1,
        uploadFormat,
        textureFilterSamplerFlags(profile) | extraFlags,
        prepared.coverageOnly ? takeCoverageTextureUploadMemory(std::move(top.pixels))
                              : takeBgraTextureUploadMemory(std::move(top.pixels)));
}

void updateBgraTextureArrayLayer(
    bgfx::TextureHandle texture, uint16_t layer, const std::vector<BgraMipLevel> &levels)
{
    if (!bgfx::isValid(texture))
    {
        return;
    }
    for (uint8_t index = 0; index < levels.size(); ++index)
    {
        const BgraMipLevel &level = levels[index];
        bgfx::updateTexture2D(texture, layer, index, 0, 0, level.width, level.height,
            copyBgraTextureUploadMemory(level.pixels.data(), level.pixels.size()));
    }
}

void updateBgraTextureArrayLayer(
    bgfx::TextureHandle texture,
    uint16_t layer,
    uint16_t width,
    uint16_t height,
    const std::vector<uint8_t> &pixels,
    uint8_t alphaCutoff)
{
    if (bgfx::isValid(texture))
    {
        updateBgraTextureArrayLayer(texture, layer, prepareBgraMipChain(width, height, pixels, alphaCutoff));
    }
}

namespace
{
bgfx::TextureFormat::Enum checkedCookedTextureFormat(const Engine::CookedTexture &texture)
{
    const bgfx::TextureFormat::Enum format = Engine::textureBlockFormat(texture.codec);
    if ((bgfx::getCaps()->formats[format] & BGFX_CAPS_FORMAT_TEXTURE_2D) == 0)
    {
        throw std::runtime_error("The GPU cannot sample " + std::string(Engine::textureBlockCodecName(texture.codec))
            + " cooked textures; install the asset package built for this platform's texture profile");
    }
    if (texture.width > bgfx::getCaps()->limits.maxTextureSize
        || texture.height > bgfx::getCaps()->limits.maxTextureSize)
    {
        throw std::runtime_error("Cooked texture exceeds the GPU size limit");
    }
    return format;
}
}

bgfx::TextureHandle createCookedTexture2D(
    const Engine::CookedTexture &texture, TextureFilterProfile profile, uint64_t extraFlags)
{
    const bgfx::TextureFormat::Enum format = checkedCookedTextureFormat(texture);
    return bgfx::createTexture2D(texture.width, texture.height, texture.levels > 1, 1, format,
        textureFilterSamplerFlags(profile) | extraFlags,
        bgfx::copy(texture.blocks.data(), uint32_t(texture.blocks.size())));
}

bgfx::TextureHandle createCookedTexture2DArray(
    std::span<const Engine::CookedTexture *const> layers, TextureFilterProfile profile)
{
    if (layers.empty())
    {
        return BGFX_INVALID_HANDLE;
    }
    const Engine::CookedTexture &first = *layers.front();
    const bgfx::TextureFormat::Enum format = checkedCookedTextureFormat(first);
    // bgfx array memory: each layer's whole mip chain in turn.
    const bgfx::Memory *pMemory = bgfx::alloc(uint32_t(first.blocks.size() * layers.size()));
    uint8_t *pTarget = pMemory->data;
    for (const Engine::CookedTexture *pLayer : layers)
    {
        if (pLayer->codec != first.codec || pLayer->width != first.width || pLayer->height != first.height
            || pLayer->levels != first.levels)
        {
            throw std::invalid_argument("Cooked array layers differ in codec, size or mips");
        }
        std::memcpy(pTarget, pLayer->blocks.data(), pLayer->blocks.size());
        pTarget += pLayer->blocks.size();
    }
    return bgfx::createTexture2D(first.width, first.height, first.levels > 1, uint16_t(layers.size()), format,
        textureFilterSamplerFlags(profile), pMemory);
}

bgfx::TextureHandle createSurfaceTexture2D(
    uint16_t width,
    uint16_t height,
    const std::vector<uint8_t> &pixels,
    const Engine::CookedTexture *pCookedTexture,
    TextureFilterProfile profile)
{
    if (pCookedTexture != nullptr)
    {
        return createCookedTexture2D(*pCookedTexture, profile);
    }
    return createBgraTexture2D(width, height, pixels.data(), uint32_t(pixels.size()), profile);
}

bgfx::TextureHandle createEmptyBgraTexture2D(
    uint16_t width,
    uint16_t height,
    TextureFilterProfile profile,
    uint64_t extraFlags)
{
    return bgfx::createTexture2D(
        width,
        height,
        false,
        1,
        bgraTextureUploadFormat(),
        textureFilterSamplerFlags(profile) | extraFlags);
}
}
