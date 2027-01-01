#include "engine/FontAsset.h"

#include "engine/AssetFileSystem.h"
#include "engine/Utf8Text.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include <utility>

namespace OpenYAMM::Engine
{
void reportMissingGlyph(uint32_t point)
{
    static std::mutex mutex;
    static std::unordered_set<uint32_t> reported;
    const std::lock_guard lock(mutex);
    if (!reported.insert(point).second)
    {
        return;
    }
    std::string character;
    Utf8::append(character, point);
    std::cout << "Font: no glyph for U+" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << point
              << std::dec << std::nouppercase << std::setfill(' ') << " '" << character << "', drawn as '?'\n";
}

int FontAtlas::glyphIndex(uint32_t point) const
{
    // A no-break space (U+00A0) draws as a space; Utf8::wrap never breaks a line there ("6 % per level").
    if (point == 0xa0)
    {
        point = ' ';
    }

    if (unicode)
    {
        const auto found = unicodeGlyphIndices.find(point);
        if (found != unicodeGlyphIndices.end())
        {
            return found->second;
        }
        if (point > ' ')
        {
            reportMissingGlyph(point);
        }
        const auto question = unicodeGlyphIndices.find('?');
        return question != unicodeGlyphIndices.end() ? question->second : -1;
    }
    std::optional<uint8_t> byte = Utf8::toCp1252(point);
    if (!byte)
    {
        reportMissingGlyph(point);
        byte = uint8_t('?');
    }
    return *byte >= firstChar && *byte <= lastChar ? int(*byte) : -1;
}

const FontGlyphMetrics &FontAtlas::glyph(int index) const
{
    return unicode ? unicodeGlyphMetrics[size_t(index)] : glyphMetrics[size_t(index)];
}

FontGlyphPlacement FontAtlas::placement(int index) const
{
    if (unicode)
    {
        return unicodeGlyphPlacements[size_t(index)];
    }
    FontGlyphPlacement place;
    place.x = (index % 16) * (atlasCellWidth + 2 * atlasPadding);
    place.y = (index / 16) * (fontHeight + 2 * atlasPadding);
    place.width = glyphMetrics[size_t(index)].width + 2 * atlasPadding;
    place.height = fontHeight + 2 * atlasPadding;
    place.top = -atlasPadding;
    return place;
}

float FontAtlas::kerning(uint32_t previous, uint32_t current) const
{
    // Legacy pairs are Windows-1252 bytes; Unicode faces keep no kerning.
    const std::optional<uint8_t> previousByte = unicode ? std::nullopt : Utf8::toCp1252(previous);
    const std::optional<uint8_t> currentByte = unicode ? std::nullopt : Utf8::toCp1252(current);
    if (!previousByte || !currentByte)
    {
        return 0.0f;
    }
    const auto found = kerningPairs.find(uint16_t(*previousByte * 256 + *currentByte));
    return found == kerningPairs.end() ? 0.0f : found->second;
}

namespace
{
struct BitmapFont
{
    int firstChar = 0;
    int lastChar = 0;
    int fontHeight = 0;
    std::array<FontGlyphMetrics, 256> glyphMetrics = {{}};
    std::array<uint32_t, 256> glyphOffsets = {{}};
    std::vector<uint8_t> pixels;
};

std::string normalizedFontName(std::string name)
{
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char character)
    {
        return std::tolower(character);
    });
    return name;
}

int32_t readInt32Le(const uint8_t *pBytes)
{
    return static_cast<int32_t>(
        static_cast<uint32_t>(pBytes[0])
        | (static_cast<uint32_t>(pBytes[1]) << 8)
        | (static_cast<uint32_t>(pBytes[2]) << 16)
        | (static_cast<uint32_t>(pBytes[3]) << 24));
}

uint32_t readUint32Le(const uint8_t *pBytes)
{
    return static_cast<uint32_t>(
        static_cast<uint32_t>(pBytes[0])
        | (static_cast<uint32_t>(pBytes[1]) << 8)
        | (static_cast<uint32_t>(pBytes[2]) << 16)
        | (static_cast<uint32_t>(pBytes[3]) << 24));
}

bool validateBitmapFont(
    const BitmapFont &font,
    const std::vector<uint8_t> &pixels)
{
    if (font.firstChar < 0
        || font.firstChar > 255
        || font.lastChar < 0
        || font.lastChar > 255
        || font.firstChar > font.lastChar
        || font.fontHeight <= 0)
    {
        return false;
    }

    for (int glyphIndex = 0; glyphIndex < 256; ++glyphIndex)
    {
        const FontGlyphMetrics &metrics = font.glyphMetrics[glyphIndex];

        if (glyphIndex < font.firstChar || glyphIndex > font.lastChar)
        {
            continue;
        }

        if (metrics.width < 0 || metrics.width > 1024 || metrics.leftSpacing < -512 || metrics.leftSpacing > 512
            || metrics.rightSpacing < -512 || metrics.rightSpacing > 512)
        {
            return false;
        }

        const uint64_t glyphSize = static_cast<uint64_t>(font.fontHeight) * static_cast<uint64_t>(metrics.width);
        const uint64_t glyphEnd = static_cast<uint64_t>(font.glyphOffsets[glyphIndex]) + glyphSize;

        if (glyphEnd > pixels.size())
        {
            return false;
        }
    }

    return true;
}

std::optional<BitmapFont> parseBitmapFont(const std::vector<uint8_t> &bytes)
{
    constexpr size_t FontHeaderSize = 32;
    constexpr size_t Mm7AtlasSize = 4096;

    if (bytes.size() < FontHeaderSize + Mm7AtlasSize)
    {
        return std::nullopt;
    }

    const uint8_t *pBytes = bytes.data();

    if (pBytes[2] != 8 || pBytes[3] != 0 || pBytes[4] != 0 || pBytes[6] != 0 || pBytes[7] != 0)
    {
        return std::nullopt;
    }

    BitmapFont font = {};
    font.firstChar = pBytes[0];
    font.lastChar = pBytes[1];
    font.fontHeight = pBytes[5];

    for (int glyphIndex = 0; glyphIndex < 256; ++glyphIndex)
    {
        const size_t metricOffset = FontHeaderSize + static_cast<size_t>(glyphIndex) * 12;
        font.glyphMetrics[glyphIndex].leftSpacing = readInt32Le(&pBytes[metricOffset]);
        font.glyphMetrics[glyphIndex].width = readInt32Le(&pBytes[metricOffset + 4]);
        font.glyphMetrics[glyphIndex].rightSpacing = readInt32Le(&pBytes[metricOffset + 8]);
    }

    for (int glyphIndex = 0; glyphIndex < 256; ++glyphIndex)
    {
        const size_t offsetPosition = FontHeaderSize + 256 * 12 + static_cast<size_t>(glyphIndex) * 4;
        font.glyphOffsets[glyphIndex] = readUint32Le(&pBytes[offsetPosition]);
    }

    font.pixels.assign(bytes.begin() + static_cast<ptrdiff_t>(FontHeaderSize + Mm7AtlasSize), bytes.end());

    if (!validateBitmapFont(font, font.pixels))
    {
        return std::nullopt;
    }

    return font;
}


struct FreeTypeFace
{
    FT_Library library = nullptr;
    FT_Face face = nullptr;

    ~FreeTypeFace()
    {
        if (face != nullptr)
        {
            FT_Done_Face(face);
        }
        if (library != nullptr)
        {
            FT_Done_FreeType(library);
        }
    }
};

