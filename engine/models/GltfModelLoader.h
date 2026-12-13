#pragma once

#include "engine/models/ModelAsset.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace OpenYAMM::Engine
{
class AssetFileSystem;

struct ModelLoadResult
{
    std::shared_ptr<const ModelAsset> asset;
    std::string error;
    std::vector<std::string> warnings;

    explicit operator bool() const
    {
        return asset != nullptr;
    }
};

// What gameplay reads of a glTF model without loading it, so it runs the same with models drawn or not: from the
// file's JSON alone (and 64 bytes of its BIN chunk), cheap enough to read once per monster kind.
struct GltfModelSummary
{
    // The length of each animation clip by clip name (the bounds glTF requires on every animation input accessor).
    std::unordered_map<std::string, float> clipDurations;
    // The lowest and highest point (+Y, model units) of its meshes in their bind pose: the bounds glTF requires on
    // every POSITION accessor, placed by their nodes or, for a skinned mesh, by its first joint's inverse bind matrix.
    // Empty without a bounded mesh.
    std::optional<std::array<float, 2>> bindPoseHeightRange;
};

// Empty when the file cannot be read or parsed.
std::optional<GltfModelSummary> readGltfModelSummary(
    const AssetFileSystem &assetFileSystem, const std::string &virtualPath);

class GltfModelLoader
{
public:
    ModelLoadResult load(const AssetFileSystem &assetFileSystem, const std::string &virtualPath) const;
    // A self-contained GLB on disk outside the mounted packages (every buffer and image embedded): debug and
    // prototype models only, such as the first-person view model's ([debug] view_model_path).
    ModelLoadResult loadStandaloneFile(const std::filesystem::path &path) const;

private:
    ModelLoadResult loadBytes(const std::vector<uint8_t> &sourceBytes, const std::string &virtualPath,
        const AssetFileSystem *pAssetFileSystem) const;
};

class ModelAssetCache
{
public:
    ModelLoadResult load(const AssetFileSystem &assetFileSystem, const std::string &virtualPath);
    void clear();
    size_t size() const;
    // Drops the entries whose asset is already gone. Returns how many went. load() drops a dead entry it is asked
    // for anyway, so this only keeps the lookup table from growing with paths nobody asks for again.
    size_t pruneExpired();

private:
    GltfModelLoader m_loader;
    // Weak, not shared: the cache remembers what it has parsed, it does not keep it alive. A model is owned by the
    // instances drawing it and by ModelRenderer's upload table; when those let go, the asset and its heap bytes go
    // with them, and the next load() parses the file again. Holding shared_ptr here made the cache the one holder
    // that never let go, which is why ModelRenderer::pruneUnusedAssets (use_count() == 1) never matched a single
    // asset: on a PC that costs nothing, under a fixed 3189 MB applet budget it is the leak.
    std::unordered_map<std::string, std::weak_ptr<const ModelAsset>> m_assets;
};
}
