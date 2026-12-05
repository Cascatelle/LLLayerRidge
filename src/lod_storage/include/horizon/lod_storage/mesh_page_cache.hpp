#pragma once

#include "horizon/lod_core/v2_quad_mesher.hpp"

#include <filesystem>
#include <memory>
#include <mutex>

namespace horizon::lod_storage {

struct MeshPageKey {
    lod::v2::NodeKey node;
    std::uint64_t contentRevision{}, haloRevision{}, fingerprint{};
};

struct MeshSource {
    lod::v2::NodeKey key;
    std::uint64_t stamp{};
};

struct MeshPage {
    lod::v2::NodeQuadMesh mesh;
    std::vector<lod::v2::GpuQuadStyle> styles;
    std::vector<MeshSource> waterSources{};
};

class MeshPageCache {
  public:
    explicit MeshPageCache(std::filesystem::path directory);

    [[nodiscard]] std::optional<MeshPage> get(const MeshPageKey& key) const noexcept;
    void invalidateDimension(std::uint64_t world, int dimension, bool coarseOnly);
    bool put(const MeshPageKey& key, const lod::v2::NodeQuadMesh& mesh,
             std::span<const lod::v2::GpuQuadStyle> styles, std::span<const MeshSource> sources = {}) const noexcept;

  private:
    struct Impl;
    [[nodiscard]] std::shared_ptr<Impl> open(bool create) const;

    std::filesystem::path directory_;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<Impl> impl_;
};

} // namespace horizon::lod_storage
