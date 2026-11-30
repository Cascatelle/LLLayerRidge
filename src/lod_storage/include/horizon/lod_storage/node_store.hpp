#pragma once

#include "horizon/lod_core/voxel_node.hpp"
#include "horizon/lod_storage/cache_library.hpp"
#include <filesystem>
#include <memory>

namespace horizon::lod_storage {

// One open handle per cache file. Reads and writes on this handle are thread safe.
class NodeStore {
  public:
    using NodeKey = lod::v2::NodeKey;
    using VoxelNode = lod::v2::VoxelNode;
    explicit NodeStore(const std::filesystem::path& file);
    static std::shared_ptr<NodeStore> openShared(const std::filesystem::path& file);
    ~NodeStore();
    NodeStore(const NodeStore&) = delete;
    NodeStore& operator=(const NodeStore&) = delete;
    [[nodiscard]] std::optional<VoxelNode> get(NodeKey key) const;
    [[nodiscard]] std::optional<NodeKey> firstLeaf(int dimension, std::optional<std::uint64_t> world = {}) const;
    [[nodiscard]] bool contains(NodeKey key) const;
    [[nodiscard]] std::uint64_t count() const;
    struct ReadStats {
        std::uint64_t pointReads{}, compressedBytes{};
    };
    [[nodiscard]] ReadStats readStats() const noexcept;
    [[nodiscard]] std::optional<CacheIdentity> identity(std::uint64_t& payloadWorld) const;
    std::uint64_t identify(const CacheIdentity& identity, std::uint64_t defaultWorld);
    void backupTo(const std::filesystem::path& newFile) const;
    [[nodiscard]] bool generated(std::uint64_t world, int dim, int chunkX, int chunkZ) const;
    // All leaves, affected ancestors and generated-column markers commit atomically.
    // Only sections with data participate. Returned keys can invalidate resident meshes.
    std::vector<NodeKey> ingest(std::uint64_t world, int dim, std::span<const lod::SubChunkSnapshot* const> sections,
                                std::span<const std::array<int, 2>> generatedColumns = {},
                                std::span<const std::uint64_t> sourceRevisions = {}, bool fromDisk = false);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::lod_storage
