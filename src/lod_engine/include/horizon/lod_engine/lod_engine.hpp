#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/voxel_node.hpp"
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
    // Synchronous worker-side delivery. A null node retires its key. False applies backpressure.
    using NodeOutput = std::function<bool(std::int64_t, lod::v2::NodeKey, const lod::v2::VoxelNode*,
                                          const lod::v2::NodeNeighbors&, const lod::ColorLut&)>;
    NodeOutput nodeOutput;
    // Renderer requests the children needed by its projected-error traversal.
    std::function<std::vector<lod::v2::NodeKey>(std::int64_t)> nodeRequests;
    std::size_t nodeStreamBudgetBytes{256u << 20};
};

struct EngineStats {
    std::int64_t worldEpoch{};
    std::uint64_t storedTiles{}, importedTiles{}, droppedSnapshots{};
    std::size_t queuedSnapshots{}, activeTiles{}, loadedChunks{}, scannedSectors{};
    std::int64_t failedWorldEpoch{};
};

class LodEngine {
public:
    // Each batch is applied as one change to the visible cut. False means the worker should retry.
    using TileOutputCallback = std::function<bool(std::int64_t, std::vector<lod::TileUpdate>)>;
    using ErrorCallback = std::function<void(std::string_view)>;
    using ImportThreadSetup = std::function<void()>;

    explicit LodEngine(TileOutputCallback output, ErrorCallback onError = {}, ImportThreadSetup importSetup = {});
    ~LodEngine();
    LodEngine(const LodEngine&) = delete;
    LodEngine& operator=(const LodEngine&) = delete;

    // Producers never wait for the worker. Retry open/camera/loaded updates on contention.
    [[nodiscard]] bool openWorld(const WorldSessionConfig& config);
    void closeWorld() noexcept;
    std::filesystem::path currentCache() const;
    std::int64_t cacheReopenEpoch() const noexcept;
    std::future<void> manageCache(std::filesystem::path target, bool reuse, std::function<void()> operation);
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
        lod::SubChunkSnapshot&& snapshot);
    [[nodiscard]] bool setRadius(std::int64_t epoch, unsigned chunks);
    void refreshNearby(std::int64_t epoch, std::optional<unsigned> radius = {});
    void reuploadVisibleTiles(std::int64_t epoch);
    [[nodiscard]] bool wasGenerated(std::int64_t epoch, int dimension, ChunkCoord chunk) const;
    // One authoritative server column. The counter advances only after its LOD transaction commits.
    [[nodiscard]] bool submitGeneratedColumn(std::int64_t epoch, int dimension, std::uint64_t revision,
        std::vector<lod::SubChunkSnapshot>& sections, std::shared_ptr<std::atomic_uint> committed, bool estimateSky = false);
    [[nodiscard]] bool updateCamera(Camera camera);
    [[nodiscard]] bool updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded);
    [[nodiscard]] EngineStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::uint64_t hashWorldIdentity(std::string_view levelId, std::uint64_t seed) noexcept;

} // namespace horizon::lod_engine
