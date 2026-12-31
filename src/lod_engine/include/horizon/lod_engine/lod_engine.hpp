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

/**
 * @brief Immutable description of one world session.
 * @details The engine copies this value when a session starts, so later caller changes have no effect until the
 * next open.
 */
struct WorldSessionConfig {
    std::int64_t worldEpoch{};               ///< Monotonic id; every callback carries it back.
    std::uint64_t worldHash{};               ///< Cache namespace identity.
    std::int32_t dimension{};
    std::filesystem::path dbPath;
    std::optional<std::filesystem::path> singleplayerWorldDir; ///< Enables saved-data reads when set.
    unsigned lodRadiusChunks{128};
    bool enableSingleplayerPreImport{true};
    std::size_t maxActiveGpuTiles{1536};
    std::optional<lod::SectionRange> sectionRange; ///< Vertical bounds in sections; absent means infer from camera.
    std::filesystem::path vanillaPackDir;
    std::function<void(std::string_view)> log{};
    std::filesystem::path clientDataDir;
    std::optional<lod_storage::CacheIdentity> cacheIdentity;
    bool transparentLeaves{true};
    std::shared_ptr<const lod::NativeBlockModels> nativeModels;
    // Optional visuals resolved from Tessera (API 4); empty when Tessera is absent.
    std::shared_ptr<const lod::TesseraVisuals> tesseraVisuals;
    std::uint64_t tesseraRevision{};

    /**
     * @brief Delivers a meshed node on a worker thread.
     * @details A null node retires the key. Returning false applies backpressure and the delivery is retried.
     */
    using NodeOutput = std::function<bool(std::int64_t, lod::v2::NodeKey, const lod::v2::VoxelNode*,
                                          const lod::v2::NodeNeighbors&, const lod::ColorLut&)>;
    NodeOutput nodeOutput;
    /// Same contract as NodeOutput, for an already built page.
    using MeshOutput = std::function<bool(std::int64_t, lod::v2::NodeKey, const lod::v2::NodeQuadMesh*,
                                          std::span<const lod::v2::GpuQuadStyle>, const lod::ColorLut&)>;
    MeshOutput meshOutput;

    bool cacheCoarseMeshes{true};
    bool traceLodStreaming{};
    std::optional<std::array<std::int32_t, 5>> watchedLodNode; ///< dimension, lod, x, y, z. Fixed per session.
    unsigned meshWorkers{2};
    bool enableSavedDemandImport{true};

    /**
     * @brief Reports columns whose exact saved-data read found no record.
     * @details Invoked on the engine thread after the read thread joined. Evidence only: it is not a host
     * generation request, and it never proves the column was never generated.
     */
    std::function<void(std::int64_t, std::int32_t, std::span<const std::pair<std::int32_t, std::int32_t>>)>
        savedColumnsWithoutRecords;

    // Restart live capture of already loaded sections after a committed dimension clear.
    std::function<void(std::int64_t)> dimensionCleared;
    bool prefetchCachedChildren{}; ///< Allows preparing fine pages before GPU feedback.
    /// Returns the children the renderer wants next; called on the engine thread.
    std::function<std::vector<lod::v2::NodeKey>(std::int64_t)> nodeRequests;
    std::size_t nodeStreamBudgetBytes{256u << 20};
    std::size_t nodeStreamMaxNodes{24000};
    // Queued consumers retain the worker page while the cache writer shares its geometry.
    using SharedMeshOutput = std::function<bool(std::int64_t, lod::v2::NodeKey,
        std::shared_ptr<const lod::v2::NodeQuadMesh>, std::span<const lod::v2::GpuQuadStyle>, const lod::ColorLut&)>;
    using SharedMeshOutputPriority = std::function<bool(std::int64_t, lod::v2::NodeKey,
        std::shared_ptr<const lod::v2::NodeQuadMesh>, std::span<const lod::v2::GpuQuadStyle>, const lod::ColorLut&, bool)>;
    SharedMeshOutput sharedMeshOutput;
    SharedMeshOutputPriority sharedMeshOutputPriority;
    bool hasMeshOutput() const noexcept { return bool(sharedMeshOutputPriority) || bool(sharedMeshOutput) || bool(meshOutput); }
    bool deliverMesh(std::int64_t epoch, lod::v2::NodeKey key, std::shared_ptr<const lod::v2::NodeQuadMesh> mesh,
                     std::span<const lod::v2::GpuQuadStyle> styles, const lod::ColorLut& colors, bool highPriority = false) const {
        if (sharedMeshOutputPriority) return sharedMeshOutputPriority(epoch, key, std::move(mesh), styles, colors, highPriority);
        if (sharedMeshOutput) return sharedMeshOutput(epoch, key, std::move(mesh), styles, colors);
        return meshOutput(epoch, key, mesh.get(), styles, colors);
    }

};

