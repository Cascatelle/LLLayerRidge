#pragma once

#include "horizon/lod_core/v2_quad_mesher.hpp"

#include <atomic>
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
    explicit MeshPageCache(std::filesystem::path directory, std::size_t initialMapBytes = 256u << 20);

    void flush() const;
    [[nodiscard]] std::optional<MeshPage> get(const MeshPageKey& key) const noexcept;
    void invalidateDimension(std::uint64_t world, int dimension, bool coarseOnly);
    struct Write {
        MeshPageKey key;
        const lod::v2::NodeQuadMesh& mesh;
        std::span<const lod::v2::GpuQuadStyle> styles;
        std::span<const MeshSource> sources;
    };
    bool putBatch(std::span<const Write> pages) const noexcept;
    bool put(const MeshPageKey& key, const lod::v2::NodeQuadMesh& mesh,
             std::span<const lod::v2::GpuQuadStyle> styles, std::span<const MeshSource> sources = {}) const noexcept;

  private:
    struct Impl;
    [[nodiscard]] std::shared_ptr<Impl> open(bool create) const;

    std::filesystem::path directory_;
    std::size_t initialMapBytes_;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<Impl> impl_;
    mutable std::atomic_bool hasImpl_{false};
    mutable std::atomic<std::uint64_t> missingEpoch_{0};
};

} // namespace horizon::lod_storage