uint32_t cp1252CodePoint(int character)
{
    constexpr std::array<uint32_t, 32> Extended = {
        0x20ac, 0, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021,
        0x2c6, 0x2030, 0x160, 0x2039, 0x152, 0, 0x17d, 0,
        0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
        0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0, 0x17e, 0x178};
    if (character < 32 || character == 127)
    {
        return 0;
    }
    return character >= 128 && character < 160 ? Extended[character - 128] : uint32_t(character);
}

// `shadow` allocates the second, black mask atlas. A Unicode atlas never needs one: the renderer draws its shadow by
// sampling the glyph itself black (see GameplayHudCommon), and at CJK sizes that unused copy is tens of megabytes per
// face on a console with no swap.
void allocateAtlas(FontAtlasImage &image, bool white = false, bool shadow = true)
{
    FontAtlas &atlas = image.atlas;
    const size_t byteCount = size_t(atlas.atlasWidth) * atlas.atlasHeight * 4;
    atlas.mainAtlasPixels.resize(byteCount, white || atlas.atlasScale > 1 ? 255 : 0);
    image.shadowPixels.assign(shadow ? byteCount : 0, 0);
    // White even outside the ink prevents dark fringes with straight-alpha
    // bilinear filtering.
    for (size_t offset = 3; offset < byteCount; offset += 4)
    {
        atlas.mainAtlasPixels[offset] = 0;
    }
}

void copyBitmapGlyph(const BitmapFont &font, int character, FontAtlasImage &image)
{
    FontAtlas &atlas = image.atlas;
    const int scale = atlas.atlasScale;
    const int cellX = (character % 16) * (atlas.atlasCellWidth + 2 * atlas.atlasPadding) * scale;
    const int cellY = (character / 16) * (atlas.fontHeight + 2 * atlas.atlasPadding) * scale;
    const int width = font.glyphMetrics[character].width;
    for (int y = 0; y < font.fontHeight * scale; ++y)
    {
        for (int x = 0; x < width * scale; ++x)
        {
            const uint8_t value = font.pixels[font.glyphOffsets[character] + size_t(y / scale) * width + x / scale];
            const size_t offset = (size_t(cellY + atlas.atlasPadding * scale + y) * atlas.atlasWidth
                + cellX + atlas.atlasPadding * scale + x) * 4;
            if (value > 1)
            {
                atlas.mainAtlasPixels[offset + 0] = 255;
                atlas.mainAtlasPixels[offset + 1] = 255;
                atlas.mainAtlasPixels[offset + 2] = 255;
                atlas.mainAtlasPixels[offset + 3] = 255;
            }
            image.shadowPixels[offset + 3] = value == 1 ? 255 : 0;
        }
    }
}

struct RenderedGlyph
{
    uint32_t point = 0;
    FontGlyphMetrics metrics;
    int rows = 0;
    int top = 0;
    std::vector<uint8_t> coverage;
};

// Packs the glyphs in shelves, the tallest first, and returns the atlas width and height, 0 when it would exceed the
// texture limit. Each place keeps padding pixels clear around the glyph against bilinear bleeding.
std::pair<int, int> packGlyphShelves(
    const std::vector<RenderedGlyph> &glyphs,
    int padding,
    std::vector<FontGlyphPlacement> &placements)
{
    constexpr int MaximumSize = 8192;
    std::vector<size_t> order(glyphs.size());
    size_t area = 0;
    for (size_t index = 0; index < glyphs.size(); ++index)
    {
        order[index] = index;
        area += size_t(glyphs[index].metrics.width + 2 * padding) * size_t(glyphs[index].rows + 2 * padding);
    }
    std::stable_sort(order.begin(), order.end(), [&glyphs](size_t left, size_t right)
    {
        return glyphs[left].rows > glyphs[right].rows;
    });
    int width = 256;
    while (width < MaximumSize && size_t(width) * size_t(width) < area + area / 4)
    {
        width *= 2;
    }
    placements.assign(glyphs.size(), {});
    int shelfX = 0;
    int shelfY = 0;
    int shelfHeight = 0;
    for (const size_t index : order)
    {
        const RenderedGlyph &glyph = glyphs[index];
        const int placeWidth = glyph.metrics.width + 2 * padding;
        const int placeHeight = glyph.rows + 2 * padding;
        if (shelfX + placeWidth > width)
        {
            shelfY += shelfHeight;
            shelfX = 0;
            shelfHeight = 0;
        }
        placements[index] = {shelfX, shelfY, placeWidth, placeHeight, glyph.top - padding};
        shelfX += placeWidth;
        shelfHeight = std::max(shelfHeight, placeHeight);
    }
    const int height = shelfY + shelfHeight;
    return height > MaximumSize ? std::pair{0, 0} : std::pair{width, std::max(1, height)};
}

// A Unicode face: ASCII, the Windows-1252 characters the English tables use and every character of the descriptor's
// character list, each rendered once at rasterHeight and packed. A character the font file lacks is left out, to be
// drawn as '?' and reported when text asks for it.
std::optional<FontAtlasImage> buildUnicodeAtlas(
    FT_Face face,
    const std::string &characterList,
    const std::string &name,
    int displayHeight,
    int rasterHeight,
    int baseline,
    std::string &error)
{
    std::set<uint32_t> points;
    for (int byte = 32; byte < 256; ++byte)
    {
        if (cp1252CodePoint(byte) != 0)
        {
            points.insert(cp1252CodePoint(byte));
        }
    }
    for (const uint32_t point : Utf8::codePoints(characterList))
    {
        if (Utf8::isTypeable(point))
        {
            points.insert(point);
        }
    }
    constexpr size_t MaximumGlyphs = 16384;
    if (points.size() > MaximumGlyphs)
    {
        error = "Unicode font lists more than " + std::to_string(MaximumGlyphs) + " characters: " + name;
        return std::nullopt;
    }

    std::vector<RenderedGlyph> glyphs;
    glyphs.reserve(points.size());
    size_t missing = 0;
    // Building a CJK face means rendering every character of its list once (3737 of them here) and then filling a
    // 4096-wide atlas pixel by pixel. That is seconds of the console's CPU, and it happens inside one frame, so the
    // line below has to say how much of the frame this face cost and where inside the build it went.
    const auto atlasBuildBegin = std::chrono::steady_clock::now();
    for (const uint32_t point : points)
    {
        if (FT_Get_Char_Index(face, point) == 0)
        {
            ++missing;
            continue;
        }
        if (FT_Load_Char(face, point, FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP) != 0
            || FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0
            || (face->glyph->bitmap.rows != 0 && face->glyph->bitmap.pixel_mode != FT_PIXEL_MODE_GRAY))
        {
            error = "Unable to render Unicode glyph U+" + std::to_string(point) + ": " + name;
            return std::nullopt;
        }
        const FT_GlyphSlot pGlyph = face->glyph;
        const FT_Bitmap &bitmap = pGlyph->bitmap;
        RenderedGlyph glyph;
        glyph.point = point;
        glyph.metrics.leftSpacing = pGlyph->bitmap_left;
        glyph.metrics.width = int(bitmap.width);
        glyph.metrics.outlineAdvance = pGlyph->linearHoriAdvance / 65536.0f;
        glyph.metrics.rightSpacing =
            int(std::round(glyph.metrics.outlineAdvance)) - glyph.metrics.leftSpacing - glyph.metrics.width;
        glyph.rows = int(bitmap.rows);
        glyph.top = baseline - pGlyph->bitmap_top;
        glyph.coverage.resize(size_t(bitmap.width) * bitmap.rows);
        for (unsigned int y = 0; y < bitmap.rows; ++y)
        {
            const uint8_t *pRow =
                bitmap.buffer + (bitmap.pitch >= 0 ? y : bitmap.rows - 1 - y) * size_t(std::abs(bitmap.pitch));
            std::copy(pRow, pRow + bitmap.width, glyph.coverage.begin() + size_t(y) * bitmap.width);
        }
        glyphs.push_back(std::move(glyph));
    }
    const auto atlasRenderDone = std::chrono::steady_clock::now();

    FontAtlasImage image;
    FontAtlas &atlas = image.atlas;
    atlas.unicode = true;
    atlas.atlasScale = 1;
    atlas.atlasPadding = 2;
    atlas.fontHeight = displayHeight;
    atlas.rasterHeight = rasterHeight;
    atlas.layoutScale = float(displayHeight) / float(rasterHeight);
    const auto [width, height] = packGlyphShelves(glyphs, atlas.atlasPadding, atlas.unicodeGlyphPlacements);
    const auto atlasPackDone = std::chrono::steady_clock::now();
    if (width == 0)
    {
        error = "Unicode font atlas exceeds the texture limit: " + name;
        return std::nullopt;
    }
    atlas.atlasWidth = width;
    atlas.atlasHeight = height;
    allocateAtlas(image, true, false);
    atlas.unicodeGlyphMetrics.reserve(glyphs.size());
    for (size_t index = 0; index < glyphs.size(); ++index)
    {
        const RenderedGlyph &glyph = glyphs[index];
        const FontGlyphPlacement &place = atlas.unicodeGlyphPlacements[index];
        atlas.unicodeGlyphIndices.emplace(glyph.point, int(index));
        atlas.unicodeGlyphMetrics.push_back(glyph.metrics);
        atlas.atlasCellWidth = std::max(atlas.atlasCellWidth, glyph.metrics.width);
        for (int y = 0; y < glyph.rows; ++y)
        {
            for (int x = 0; x < glyph.metrics.width; ++x)
            {
                const size_t offset = (size_t(place.y + atlas.atlasPadding + y) * size_t(width)
                    + size_t(place.x + atlas.atlasPadding + x)) * 4 + 3;
                const uint8_t value = glyph.coverage[size_t(y) * size_t(glyph.metrics.width) + size_t(x)];
                // As with the other outline faces, the renderer offsets the shadow; its mask is the glyph itself.
                atlas.mainAtlasPixels[offset] = value;
                if (!image.shadowPixels.empty())
                {
                    image.shadowPixels[offset] = value;
                }
            }
        }
    }
    const auto millisecondsBetween = [](const auto &begin, const auto &end)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(end - begin).count();
    };
    const long long renderMilliseconds = millisecondsBetween(atlasBuildBegin, atlasRenderDone);
    const long long packMilliseconds = millisecondsBetween(atlasRenderDone, atlasPackDone);
    std::cout << "Unicode font: " << name << " raster=" << rasterHeight << " glyphs=" << glyphs.size()
              << " missing=" << missing << " atlas=" << width << 'x' << height
              << " ms=" << millisecondsBetween(atlasBuildBegin, std::chrono::steady_clock::now())
              << " render_ms=" << renderMilliseconds
              << " pack_ms=" << packMilliseconds << '\n';
    return image;
}

