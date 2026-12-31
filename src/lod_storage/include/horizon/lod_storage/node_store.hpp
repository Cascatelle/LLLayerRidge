#pragma once

#include "horizon/lod_core/voxel_node.hpp"
#include "horizon/lod_core/types.hpp"
#include "horizon/lod_storage/cache_library.hpp"
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>

namespace horizon::lod_storage {

// One open handle per cache file. Reads and writes on this handle are thread safe.
class NodeStore {
    struct DecodedCache;
  public:
    using NodeKey = lod::v2::NodeKey;
    using VoxelNode = lod::v2::VoxelNode;
    explicit NodeStore(const std::filesystem::path& file);
    static std::shared_ptr<NodeStore> openShared(const std::filesystem::path& file);
    ~NodeStore();
    static std::optional<CacheIdentity> probeIdentity(const std::filesystem::path& file, std::uint64_t& world);
    NodeStore(const NodeStore&) = delete;
    NodeStore& operator=(const NodeStore&) = delete;
    // A missing or unreadable record produces no node; contains() tests physical key presence.
    [[nodiscard]] std::optional<VoxelNode> get(NodeKey key) const;

    // 自持压缩快照，查网格缓存时不占用读事务。单线程使用，节点指针由批次持有。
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
        std::unordered_map<NodeKey, Entry, lod::v2::NodeKeyHash> entries_;
        std::shared_ptr<std::atomic_uint64_t> decodes_;
    };
    [[nodiscard]] ReadBatch readBatch(std::span<const NodeKey> keys) const;
    // Same order as keys, with nullopt for a missing key. Reads only content stamps.
    [[nodiscard]] std::vector<std::optional<std::uint64_t>> readStamps(std::span<const NodeKey> keys) const;
    [[nodiscard]] std::optional<NodeKey> firstLeaf(int dimension, std::optional<std::uint64_t> world = {}) const;
    [[nodiscard]] bool contains(NodeKey key) const;
    [[nodiscard]] std::vector<NodeKey> existingKeys(std::span<const NodeKey> keys) const;
    [[nodiscard]] std::uint64_t count() const;
    struct DimensionSummary {
        std::uint64_t fileBytes{}, leaves{}, nodes{};
    };
    // Counts are scoped to the dimension; fileBytes is the shared world node database.
    [[nodiscard]] DimensionSummary summary(std::uint64_t world, int dimension) const;
    static DimensionSummary probeSummary(const std::filesystem::path& file, std::uint64_t world, int dimension);
    void rebuildCoarseLevels(std::uint64_t world, int dimension);
    void clearDimension(std::uint64_t world, int dimension);
    struct ReadStats {
        std::uint64_t pointReads{}, compressedBytes{};
        std::uint64_t batchReads{}, batchLookups{}, batchDecodes{};
        std::uint64_t summaryScans{}, generatedLookups{};
    };
    [[nodiscard]] ReadStats readStats() const noexcept;
    [[nodiscard]] std::optional<CacheIdentity> identity(std::uint64_t& payloadWorld) const;
    std::uint64_t identify(const CacheIdentity& identity, std::uint64_t defaultWorld);
    static bool probeBackupTo(const std::filesystem::path& file, const std::filesystem::path& newFile);
    void backupTo(const std::filesystem::path& newFile) const;
    [[nodiscard]] bool generated(std::uint64_t world, int dim, int chunkX, int chunkZ) const;
    [[nodiscard]] std::optional<bool> tryGenerated(std::uint64_t world, int dim, int chunkX, int chunkZ) const;
    // All leaves, affected ancestors and generated-column markers commit atomically.
    // Only sections with data participate. Returned keys can invalidate resident meshes.
    using BoundaryMasks = std::map<NodeKey,std::uint16_t>; // W/E/D/U/N/S, then four horizontal corners.
    void flush();
    [[nodiscard]] std::size_t deferredCoarseCount(std::uint64_t world, int dim) const;
    [[nodiscard]] bool hasDeferredCoarse(std::uint64_t world, int dim) const { return deferredCoarseCount(world, dim) != 0; }
    [[nodiscard]] std::vector<lod::TileKey> surveyedTiles(std::uint64_t world, int dim) const;
    void forgetSurveyedTiles(std::uint64_t world, int dim, std::span<const lod::TileKey> tiles);
    std::vector<NodeKey> flushDeferredCoarse(std::uint64_t world, int dim, BoundaryMasks* boundaries = nullptr);
    std::vector<NodeKey> ingest(std::uint64_t world, int dim, std::span<const lod::SubChunkSnapshot* const> sections,
                                std::span<const std::array<int, 2>> generatedColumns = {},
                                std::span<const std::uint64_t> sourceRevisions = {}, bool fromDisk = false,
                                BoundaryMasks* boundaries = nullptr, bool deferCoarse = false,
                                std::span<const lod::TileKey> surveyed = {},
                                std::vector<lod::TileKey>* committedSurveyed = nullptr);

  private:
    friend struct NodeStoreTestAccess;
    void withRemapLockForTest(const std::function<void()>& work) const;
    struct Impl;
    explicit NodeStore(std::shared_ptr<Impl> impl);
    template<class Operation> static auto probe(const std::filesystem::path& file, Operation operation);
    std::shared_ptr<Impl> impl_;
};

} // namespace horizon::lod_storage