/// Counters for one session. Zero epoch means no session.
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

/// Owns one background session thread. All public members are thread-safe and never block on the worker.
class LodEngine {
public:
    /// @brief Applies one batch to the visible cut. @return false asks the worker to retry later.
    using TileOutputCallback = std::function<bool(std::int64_t, std::vector<lod::TileUpdate>)>;
    using ErrorCallback = std::function<void(std::string_view)>;
    /// @brief Runs on the import thread before opening the saved data, for host lock handover.
    using ImportThreadSetup = std::function<void()>;

    explicit LodEngine(TileOutputCallback output, ErrorCallback onError = {}, ImportThreadSetup importSetup = {});
    ~LodEngine();
    LodEngine(const LodEngine&) = delete;
    LodEngine& operator=(const LodEngine&) = delete;

    struct SnapshotDeleter {
        void (*recycle)(lod::SubChunkSnapshot*) noexcept{};
        void operator()(lod::SubChunkSnapshot* snapshot) const noexcept {
            if (recycle) recycle(snapshot);
            else delete snapshot;
        }
    };
    using SnapshotPtr = std::unique_ptr<lod::SubChunkSnapshot, SnapshotDeleter>;

    /// @{
    /// @brief Producer entry points. They never wait for the worker; false means "retry on a later frame".
    [[nodiscard]] bool openWorld(const WorldSessionConfig& config);
    [[nodiscard]] bool setNodeStreamBudget(std::int64_t epoch, std::size_t bytes,
                                           std::optional<std::size_t> maxNodes = std::nullopt);
    [[nodiscard]] bool setRadius(std::int64_t epoch, unsigned chunks);
    [[nodiscard]] bool updateCamera(Camera camera);
    [[nodiscard]] bool updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded);
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
                                      lod::SubChunkSnapshot&& snapshot);
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
                                      std::unique_ptr<lod::SubChunkSnapshot>&& snapshot);
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
                                      SnapshotPtr&& snapshot);
    /// @}

    [[nodiscard]] bool requestCacheMaintenance(std::int64_t epoch, CacheAction action);
    [[nodiscard]] CacheStatus cacheStatus(std::int64_t epoch) const;
    void closeWorld() noexcept;
    std::filesystem::path currentCache() const;
    [[nodiscard]] std::int64_t cacheReopenEpoch() const noexcept;
    void refreshNearby(std::int64_t epoch, std::optional<unsigned> radius = {});
    void reuploadVisibleTiles(std::int64_t epoch);
    [[nodiscard]] bool wasGenerated(std::int64_t epoch, int dimension, ChunkCoord chunk) const;
    std::future<void> manageCache(std::filesystem::path target, bool reuse, std::function<void()> operation);

    /**
     * @brief Submits one authoritative server column.
     * @param committed Advances only after the column's LOD transaction commits; it is a cache receipt, not
     * a pixel or save-file proof.
     * @param estimateSky Lights the column offline because the host has no finished light yet.
     * @param prepareRequestedColumn Prioritises this column's LOD<=2 pages for the given single-column job.
     */
    [[nodiscard]] bool submitGeneratedColumn(std::int64_t epoch, int dimension, std::uint64_t revision,
                                             std::vector<lod::SubChunkSnapshot>& sections,
                                             std::shared_ptr<std::atomic_uint> committed, bool estimateSky = false,
                                             bool prepareRequestedColumn = false);

    [[nodiscard]] EngineStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// FNV-1a identity used for cache namespaces.
[[nodiscard]] std::uint64_t hashWorldIdentity(std::string_view levelId, std::uint64_t seed) noexcept;

} // namespace horizon::lod_engine