// A CJK pack draws every face from one large TTF (lxgwwenkai.ttf is 25 MB, ~780 ms from the Switch's SD card) and
// each raster height opens it again; the bytes stay in memory while the cache holds them, so only the first face
// reads the file. Bounded, with an entry in use by another face kept until that face is done.
std::shared_ptr<const std::vector<uint8_t>> readFontBytes(
    const AssetFileSystem &assetFileSystem, const std::string &virtualPath)
{
    static std::mutex cacheMutex;
    static std::deque<std::pair<std::string, std::shared_ptr<const std::vector<uint8_t>>>> cache;
    constexpr size_t MaxCachedBytes = 64 * 1024 * 1024;

    const std::lock_guard lock(cacheMutex);
    for (const auto &entry : cache)
    {
        if (entry.first == virtualPath)
        {
            return entry.second;
        }
    }

    std::optional<std::vector<uint8_t>> bytes = assetFileSystem.readBinaryFile(virtualPath);
    if (!bytes || bytes->empty() || bytes->size() > 32 * 1024 * 1024)
    {
        return nullptr;
    }

    std::shared_ptr<const std::vector<uint8_t>> shared =
        std::make_shared<const std::vector<uint8_t>>(std::move(*bytes));
    size_t cachedBytes = shared->size();
    for (const auto &entry : cache)
    {
        cachedBytes += entry.second->size();
    }
    while (!cache.empty() && cachedBytes > MaxCachedBytes && cache.front().second.use_count() <= 1)
    {
        cachedBytes -= cache.front().second->size();
        cache.pop_front();
    }
    if (cachedBytes <= MaxCachedBytes)
    {
        cache.emplace_back(virtualPath, shared);
    }
    return shared;
}

#if defined(OPENYAMM_SWITCH)
// The rasterized atlas of an outline face is a pure function of the face, its character list and the raster height,
// and building one renders every glyph with FreeType and packs thousands of them: 0.6-1.0 s per size in the 234 log,
// about 6 s for the sizes a start opens. The console keeps the result on the card so the next start reads it back
// instead of rasterizing again. Only the alpha channel is stored: every outline atlas is white ink in the alpha
// channel (allocateAtlas), so a stored pixel is one byte (a 4096x2687 face is 11 MB on the card, not 44 MB), and a
// face whose pixels are not white ink is not stored.
constexpr uint32_t FontAtlasCacheMagic = 0x4F594641u; // "OYFA"
constexpr uint32_t FontAtlasCacheVersion = 1;
constexpr uint32_t FontAtlasCacheMaxBytes = 64u * 1024u * 1024u;

uint32_t fontAtlasChecksum(const uint8_t *pData, size_t size)
{
    uint32_t hash = 2166136261u;
    for (size_t index = 0; index < size; ++index)
    {
        hash ^= pData[index];
        hash *= 16777619u;
    }
    return hash;
}

uint32_t fontAtlasContentHash(const std::string &descriptorText, const std::string &characterList)
{
    uint32_t hash = 2166136261u;
    const auto add = [&hash](const std::string &text)
    {
        for (const char character : text)
        {
            hash ^= static_cast<uint8_t>(character);
            hash *= 16777619u;
        }
    };
    add(descriptorText);
    add(characterList);
    return hash;
}

std::filesystem::path fontAtlasCachePath(const std::string &name, int pixelHeight, uint32_t contentHash)
{
    char fileName[96];
    std::snprintf(fileName, sizeof(fileName), "%s_%d_%08x.bin", name.c_str(), pixelHeight,
        static_cast<unsigned>(contentHash));
    return std::filesystem::path("sdmc:/switch/openyamm/cache/fonts") / fileName;
}

template <typename Value>
void appendFontAtlasValue(std::vector<uint8_t> &out, const Value &value)
{
    const uint8_t *pBytes = reinterpret_cast<const uint8_t *>(&value);
    out.insert(out.end(), pBytes, pBytes + sizeof(Value));
}

struct FontAtlasCacheReader
{
    const uint8_t *pData = nullptr;
    size_t size = 0;
    size_t offset = 0;

    template <typename Value>
    bool read(Value &value)
    {
        if (size - offset < sizeof(Value))
        {
            return false;
        }
        std::memcpy(&value, pData + offset, sizeof(Value));
        offset += sizeof(Value);
        return true;
    }

    // Stored as one alpha byte per pixel; the runtime form is four bytes with white ink (allocateAtlas).
    bool readAlphaPixels(size_t pixelCount, std::vector<uint8_t> &destination)
    {
        if (pixelCount > (size - offset))
        {
            return false;
        }
        const uint8_t *pAlpha = pData + offset;
        offset += pixelCount;
        destination.resize(pixelCount * 4);
        for (size_t index = 0; index < pixelCount; ++index)
        {
            uint8_t *pPixel = destination.data() + index * 4;
            pPixel[0] = 255;
            pPixel[1] = 255;
            pPixel[2] = 255;
            pPixel[3] = pAlpha[index];
        }
        return true;
    }
};

