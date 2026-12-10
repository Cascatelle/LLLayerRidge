#pragma once

#include "horizon/lod_core/voxel_node.hpp"
#include "horizon/lod_storage/cache_library.hpp"
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>

namespace horizon::lod_storage {

class NodeStore {
    struct DecodedCache;
  public:
    using NodeKey = lod::v2::NodeKey;
    using VoxelNode = lod::v2::VoxelNode;
    explicit NodeStore(const std::filesystem::path& file);
    static std::shared_ptr<NodeStore> openShared(const std::filesystem::path& file);
    ~NodeStore();
    NodeStore(const NodeStore&) = delete;
    NodeStore& operator=(const NodeStore&) = delete;

    [[nodiscard]] std::optional<VoxelNode> get(NodeKey key) const;

    class ReadBatch {
      public:
        ReadBatch(ReadBatch&&) noexcept = default;
        ReadBatch& operator=(ReadBatch&&) noexcept = default;
        [[nodiscard]] std::optional<std::uint64_t> stamp(NodeKey key) const;
        [[nodiscard]] const VoxelNode* decode(NodeKey key);

      private:
        friend class NodeStore;
        struct Entry {
            std::optional<std::vector<std::uint8_t>> compressed;
            mutable std::optional<std::uint64_t> stamp;
            std::shared_ptr<const VoxelNode> node;
            bool corrupt{};
        };
        ReadBatch() = default;
        std::shared_ptr<DecodedCache> cache_;
        std::map<NodeKey, Entry> entries_;
        std::shared_ptr<std::atomic_uint64_t> decodes_;
    };
    [[nodiscard]] ReadBatch readBatch(std::span<const NodeKey> keys) const;
    [[nodiscard]] std::optional<NodeKey> firstLeaf(int dimension, std::optional<std::uint64_t> world = {}) const;
    [[nodiscard]] bool contains(NodeKey key) const;
    [[nodiscard]] std::uint64_t count() const;
    struct DimensionSummary {
        std::uint64_t fileBytes{}, leaves{}, nodes{};
    };

    [[nodiscard]] DimensionSummary summary(std::uint64_t world, int dimension) const;
    void rebuildCoarseLevels(std::uint64_t world, int dimension);
    void clearDimension(std::uint64_t world, int dimension);
    struct ReadStats {
        std::uint64_t pointReads{}, compressedBytes{};
        std::uint64_t batchReads{}, batchLookups{}, batchDecodes{};
    };
    [[nodiscard]] ReadStats readStats() const noexcept;
    [[nodiscard]] std::optional<CacheIdentity> identity(std::uint64_t& payloadWorld) const;
    std::uint64_t identify(const CacheIdentity& identity, std::uint64_t defaultWorld);
    void backupTo(const std::filesystem::path& newFile) const;
    [[nodiscard]] bool generated(std::uint64_t world, int dim, int chunkX, int chunkZ) const;

    using BoundaryMasks = std::map<NodeKey,std::uint16_t>;
    void flush();
    std::vector<NodeKey> ingest(std::uint64_t world, int dim, std::span<const lod::SubChunkSnapshot* const> sections,
                                std::span<const std::array<int, 2>> generatedColumns = {},
                                std::span<const std::uint64_t> sourceRevisions = {}, bool fromDisk = false, BoundaryMasks* boundaries = nullptr);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
