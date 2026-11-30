#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_render_d3d12/v2_render_types.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>

namespace horizon::rd::live {

struct V2NodeUpdate {
    lod::v2::NodeKey key{};
    std::optional<lod::v2::NodeQuadMesh> mesh; // std::nullopt = remove resident node
};

using Matrix4 = std::array<float, 16>;

struct CameraState {
    Matrix4 view{}, proj{}, invProj{};
    std::array<double, 3> cameraPosDouble{};
    std::array<float, 3> fogColor{}, skyHorizonColor{};
    float renderDistance{}, liveRadiusBlocks{};
    bool inLevel{};
    std::int64_t worldEpoch{}, qpc{};
    std::array<float, 3> sunDirection{-0.45F, 0.8F, -0.35F};
    float skyLightScale{1.0F}, ambientLight{0.18F};
    bool drawLod{true};
    std::uint32_t animationTick{};
    float rain{}, rainTarget{}, savedRain{};
    float displayBrightness{0.5F};
};

struct BridgeSettings {
    float lodNear{1.0F}, lodFar{8192.0F};
    float lodFogStart{280.0F}, lodFogEnd{2400.0F};
    float hdrRadianceScale{0.24F};
};

class D3d12RenderBridge {
public:
    D3d12RenderBridge();
    ~D3d12RenderBridge();
    D3d12RenderBridge(const D3d12RenderBridge&) = delete;
    D3d12RenderBridge& operator=(const D3d12RenderBridge&) = delete;

    void start(probe::HookOps ops, BridgeSettings settings, probe::D3d12TopologyProbe::ErrorHandler onError);
    [[nodiscard]] bool stop() noexcept;
    void updateSettings(BridgeSettings settings);
    [[nodiscard]] BridgeSettings settings() const;
    void setActive(bool active);
    void setWorldEpoch(std::int64_t epoch) noexcept;
    void publishCamera(const CameraState& camera);
    void suspendDrawing() noexcept;
    // CPU producers may pass a stop token to wait for queue space. Stale epochs are rejected.
    [[nodiscard]] bool enqueueTile(std::int64_t epoch, const lod::TileKey& key, lod::TileMesh mesh,
                                  std::stop_token stop = {});
    [[nodiscard]] bool tryEnqueueTile(std::int64_t epoch, const lod::TileKey& key, lod::TileMesh mesh);
    [[nodiscard]] bool removeTile(std::int64_t epoch, const lod::TileKey& key);
    [[nodiscard]] bool enqueueTileUpdates(std::int64_t epoch, std::vector<lod::TileUpdate> changes);
    [[nodiscard]] std::size_t uploadedTileCount() const noexcept;

    // --- HorizonBedrock 2.0 (v2) game-thread queue & GPU feedback interface ---
    void setV2Enabled(bool enabled) noexcept;
    [[nodiscard]] bool v2Enabled() const noexcept;
    void setV2StyleTable(lod::v2::QuadStyleTable table);
    void resetV2StyleTable();
    void setV2TextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas);
    void setV2PassOptions(render::v2::V2PassOptions options);
    [[nodiscard]] render::v2::V2PassOptions v2PassOptions() const;
    // Production worker-side delivery matching WorldSessionConfig::NodeOutput.
    // Meshes a non-null VoxelNode into CompactQuads, auto-syncs the style table, and enqueues for the render thread.
    // A null node retires key. Returns false on stale epoch, inactive bridge, or backpressure.
    [[nodiscard]] bool deliverV2VoxelNode(std::int64_t epoch, lod::v2::NodeKey key,
                                          const lod::v2::VoxelNode* node,
                                          const lod::v2::NodeNeighbors& neighbors,
                                          const lod::ColorLut& colors);
    // Production feedback getter matching WorldSessionConfig::nodeRequests.
    // Drains epoch-matched GPU page-miss requests and expands them into prioritized missing child NodeKeys.
    [[nodiscard]] std::vector<lod::v2::NodeKey> takeV2RequestedChildren(std::int64_t epoch);
    // Thread-safe node upload/removal/batch queue consumed on the D3D12 render thread. Stale epochs are rejected.
    [[nodiscard]] bool enqueueV2Node(std::int64_t epoch, lod::v2::NodeQuadMesh mesh, std::stop_token stop = {});
    [[nodiscard]] bool tryEnqueueV2Node(std::int64_t epoch, lod::v2::NodeQuadMesh mesh);
    [[nodiscard]] bool removeV2Node(std::int64_t epoch, const lod::v2::NodeKey& key);
    [[nodiscard]] bool enqueueV2NodeUpdates(std::int64_t epoch, std::vector<V2NodeUpdate> changes);
    void clearV2Nodes(std::int64_t epoch);
    // Epoch-filtered GPU page-miss requests (sorted by descending screen-space priority) & telemetry.
    [[nodiscard]] std::vector<render::v2::PageMissRequest> takeV2PageRequests();
    [[nodiscard]] render::v2::GpuFrameStats v2FrameStats() const noexcept;
    [[nodiscard]] render::v2::MegaBufferStats v2MegaBufferStats() const noexcept;
    [[nodiscard]] render::v2::BudgetFeedback v2Budget() const noexcept;
    [[nodiscard]] std::size_t uploadedV2NodeCount() const noexcept;

    [[nodiscard]] bool usingVanillaPipeline() const noexcept;
    [[nodiscard]] std::int64_t takeReuploadEpoch() noexcept;
    [[nodiscard]] bool needsContinuousSurface() const noexcept;
    [[nodiscard]] std::string diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::rd::live