bool fontAtlasIsWhiteInk(const std::vector<uint8_t> &pixels)
{
    for (size_t index = 0; index + 3 < pixels.size(); index += 4)
    {
        if (pixels[index + 3] != 0
            && (pixels[index] != 255 || pixels[index + 1] != 255 || pixels[index + 2] != 255))
        {
            return false;
        }
    }
    return true;
}

void appendFontAtlasMetrics(std::vector<uint8_t> &out, const FontGlyphMetrics &metrics)
{
    appendFontAtlasValue(out, static_cast<int32_t>(metrics.leftSpacing));
    appendFontAtlasValue(out, static_cast<int32_t>(metrics.width));
    appendFontAtlasValue(out, static_cast<int32_t>(metrics.rightSpacing));
    appendFontAtlasValue(out, metrics.outlineAdvance);
}

bool serializeFontAtlasImage(const FontAtlasImage &image, std::vector<uint8_t> &out)
{
    const FontAtlas &atlas = image.atlas;
    const size_t pixelCount = size_t(atlas.atlasWidth) * size_t(atlas.atlasHeight);
    if (atlas.atlasWidth <= 0 || atlas.atlasHeight <= 0 || atlas.mainAtlasPixels.size() != pixelCount * 4
        || (!image.shadowPixels.empty() && image.shadowPixels.size() != pixelCount * 4)
        || !fontAtlasIsWhiteInk(atlas.mainAtlasPixels) || !fontAtlasIsWhiteInk(image.shadowPixels))
    {
        return false;
    }
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.firstChar));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.lastChar));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.fontHeight));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.atlasCellWidth));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.atlasWidth));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.atlasHeight));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.atlasScale));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.atlasPadding));
    appendFontAtlasValue(out, static_cast<uint8_t>(atlas.unicode ? 1 : 0));
    appendFontAtlasValue(out, static_cast<int32_t>(atlas.rasterHeight));
    appendFontAtlasValue(out, atlas.layoutScale);
    for (const FontGlyphMetrics &metrics : atlas.glyphMetrics)
    {
        appendFontAtlasMetrics(out, metrics);
    }
    std::vector<std::pair<uint16_t, float>> kerning(atlas.kerningPairs.begin(), atlas.kerningPairs.end());
    std::sort(kerning.begin(), kerning.end());
    appendFontAtlasValue(out, static_cast<uint32_t>(kerning.size()));
    for (const auto &[left, value] : kerning)
    {
        appendFontAtlasValue(out, left);
        appendFontAtlasValue(out, value);
    }
    std::vector<std::pair<uint32_t, int32_t>> glyphIndices;
    glyphIndices.reserve(atlas.unicodeGlyphIndices.size());
    for (const auto &[point, index] : atlas.unicodeGlyphIndices)
    {
        glyphIndices.emplace_back(point, index);
    }
    std::sort(glyphIndices.begin(), glyphIndices.end());
    appendFontAtlasValue(out, static_cast<uint32_t>(glyphIndices.size()));
    for (const auto &[point, index] : glyphIndices)
    {
        appendFontAtlasValue(out, point);
        appendFontAtlasValue(out, index);
    }
    appendFontAtlasValue(out, static_cast<uint32_t>(atlas.unicodeGlyphMetrics.size()));
    for (const FontGlyphMetrics &metrics : atlas.unicodeGlyphMetrics)
    {
        appendFontAtlasMetrics(out, metrics);
    }
    appendFontAtlasValue(out, static_cast<uint32_t>(atlas.unicodeGlyphPlacements.size()));
    for (const FontGlyphPlacement &placement : atlas.unicodeGlyphPlacements)
    {
        appendFontAtlasValue(out, static_cast<int32_t>(placement.x));
        appendFontAtlasValue(out, static_cast<int32_t>(placement.y));
        appendFontAtlasValue(out, static_cast<int32_t>(placement.width));
        appendFontAtlasValue(out, static_cast<int32_t>(placement.height));
        appendFontAtlasValue(out, static_cast<int32_t>(placement.top));
    }
    appendFontAtlasValue(out, static_cast<uint8_t>(image.shadowPixels.empty() ? 0 : 1));
    out.reserve(out.size() + pixelCount * (image.shadowPixels.empty() ? 1 : 2));
    for (size_t index = 0; index < pixelCount; ++index)
    {
        out.push_back(atlas.mainAtlasPixels[index * 4 + 3]);
    }
    if (!image.shadowPixels.empty())
    {
        for (size_t index = 0; index < pixelCount; ++index)
        {
            out.push_back(image.shadowPixels[index * 4 + 3]);
        }
    }
    return true;
}

bool deserializeFontAtlasImage(const uint8_t *pData, size_t size, FontAtlasImage &image)
{
    FontAtlasCacheReader reader{pData, size, 0};
    FontAtlas &atlas = image.atlas;
    int32_t firstChar = 0, lastChar = 0, fontHeight = 0, atlasCellWidth = 0, atlasWidth = 0, atlasHeight = 0;
    int32_t atlasScale = 0, atlasPadding = 0, rasterHeight = 0;
    uint8_t unicode = 0;
    float layoutScale = 1.0f;
    if (!reader.read(firstChar) || !reader.read(lastChar) || !reader.read(fontHeight)
        || !reader.read(atlasCellWidth) || !reader.read(atlasWidth) || !reader.read(atlasHeight)
        || !reader.read(atlasScale) || !reader.read(atlasPadding) || !reader.read(unicode)
        || !reader.read(rasterHeight) || !reader.read(layoutScale))
    {
        return false;
    }
    if (atlasWidth <= 0 || atlasHeight <= 0 || atlasWidth > 8192 || atlasHeight > 8192 || atlasScale < 1
        || atlasScale > 4 || atlasPadding < 0 || fontHeight < 8 || fontHeight > 512 || firstChar < 0
        || lastChar > 255 || firstChar > lastChar || unicode > 1 || rasterHeight < 0 || rasterHeight > 512)
    {
        return false;
    }
    atlas.firstChar = firstChar;
    atlas.lastChar = lastChar;
    atlas.fontHeight = fontHeight;
    atlas.atlasCellWidth = atlasCellWidth;
    atlas.atlasWidth = atlasWidth;
    atlas.atlasHeight = atlasHeight;
    atlas.atlasScale = atlasScale;
    atlas.atlasPadding = atlasPadding;
    atlas.unicode = unicode != 0;
    atlas.rasterHeight = rasterHeight;
    atlas.layoutScale = layoutScale;
    for (FontGlyphMetrics &metrics : atlas.glyphMetrics)
    {
        int32_t leftSpacing = 0, width = 0, rightSpacing = 0;
        float outlineAdvance = 0.0f;
        if (!reader.read(leftSpacing) || !reader.read(width) || !reader.read(rightSpacing)
            || !reader.read(outlineAdvance))
        {
            return false;
        }
        metrics = {leftSpacing, width, rightSpacing, outlineAdvance};
    }
    uint32_t kerningCount = 0;
    if (!reader.read(kerningCount) || kerningCount > 65536)
    {
        return false;
    }
    atlas.kerningPairs.clear();
    atlas.kerningPairs.reserve(kerningCount);
    for (uint32_t index = 0; index < kerningCount; ++index)
    {
        uint16_t key = 0;
        float value = 0.0f;
        if (!reader.read(key) || !reader.read(value))
        {
            return false;
        }
        atlas.kerningPairs[key] = value;
    }
    uint32_t glyphIndexCount = 0;
    if (!reader.read(glyphIndexCount) || glyphIndexCount > 65536)
    {
        return false;
    }
    atlas.unicodeGlyphIndices.clear();
    atlas.unicodeGlyphIndices.reserve(glyphIndexCount);
    for (uint32_t index = 0; index < glyphIndexCount; ++index)
    {
        uint32_t point = 0;
        int32_t glyph = 0;
        if (!reader.read(point) || !reader.read(glyph))
        {
            return false;
        }
        atlas.unicodeGlyphIndices[point] = glyph;
    }
    uint32_t glyphMetricsCount = 0;
    if (!reader.read(glyphMetricsCount) || glyphMetricsCount > 65536)
    {
        return false;
    }
    atlas.unicodeGlyphMetrics.resize(glyphMetricsCount);
    for (FontGlyphMetrics &metrics : atlas.unicodeGlyphMetrics)
    {
        int32_t leftSpacing = 0, width = 0, rightSpacing = 0;
        float outlineAdvance = 0.0f;
        if (!reader.read(leftSpacing) || !reader.read(width) || !reader.read(rightSpacing)
            || !reader.read(outlineAdvance))
        {
            return false;
        }
        metrics = {leftSpacing, width, rightSpacing, outlineAdvance};
    }
    uint32_t glyphPlacementsCount = 0;
    if (!reader.read(glyphPlacementsCount) || glyphPlacementsCount > 65536)
    {
        return false;
    }
    atlas.unicodeGlyphPlacements.resize(glyphPlacementsCount);
    for (FontGlyphPlacement &placement : atlas.unicodeGlyphPlacements)
    {
        int32_t x = 0, y = 0, width = 0, height = 0, top = 0;
        if (!reader.read(x) || !reader.read(y) || !reader.read(width) || !reader.read(height) || !reader.read(top))
        {
            return false;
        }
        placement = {x, y, width, height, top};
    }
    if (atlas.unicodeGlyphMetrics.size() != atlas.unicodeGlyphIndices.size()
        || atlas.unicodeGlyphPlacements.size() != atlas.unicodeGlyphIndices.size())
    {
        return false;
    }
    uint8_t hasShadow = 0;
    if (!reader.read(hasShadow) || hasShadow > 1)
    {
        return false;
    }
    const size_t pixelCount = size_t(atlasWidth) * size_t(atlasHeight);
    if (!reader.readAlphaPixels(pixelCount, atlas.mainAtlasPixels)
        || (hasShadow != 0 && !reader.readAlphaPixels(pixelCount, image.shadowPixels)))
    {
        return false;
    }
    // Anything after the pixels is not ours: a partial or foreign file is not trusted.
    return reader.offset == size;
}

