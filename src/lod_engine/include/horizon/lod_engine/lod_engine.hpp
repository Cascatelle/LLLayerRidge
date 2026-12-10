#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "horizon/lod_engine/lod_scheduler.hpp"

#include "horizon/lod_storage/cache_library.hpp"
#include <filesystem>
#include <future>
#include <atomic>
#include <memory>
#include <string_view>

namespace horizon::lod_engine {

struct WorldSessionConfig {
    std::int64_t worldEpoch{};
    std::uint64_t worldHash{};
    std::int32_t dimension{};
    std::filesystem::path dbPath;
    std::optional<std::filesystem::path> singleplayerWorldDir;
    unsigned lodRadiusChunks{128};
    bool enableSingleplayerPreImport{true};
    std::size_t maxActiveGpuTiles{1536};
    std::optional<lod::SectionRange> sectionRange;
    std::filesystem::path vanillaPackDir;
    std::function<void(std::string_view)> log{};
    std::filesystem::path clientDataDir;
    std::optional<lod_storage::CacheIdentity> cacheIdentity;
    bool transparentLeaves{true};
    std::shared_ptr<const lod::NativeBlockModels> nativeModels;

    using NodeOutput = std::function<bool(std::int64_t, lod::v2::NodeKey, const lod::v2::VoxelNode*,
                                          const lod::v2::NodeNeighbors&, const lod::ColorLut&)>;
    NodeOutput nodeOutput;

    using MeshOutput = std::function<bool(std::int64_t, lod::v2::NodeKey, const lod::v2::NodeQuadMesh*,
                                          std::span<const lod::v2::GpuQuadStyle>, const lod::ColorLut&)>;
    MeshOutput meshOutput;

    bool cacheCoarseMeshes{true};
    bool traceLodStreaming{};
    std::optional<std::array<std::int32_t, 5>> watchedLodNode;
    unsigned meshWorkers{2};
    bool enableSavedDemandImport{true};

    std::function<void(std::int64_t, std::int32_t, std::span<const std::pair<std::int32_t, std::int32_t>>)>
        savedColumnsWithoutRecords;

    std::function<void(std::int64_t)> dimensionCleared;
    bool prefetchCachedChildren{};

    std::function<std::vector<lod::v2::NodeKey>(std::int64_t)> nodeRequests;
    std::size_t nodeStreamBudgetBytes{256u << 20};

    using SharedMeshOutput = std::function<bool(std::int64_t, lod::v2::NodeKey,
        std::shared_ptr<const lod::v2::NodeQuadMesh>, std::span<const lod::v2::GpuQuadStyle>, const lod::ColorLut&)>;
    SharedMeshOutput sharedMeshOutput;
    bool hasMeshOutput() const noexcept { return bool(sharedMeshOutput) || bool(meshOutput); }
    bool deliverMesh(std::int64_t epoch, lod::v2::NodeKey key, std::shared_ptr<const lod::v2::NodeQuadMesh> mesh,
                     std::span<const lod::v2::GpuQuadStyle> styles, const lod::ColorLut& colors) const {
        if (sharedMeshOutput) return sharedMeshOutput(epoch, key, std::move(mesh), styles, colors);
        return meshOutput(epoch, key, mesh.get(), styles, colors);
    }

};

struct EngineStats {
    std::int64_t worldEpoch{};
    std::uint64_t storedTiles{}, importedTiles{}, droppedSnapshots{};
    std::size_t queuedSnapshots{}, activeTiles{}, loadedChunks{}, scannedSectors{};
    std::int64_t failedWorldEpoch{};
};

enum class CacheAction { RebuildCoarse, ClearDimension };
enum class CacheState { NoSession, Idle, Rebuilding, Clearing, Rebuilt, Cleared, Failed };
struct CacheStatus {
    CacheState state{CacheState::NoSession};
    std::uint64_t fileBytes{}, leaves{}, nodes{};
    bool busy() const noexcept { return state == CacheState::Rebuilding || state == CacheState::Clearing; }
    bool operator==(const CacheStatus&) const = default;
};

class LodEngine {
public:

    using TileOutputCallback = std::function<bool(std::int64_t, std::vector<lod::TileUpdate>)>;
    using ErrorCallback = std::function<void(std::string_view)>;

    using ImportThreadSetup = std::function<void()>;

    explicit LodEngine(TileOutputCallback output, ErrorCallback onError = {}, ImportThreadSetup importSetup = {});
    ~LodEngine();
    LodEngine(const LodEngine&) = delete;
    LodEngine& operator=(const LodEngine&) = delete;

    [[nodiscard]] bool openWorld(const WorldSessionConfig& config);
    [[nodiscard]] bool setNodeStreamBudget(std::int64_t epoch, std::size_t bytes);
    [[nodiscard]] bool setRadius(std::int64_t epoch, unsigned chunks);
    [[nodiscard]] bool updateCamera(Camera camera);
    [[nodiscard]] bool updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded);
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
                                      lod::SubChunkSnapshot&& snapshot);

    [[nodiscard]] bool requestCacheMaintenance(std::int64_t epoch, CacheAction action);
    [[nodiscard]] CacheStatus cacheStatus(std::int64_t epoch) const;
    void closeWorld() noexcept;
    std::filesystem::path currentCache() const;
    [[nodiscard]] std::int64_t cacheReopenEpoch() const noexcept;
    void refreshNearby(std::int64_t epoch, std::optional<unsigned> radius = {});
    void reuploadVisibleTiles(std::int64_t epoch);
    [[nodiscard]] bool wasGenerated(std::int64_t epoch, int dimension, ChunkCoord chunk) const;
    std::future<void> manageCache(std::filesystem::path target, bool reuse, std::function<void()> operation);

    [[nodiscard]] bool submitGeneratedColumn(std::int64_t epoch, int dimension, std::uint64_t revision,
                                             std::vector<lod::SubChunkSnapshot>& sections,
                                             std::shared_ptr<std::atomic_uint> committed, bool estimateSky = false,
                                             bool prepareRequestedColumn = false);

    [[nodiscard]] EngineStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::uint64_t hashWorldIdentity(std::string_view levelId, std::uint64_t seed) noexcept;

}
