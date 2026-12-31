#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_render_d3d12/render_mode.hpp"
#include "horizon/lod_render_d3d12/v2_render_types.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

struct IDXGISwapChain3;
struct ID3D12CommandQueue;

namespace horizon::render { struct FrameViewContext; }

namespace horizon::rd::live {

struct V2NodeUpdate {
    lod::v2::NodeKey key{};
    std::optional<lod::v2::NodeQuadMesh> mesh; // std::nullopt = remove resident node
    // Worker pages can be shared with the disk writer until the GPU upload is staged.
    std::shared_ptr<const lod::v2::NodeQuadMesh> page;
    std::vector<std::uint32_t> palette;
    const lod::v2::NodeQuadMesh* data() const noexcept { return page ? page.get() : mesh ? &*mesh : nullptr; }

};

using Matrix4 = std::array<float, 16>;

struct CameraState {
    Matrix4 view{}, proj{}, invProj{};
    std::array<double, 3> cameraPosDouble{};
    std::array<float, 3> fogColor{}, skyHorizonColor{};
    float renderDistance{}, liveRadiusBlocks{};
    bool inLevel{}, rayTraced{}, distanceFogAtNativeEdge{};
    std::int64_t worldEpoch{}, qpc{};
    std::array<float, 3> sunDirection{-0.45F, 0.8F, -0.35F};
    float skyLightScale{1.0F}, ambientLight{0.18F};
    bool drawLod{true};
    std::uint32_t animationTick{};
    float rain{}, rainTarget{}, savedRain{};
    float displayBrightness{0.5F};
    // Linear RGB; alpha indicates a valid sky sample or the host sunrise blend.
    std::array<float, 4> skyLightColor{}, sunriseColor{};
};

struct BridgeSettings {
    float lodNear{1.0F}, lodFar{8192.0F};
    float lodFogStart{280.0F}, lodFogEnd{2400.0F};
    float hdrRadianceScale{0.24F};
    bool allowLegacyComposite{false};
    bool allowArkeComposite{false};
    render::v2::UploadBudgetMode uploadBudgetMode{render::v2::UploadBudgetMode::Balanced};
    bool blendLodAtVanillaEdge{};
};

void setTerrainFog(render::FrameViewContext& view, const BridgeSettings& settings,
                   float nativeDistance, float liveRadius);

struct ClassicClearCapture {
    std::uint64_t fence{};
    CameraState camera;
    Matrix4 lodProjection{};
    unsigned width{}, height{};
    std::vector<std::uint8_t> counts;
    std::vector<float> lodDepth;
    std::vector<std::uint8_t> compositedRgba;
    std::optional<render::v2::GpuFrameStats> selection;
};

class D3d12RenderBridge {
public:
    D3d12RenderBridge();
    ~D3d12RenderBridge();
    D3d12RenderBridge(const D3d12RenderBridge&) = delete;
    D3d12RenderBridge& operator=(const D3d12RenderBridge&) = delete;

    void start(probe::HookOps ops, BridgeSettings settings, probe::D3d12TopologyProbe::ErrorHandler onError);
    [[nodiscard]] bool stop() noexcept;
    bool connectArke();
    void setArkeBlocks(std::vector<std::pair<std::string, std::uint32_t>> blocks);
    void disconnectArke() noexcept;
    [[nodiscard]] bool arkeConnected() const noexcept;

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

    // --- LLLayerRidge 2.0 (v2) game-thread queue & GPU feedback interface ---
    void setV2Enabled(bool enabled) noexcept;
    [[nodiscard]] bool v2Enabled() const noexcept;
    void setV2StyleTable(lod::v2::QuadStyleTable table);
    [[nodiscard]] std::optional<render::RenderMode> matchedRenderMode(std::int64_t epoch) const noexcept;
    void resetV2StyleTable();
    void setV2TextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas);
    void setV2PassOptions(render::v2::V2PassOptions options);
    [[nodiscard]] render::v2::V2PassOptions v2PassOptions() const;
    // 网格工作线程交付已生成的页；空指针退役该页，回压时返回 false。
    [[nodiscard]] bool deliverV2Mesh(std::int64_t epoch, lod::v2::NodeKey key,
                                     std::shared_ptr<const lod::v2::NodeQuadMesh> mesh,
                                     std::span<const lod::v2::GpuQuadStyle> styles,
                                     bool highPriority = false);
    // Production feedback getter matching WorldSessionConfig::nodeRequests.
    // Drains epoch-matched GPU page-miss requests and expands them into prioritized missing child NodeKeys.
    [[nodiscard]] std::vector<lod::v2::NodeKey> takeV2RequestedChildren(std::int64_t epoch);
    // Thread-safe node upload/removal/batch queue consumed on the D3D12 render thread. Stale epochs are rejected.
    [[nodiscard]] bool tryEnqueueV2Node(std::int64_t epoch, lod::v2::NodeQuadMesh mesh);
    [[nodiscard]] bool removeV2Node(std::int64_t epoch, const lod::v2::NodeKey& key);
    void clearV2Nodes(std::int64_t epoch);
    // Epoch-filtered GPU page-miss requests (sorted by descending screen-space priority) & telemetry.
    [[nodiscard]] std::vector<render::v2::PageMissRequest> takeV2PageRequests();
    [[nodiscard]] render::v2::GpuFrameStats v2FrameStats() const noexcept;
    [[nodiscard]] render::v2::MegaBufferStats v2MegaBufferStats() const noexcept;
    [[nodiscard]] render::v2::BudgetFeedback v2Budget() const noexcept;
    [[nodiscard]] std::size_t uploadedV2NodeCount() const noexcept;
    // 内部 HUD 采样快照，不消耗流送反馈。
    struct HudUploadStats {
        std::uint64_t fence{}, bytes{}, cpuMicros{};
        std::size_t accepted{}, retried{}, pending{}, feedback{};
    };
    [[nodiscard]] HudUploadStats hudUploadStats() const noexcept;

    [[nodiscard]] bool usingVanillaPipeline() const noexcept;
    [[nodiscard]] std::int64_t takeReuploadEpoch() noexcept;
    [[nodiscard]] bool needsContinuousSurface() const noexcept;
    void requestClassicClearCapture(std::int64_t epoch) noexcept;
    [[nodiscard]] std::optional<ClassicClearCapture> takeClassicClearCapture();
    [[nodiscard]] std::string diagnostics() const;

private:
    friend struct BridgeTestAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::rd::live