// Reads the stored atlas for this face and size; false means no usable entry (missing, other format, another
// character list, damaged write) and the caller rasterizes.
bool readFontAtlasCache(const std::filesystem::path &path, FontAtlasImage &image)
{
    static std::mutex cacheMutex;
    const std::lock_guard lock(cacheMutex);
    std::error_code error;
    if (!std::filesystem::exists(path, error))
    {
        return false;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        return false;
    }
    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t payloadSize;
        uint32_t checksum;
    };
    Header header = {};
    stream.read(reinterpret_cast<char *>(&header), sizeof(header));
    if (!stream || header.magic != FontAtlasCacheMagic || header.version != FontAtlasCacheVersion
        || header.payloadSize == 0 || header.payloadSize > FontAtlasCacheMaxBytes)
    {
        return false;
    }
    std::vector<uint8_t> payload(header.payloadSize);
    stream.read(reinterpret_cast<char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
    if (!stream || static_cast<size_t>(stream.gcount()) != payload.size()
        || fontAtlasChecksum(payload.data(), payload.size()) != header.checksum)
    {
        return false;
    }
    return deserializeFontAtlasImage(payload.data(), payload.size(), image);
}

// Stores the rasterized atlas for the next start. Failure is silent: the atlas is already built, the next start
// will build it again.
void writeFontAtlasCache(const std::filesystem::path &path, const FontAtlasImage &image)
{
    std::vector<uint8_t> payload;
    if (!serializeFontAtlasImage(image, payload) || payload.size() > FontAtlasCacheMaxBytes)
    {
        return;
    }
    static std::mutex cacheMutex;
    const std::lock_guard lock(cacheMutex);
    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t payloadSize;
        uint32_t checksum;
    };
    const Header header{FontAtlasCacheMagic, FontAtlasCacheVersion, static_cast<uint32_t>(payload.size()),
        fontAtlasChecksum(payload.data(), payload.size())};
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::filesystem::path tempPath = path;
    tempPath += ".tmp";
    {
        std::ofstream stream(tempPath, std::ios::binary | std::ios::trunc);
        if (!stream)
        {
            return;
        }
        stream.write(reinterpret_cast<const char *>(&header), sizeof(header));
        stream.write(reinterpret_cast<const char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
        stream.flush();
        if (!stream)
        {
            stream.close();
            std::filesystem::remove(tempPath, error);
            return;
        }
    }
    std::filesystem::rename(tempPath, path, error);
    if (error)
    {
        // FAT rename over an existing file can fail; replace it instead.
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
        error.clear();
        std::filesystem::rename(tempPath, path, error);
        if (error)
        {
            std::filesystem::remove(tempPath, error);
        }
    }
}
#endif
}

int unicodeRasterHeight(int pixelHeight, int logicalHeight, int maxRasterHeight)
{
    const int displayHeight = pixelHeight > 0 ? pixelHeight : std::min(3 * logicalHeight, 48);
    int rasterHeight = 128;
    for (const int height : {16, 24, 32, 48, 64, 96})
    {
        if (displayHeight <= height)
        {
            rasterHeight = height;
            break;
        }
    }
    return maxRasterHeight > 0 ? std::min(rasterHeight, maxRasterHeight) : rasterHeight;
}

