#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_engine/lod_scheduler.hpp"

#include <filesystem>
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
};

struct EngineStats {
    std::int64_t worldEpoch{};
    std::uint64_t storedTiles{}, importedTiles{}, droppedSnapshots{};
    std::size_t queuedSnapshots{}, activeTiles{}, loadedChunks{}, scannedSectors{};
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
    [[nodiscard]] bool submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
        lod::SubChunkSnapshot&& snapshot);
    [[nodiscard]] bool updateCamera(Camera camera);
    [[nodiscard]] bool updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded);
    [[nodiscard]] EngineStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::uint64_t hashWorldIdentity(std::string_view levelId, std::uint64_t seed) noexcept;

} // namespace horizon::lod_engine