std::optional<FontAtlasImage> loadTrueTypeFontAtlas(const AssetFileSystem &assetFileSystem, const std::string &fontName,
                                                    std::string &error, int pixelHeight)
{
    error.clear();
    const std::string name = normalizedFontName(fontName);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
    {
        error = "Invalid outline font name";
        return std::nullopt;
    }
    const std::optional<std::string> descriptorText = assetFileSystem.readTextFile("fonts/truetype/" + name + ".yml");
    FontAtlasImage image;
    FontAtlas &atlas = image.atlas;
    std::string file;
    int baseline = 0;
    std::optional<int> weight;
    // Thickens every glyph by this share of the raster height (a thin face drawn small), right and down from its
    // rendered coverage, which keeps small contours such as the dot of an i; its advances grow with it.
    float embolden = 0.0f;
    bool unicode = false;
    std::string characterListFile;
    int maxRasterHeight = 0;
    // A Unicode face's glyphs drawn at this share of the raster height, the line and baseline unchanged: a CJK face
    // whose characters stand taller than the Latin ones it replaces (zh-cn 0.78, issue #31).
    float glyphScale = 1.0f;
    try
    {
        const YAML::Node descriptor = YAML::Load(descriptorText.value_or(""));
        maxRasterHeight = descriptor["max_raster_height"].as<int>(0);
        glyphScale = descriptor["glyph_scale"].as<float>(1.0f);
        embolden = descriptor["embolden"].as<float>(0.0f);
        // Read where the faces are made (the HUD font cache): tintable draws no shadow.
        const std::string presentation = descriptor["presentation"].as<std::string>("tintable-with-shadow");
        file = descriptor["file"].as<std::string>();
        unicode = descriptor["encoding"].as<std::string>() == "utf-8";
        characterListFile = unicode ? descriptor["characters_file"].as<std::string>("") : "";
        atlas.fontHeight = descriptor["logical_height"].as<int>();
        baseline = descriptor["baseline"].as<int>();
        if (descriptor["weight"])
        {
            weight = descriptor["weight"].as<int>();
        }
        if (descriptor["metrics"].as<std::string>() != "freetype" ||
            (!unicode && descriptor["encoding"].as<std::string>() != "windows-1252") || file.empty() ||
            (unicode && (characterListFile.empty() || characterListFile.find_first_of("/\\") != std::string::npos)) ||
            file.find_first_of("/\\") != std::string::npos || atlas.fontHeight < 8 || atlas.fontHeight > 64 ||
            baseline < 0 || baseline > atlas.fontHeight || (weight && (*weight < 1 || *weight > 1000)) ||
            embolden < 0.0f || embolden > 0.1f || (unicode && embolden > 0.0f) || maxRasterHeight < 0 ||
            glyphScale < 0.5f || glyphScale > 1.0f || (!unicode && glyphScale != 1.0f) ||
            (maxRasterHeight > 0 && (!unicode || maxRasterHeight < 16)) ||
            (presentation != "tintable-with-shadow" && presentation != "tintable"))
        {
            error = "Invalid independent outline font descriptor: " + name;
            return std::nullopt;
        }
    }
    catch (const YAML::Exception &exception)
    {
        error = "Invalid outline descriptor: " + name + ": " + exception.what();
        return std::nullopt;
    }
    if (pixelHeight < 0 || pixelHeight > 512)
    {
        error = "Invalid outline font pixel height";
        return std::nullopt;
    }
    const int logicalHeight = atlas.fontHeight;
    atlas.fontHeight = pixelHeight > 0 ? pixelHeight : logicalHeight;
    const int rasterHeight =
        unicode ? unicodeRasterHeight(pixelHeight, logicalHeight, maxRasterHeight) : atlas.fontHeight;
    baseline = int(std::lround(float(baseline) * rasterHeight / logicalHeight));
    // The padding rides the raster height, not the requested display height: a logical request (32 px face drawn at
    // 48) and a display-pixel request (48) rasterize the same glyphs at the same size, and the atlas they share must
    // lay them out identically. For the bitmap faces the two are the same number.
    atlas.atlasPadding = int(std::ceil(8.0f * rasterHeight / logicalHeight)) + 1;
    const std::shared_ptr<const std::vector<uint8_t>> bytes =
        readFontBytes(assetFileSystem, "fonts/truetype/" + file);
    FreeTypeFace font;
    atlas.atlasScale = 1;
    atlas.firstChar = 32;
    atlas.lastChar = 255;
    if (!bytes || bytes->empty() || bytes->size() > 32 * 1024 * 1024 || FT_Init_FreeType(&font.library) != 0 ||
        FT_New_Memory_Face(font.library, bytes->data(), FT_Long(bytes->size()), 0, &font.face) != 0 ||
        !FT_IS_SCALABLE(font.face) || FT_Select_Charmap(font.face, FT_ENCODING_UNICODE) != 0 ||
        FT_Set_Pixel_Sizes(font.face, 0,
            FT_UInt(std::max(1, int(std::lround(float(rasterHeight * atlas.atlasScale) * glyphScale))))) != 0)
    {
        error = "Unable to open outline font: " + file;
        return std::nullopt;
    }
    if (weight)
    {
        FT_MM_Var *pVariations = nullptr;
        if (FT_Get_MM_Var(font.face, &pVariations) != 0)
        {
            error = "Font has no variable weight axis: " + file;
            return std::nullopt;
        }
        std::vector<FT_Fixed> coordinates(pVariations->num_axis);
        const FT_Fixed requestedWeight = FT_Fixed(*weight) * 65536;
        bool validWeight = false;
        for (size_t axisIndex = 0; axisIndex < coordinates.size(); ++axisIndex)
        {
            const FT_Var_Axis &axis = pVariations->axis[axisIndex];
            coordinates[axisIndex] = axis.def;
            if (axis.tag == FT_MAKE_TAG('w', 'g', 'h', 't'))
            {
                validWeight = requestedWeight >= axis.minimum && requestedWeight <= axis.maximum;
                coordinates[axisIndex] = requestedWeight;
            }
        }
        FT_Done_MM_Var(font.library, pVariations);
        if (!validWeight
            || FT_Set_Var_Design_Coordinates(font.face, coordinates.size(), coordinates.data()) != 0)
        {
            error = "Invalid variable font weight: " + file;
            return std::nullopt;
        }
    }
    if (unicode)
    {
        const std::optional<std::string> characterList =
            assetFileSystem.readTextFile("fonts/truetype/" + characterListFile);
        if (!characterList)
        {
            error = "Missing character list of Unicode font: " + characterListFile;
            return std::nullopt;
        }
#if defined(OPENYAMM_SWITCH)
        const std::filesystem::path cachePath = fontAtlasCachePath(
            name, pixelHeight, fontAtlasContentHash(descriptorText.value_or(""), *characterList));
        FontAtlasImage cached;
        const auto cacheReadBegin = std::chrono::steady_clock::now();
        if (readFontAtlasCache(cachePath, cached))
        {
            const auto readMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - cacheReadBegin).count();
            std::cout << "[font-cache] " << name << " raster=" << cached.atlas.rasterHeight << " pixel_height="
                      << pixelHeight << " hit atlas=" << cached.atlas.atlasWidth << 'x' << cached.atlas.atlasHeight
                      << " read_ms=" << readMs << '\n';
            return cached;
        }
        std::optional<FontAtlasImage> built =
            buildUnicodeAtlas(font.face, *characterList, name, atlas.fontHeight, rasterHeight, baseline, error);
        if (!built)
        {
            return std::nullopt;
        }
        const auto cacheStoreBegin = std::chrono::steady_clock::now();
        writeFontAtlasCache(cachePath, *built);
        const auto storeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - cacheStoreBegin).count();
        std::cout << "[font-cache] " << name << " raster=" << built->atlas.rasterHeight << " pixel_height="
                  << pixelHeight << " miss atlas=" << built->atlas.atlasWidth << 'x' << built->atlas.atlasHeight
                  << " store_ms=" << storeMs << '\n';
        return built;
#else
        return buildUnicodeAtlas(font.face, *characterList, name, atlas.fontHeight, rasterHeight, baseline, error);
#endif
    }
    // The thickening in raster pixels, at most one: a glyph grows by one pixel each way when it is on.
    const float emboldenPixels = std::min(1.0f, embolden * float(rasterHeight * atlas.atlasScale));
    const int emboldenGrowth = emboldenPixels > 0.0f ? 1 : 0;
    for (int character = atlas.firstChar; character <= atlas.lastChar; ++character)
    {
        const uint32_t point = cp1252CodePoint(character);
        if (point == 0)
        {
            continue;
        }
        if (FT_Load_Char(font.face, point, FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP) != 0)
        {
            error = "Unable to measure outline glyph: " + std::to_string(point);
            return std::nullopt;
        }
        const FT_GlyphSlot pGlyph = font.face->glyph;
        const float divisor = 64.0f * atlas.atlasScale;
        FontGlyphMetrics &metrics = atlas.glyphMetrics[character];
        metrics.leftSpacing = int(std::floor(pGlyph->metrics.horiBearingX / divisor));
        metrics.width =
            int(std::ceil((pGlyph->metrics.horiBearingX + pGlyph->metrics.width) / divisor)) - metrics.leftSpacing;
        const bool inked = pGlyph->metrics.width > 0;
        metrics.width += inked ? emboldenGrowth : 0;
        metrics.rightSpacing = int(std::round(pGlyph->advance.x / divisor + emboldenPixels)) - metrics.leftSpacing
            - metrics.width;
        // Keep fractional horizontal spacing while light hinting fits glyphs to the
        // target pixel size.
        metrics.outlineAdvance = pGlyph->linearHoriAdvance / 65536.0f + emboldenPixels / float(atlas.atlasScale);
        atlas.atlasCellWidth = std::max(atlas.atlasCellWidth, metrics.width);
    }
    if (FT_HAS_KERNING(font.face))
    {
        for (int previous = atlas.firstChar; previous <= atlas.lastChar; ++previous)
        {
            for (int current = atlas.firstChar; current <= atlas.lastChar; ++current)
            {
                FT_Vector adjustment{};
                FT_Get_Kerning(font.face, FT_Get_Char_Index(font.face, cp1252CodePoint(previous)),
                               FT_Get_Char_Index(font.face, cp1252CodePoint(current)), FT_KERNING_UNFITTED,
                               &adjustment);
                if (adjustment.x != 0)
                {
                    atlas.kerningPairs[uint16_t(previous * 256 + current)] = adjustment.x / (64.0f * atlas.atlasScale);
                }
            }
        }
    }
    atlas.atlasWidth = (atlas.atlasCellWidth + 2 * atlas.atlasPadding) * 16 * atlas.atlasScale;
    atlas.atlasHeight = (atlas.fontHeight + 2 * atlas.atlasPadding) * 16 * atlas.atlasScale;
    if (atlas.atlasWidth > 8192 || atlas.atlasHeight > 8192)
    {
        error = "Outline atlas exceeds texture limit";
        return std::nullopt;
    }
    allocateAtlas(image, true);
    for (int character = atlas.firstChar; character <= atlas.lastChar; ++character)
    {
        const uint32_t point = cp1252CodePoint(character);
        if (point == 0)
        {
            continue;
        }
        if (FT_Load_Char(font.face, point, FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP) != 0 ||
            FT_Render_Glyph(font.face->glyph, FT_RENDER_MODE_NORMAL) != 0)
        {
            error = "Unable to render outline glyph";
            return std::nullopt;
        }
        const FT_GlyphSlot pGlyph = font.face->glyph;
        const FT_Bitmap &raster = pGlyph->bitmap;
        const int scale = atlas.atlasScale;
        const int originX =
            (atlas.atlasPadding - atlas.glyphMetrics[character].leftSpacing) * scale + pGlyph->bitmap_left;
        const int originY = (baseline + atlas.atlasPadding) * scale - pGlyph->bitmap_top;
        const int width = (atlas.atlasCellWidth + 2 * atlas.atlasPadding) * scale;
        const int height = (atlas.fontHeight + 2 * atlas.atlasPadding) * scale;
        if (raster.width != 0 && raster.rows != 0 &&
            (raster.pixel_mode != FT_PIXEL_MODE_GRAY || originX < 0 || originY < 0 ||
             originX + int(raster.width) + emboldenGrowth + scale > width ||
             originY + int(raster.rows) + emboldenGrowth + scale > height))
        {
            error = "Outline glyph exceeds cell: " + std::to_string(point);
            return std::nullopt;
        }
        const int cellX = (character % 16) * width;
        const int cellY = (character / 16) * height;
        // The coverage, thickened right then down by emboldenPixels (a share of the neighbour's ink added).
        const int coverageWidth = raster.width != 0 ? int(raster.width) + emboldenGrowth : 0;
        const int coverageHeight = raster.rows != 0 ? int(raster.rows) + emboldenGrowth : 0;
        std::vector<float> coverage(size_t(coverageWidth) * size_t(coverageHeight), 0.0f);
        for (unsigned int y = 0; y < raster.rows; ++y)
        {
            const uint8_t *pRow =
                raster.buffer + (raster.pitch >= 0 ? y : raster.rows - 1 - y) * size_t(std::abs(raster.pitch));
            for (unsigned int x = 0; x < raster.width; ++x)
            {
                coverage[size_t(y) * coverageWidth + x] = float(pRow[x]);
            }
        }
        if (emboldenGrowth > 0 && !coverage.empty())
        {
            for (int y = 0; y < coverageHeight; ++y)
            {
                for (int x = coverageWidth - 1; x > 0; --x)
                {
                    float &value = coverage[size_t(y) * coverageWidth + x];
                    value = std::min(255.0f, value + emboldenPixels * coverage[size_t(y) * coverageWidth + x - 1]);
                }
            }
            for (int y = coverageHeight - 1; y > 0; --y)
            {
                for (int x = 0; x < coverageWidth; ++x)
                {
                    float &value = coverage[size_t(y) * coverageWidth + x];
                    value = std::min(255.0f, value + emboldenPixels * coverage[size_t(y - 1) * coverageWidth + x]);
                }
            }
        }
        for (int y = 0; y < coverageHeight; ++y)
        {
            for (int x = 0; x < coverageWidth; ++x)
            {
                const uint8_t value = uint8_t(std::lround(coverage[size_t(y) * coverageWidth + x]));
                const size_t offset = (size_t(cellY + originY + y) * atlas.atlasWidth + cellX + originX + x) * 4;
                atlas.mainAtlasPixels[offset + 3] = value;
                // The renderer positions this mask one display pixel away; do not bake
                // a second offset into it.
                image.shadowPixels[offset + 3] = value;
            }
        }
    }
#if defined(OPENYAMM_SWITCH)
    {
        const std::filesystem::path cachePath =
            fontAtlasCachePath(name, pixelHeight, fontAtlasContentHash(descriptorText.value_or(""), ""));
        FontAtlasImage cached;
        const auto cacheReadBegin = std::chrono::steady_clock::now();
        if (readFontAtlasCache(cachePath, cached))
        {
            const auto readMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - cacheReadBegin).count();
            std::cout << "[font-cache] " << name << " raster=" << cached.atlas.rasterHeight << " pixel_height="
                      << pixelHeight << " hit atlas=" << cached.atlas.atlasWidth << 'x' << cached.atlas.atlasHeight
                      << " read_ms=" << readMs << '\n';
            return cached;
        }
        const auto cacheStoreBegin = std::chrono::steady_clock::now();
        writeFontAtlasCache(cachePath, image);
        const auto storeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - cacheStoreBegin).count();
        std::cout << "[font-cache] " << name << " raster=" << atlas.rasterHeight << " pixel_height=" << pixelHeight
                  << " miss atlas=" << atlas.atlasWidth << 'x' << atlas.atlasHeight
                  << " store_ms=" << storeMs << '\n';
    }
#endif
    return image;
}

std::optional<FontAtlasImage> loadFontAtlas(
    const AssetFileSystem &assetFileSystem,
    const std::vector<uint8_t> &bitmapBytes,
    const std::string &fontName,
    std::string &error)
{
    error.clear();
    const std::optional<BitmapFont> bitmap = parseBitmapFont(bitmapBytes);
    if (!bitmap)
    {
        error = "invalid legacy FNT";
        return std::nullopt;
    }

    FontAtlasImage image;
    FontAtlas &atlas = image.atlas;
    atlas.firstChar = bitmap->firstChar;
    atlas.lastChar = bitmap->lastChar;
    atlas.fontHeight = bitmap->fontHeight;
    atlas.glyphMetrics = bitmap->glyphMetrics;
    atlas.atlasCellWidth = 1;
    for (int character = atlas.firstChar; character <= atlas.lastChar; ++character)
    {
        atlas.atlasCellWidth = std::max(atlas.atlasCellWidth, atlas.glyphMetrics[character].width);
    }
    atlas.atlasScale = 4;
    // Includes reconstructed italic overhangs (notably Z-caron) and the one-pixel shadow.
    atlas.atlasPadding = 5;
    atlas.atlasWidth = (atlas.atlasCellWidth + 2 * atlas.atlasPadding) * 16 * atlas.atlasScale;
    atlas.atlasHeight = (atlas.fontHeight + 2 * atlas.atlasPadding) * 16 * atlas.atlasScale;
    if (atlas.atlasWidth > 8192 || atlas.atlasHeight > 8192)
    {
        error = "font atlas exceeds 8192 pixels";
        return std::nullopt;
    }

    const std::string name = normalizedFontName(fontName);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
    {
        error = "invalid TTF replacement name";
        return std::nullopt;
    }
    const std::string descriptorPath = "fonts/truetype/" + name + ".yml";
    const std::optional<std::string> descriptorText = assetFileSystem.readTextFile(descriptorPath);
    if (!descriptorText)
    {
        error = "missing TTF descriptor: " + descriptorPath;
        return std::nullopt;
    }

    std::string fileName;
    int baseline = 0;
    bool blackInk = false;
    bool synthesizeShadow = true;
    try
    {
        const YAML::Node descriptor = YAML::Load(*descriptorText);
        fileName = descriptor["file"].as<std::string>();
        baseline = descriptor["baseline"].as<int>();
        const std::string presentation = descriptor["presentation"].as<std::string>("tintable-with-shadow");
        if (presentation != "tintable-with-shadow" && presentation != "black-ink" && presentation != "tintable")
        {
            error = "unsupported TTF presentation: " + descriptorPath;
            return std::nullopt;
        }
        blackInk = presentation == "black-ink";
        synthesizeShadow = presentation == "tintable-with-shadow";
        if (descriptor["logical_height"].as<int>() != atlas.fontHeight
            || descriptor["encoding"].as<std::string>() != "windows-1252"
            || baseline < 0 || baseline > atlas.fontHeight
            || fileName.empty() || fileName.find_first_of("/\\") != std::string::npos)
        {
            error = "TTF descriptor metrics, encoding or filename invalid: " + descriptorPath;
            return std::nullopt;
        }
    }
    catch (const YAML::Exception &exception)
    {
        error = "invalid TTF descriptor: " + descriptorPath + ": " + exception.what();
        return std::nullopt;
    }

    const std::string fontPath = "fonts/truetype/" + fileName;
    const std::shared_ptr<const std::vector<uint8_t>> bytes = readFontBytes(assetFileSystem, fontPath);
    if (!bytes || bytes->empty() || bytes->size() > 32 * 1024 * 1024)
    {
        error = "missing, empty or oversized TTF: " + fontPath;
        return std::nullopt;
    }
    FreeTypeFace font;
    if (FT_Init_FreeType(&font.library) != 0
        || FT_New_Memory_Face(font.library, bytes->data(), FT_Long(bytes->size()), 0, &font.face) != 0
        || !FT_IS_SCALABLE(font.face)
        || FT_Select_Charmap(font.face, FT_ENCODING_UNICODE) != 0
        || FT_Set_Pixel_Sizes(font.face, 0, atlas.fontHeight * atlas.atlasScale) != 0)
    {
        error = "FreeType could not open scalable Unicode font: " + fontPath;
        return std::nullopt;
    }

    allocateAtlas(image);
    for (int character = atlas.firstChar; character <= atlas.lastChar; ++character)
    {
        const uint32_t codePoint = cp1252CodePoint(character);
        // Reserved byte slots are legacy UI symbols, outside the replacement's printable encoding.
        if (codePoint == 0)
        {
            copyBitmapGlyph(*bitmap, character, image);
            continue;
        }
        const FT_UInt glyphIndex = FT_Get_Char_Index(font.face, codePoint);
        if (glyphIndex == 0
            || FT_Load_Glyph(font.face, glyphIndex, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0
            || FT_Render_Glyph(font.face->glyph, FT_RENDER_MODE_NORMAL) != 0)
        {
            error = "TTF missing or unable to rasterize CP1252 byte " + std::to_string(character) + ": " + fontPath;
            return std::nullopt;
        }
        const FT_GlyphSlot pGlyph = font.face->glyph;
        const FT_Bitmap &raster = pGlyph->bitmap;
        const int scale = atlas.atlasScale;
        const int width = (atlas.glyphMetrics[character].width + 2 * atlas.atlasPadding) * scale;
        const int height = (atlas.fontHeight + 2 * atlas.atlasPadding) * scale;
        const int originX = pGlyph->bitmap_left
            + (atlas.atlasPadding - atlas.glyphMetrics[character].leftSpacing) * scale;
        const int originY = (baseline + atlas.atlasPadding) * scale - pGlyph->bitmap_top;
        const int cellX = (character % 16) * (atlas.atlasCellWidth + 2 * atlas.atlasPadding) * scale;
        const int cellY = (character / 16) * (atlas.fontHeight + 2 * atlas.atlasPadding) * scale;
        if (raster.width != 0 && raster.rows != 0
            && (raster.pixel_mode != FT_PIXEL_MODE_GRAY || originX < 0 || originY < 0
                || originX + int(raster.width) > width || originY + int(raster.rows) > height))
        {
            error = "TTF glyph exceeds padded legacy cell at CP1252 byte "
                + std::to_string(character) + ": " + fontPath;
            return std::nullopt;
        }
        for (unsigned int y = 0; y < raster.rows; ++y)
        {
            const uint8_t *pRow = raster.buffer + (raster.pitch >= 0 ? y : raster.rows - 1 - y)
                * size_t(std::abs(raster.pitch));
            for (unsigned int x = 0; x < raster.width; ++x)
            {
                const size_t offset = (size_t(cellY + originY + y) * atlas.atlasWidth + cellX + originX + x) * 4;
                // Black-ink sources use the native black layer at the original coordinates.
                // Preserve caller offsets and avoid adding a second, shifted copy of the ink.
                if (blackInk)
                {
                    image.shadowPixels[offset + 3] = pRow[x];
                    continue;
                }
                atlas.mainAtlasPixels[offset + 3] = pRow[x];
                // Legacy HUD callers expect a shadow already shifted one logical pixel.
                if (synthesizeShadow && originX + int(x) + scale < width && originY + int(y) + scale < height)
                {
                    const size_t shadowOffset = offset + (size_t(scale) * atlas.atlasWidth + scale) * 4;
                    image.shadowPixels[shadowOffset + 3] = pRow[x];
                }
            }
        }
    }
    return image;
}

std::string utf8ToCp1252(const std::string &text)
{
    std::string result;
    result.reserve(text.size());

    for (size_t index = 0; index < text.size();)
    {
        const uint8_t lead = uint8_t(text[index]);
        const size_t length = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2 : (lead & 0xf0) == 0xe0 ? 3
            : (lead & 0xf8) == 0xf0 ? 4 : 0;

        if (length == 0 || index + length > text.size())
        {
            return text;
        }

        uint32_t point = length == 1 ? lead : lead & (0xff >> (length + 1));

        for (size_t offset = 1; offset < length; ++offset)
        {
            const uint8_t next = uint8_t(text[index + offset]);

            if ((next & 0xc0) != 0x80)
            {
                return text;
            }

            point = (point << 6) | (next & 0x3f);
        }

        index += length;
        char byte = '?';

        if (point < 0x80 || (point >= 0xa0 && point <= 0xff))
        {
            byte = char(point);
        }
        else
        {
            for (int character = 0x80; character < 0xa0; ++character)
            {
                if (cp1252CodePoint(character) == point)
                {
                    byte = char(character);
                    break;
                }
            }
        }

        result.push_back(byte);
    }

    return result;
}
}
