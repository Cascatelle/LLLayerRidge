#pragma once

#include "horizon/lod_render_d3d12/v2_render_types.hpp"
#include "horizon/lod_render_d3d12/render_bridge.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace horizon::render::v2 {

struct VoxyCameraFeedback {
    std::uint32_t serial{};
    std::array<float,3> forward{};
    std::array<float,2> focal{};
};

class V2GpuRenderer {
public:
    explicit V2GpuRenderer(ID3D12Device* device, RenderMode mode = RenderMode::StandaloneViewer,
                           std::uint64_t initialPoolBytes = 8ULL * 1024ULL * 1024ULL);
    ~V2GpuRenderer();

    V2GpuRenderer(const V2GpuRenderer&) = delete;
    V2GpuRenderer& operator=(const V2GpuRenderer&) = delete;

    void setWorldEpoch(std::int64_t epoch);
    [[nodiscard]] std::int64_t worldEpoch() const noexcept;

    void setStyleSnapshot(std::shared_ptr<const std::vector<lod::v2::GpuQuadStyle>> styles);
    void setStyleTable(std::span<const lod::v2::GpuQuadStyle> styles);
    void setStyleTable(const lod::v2::QuadStyleTable& styles) { setStyleTable(styles.entries()); }
    void setTextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas);

    void setSimulatedBudgetBytes(std::optional<std::uint64_t> bytes);

    BudgetFeedback refreshBudget(ID3D12CommandQueue* queue = nullptr);
    BudgetFeedback refreshBudget(ID3D12CommandQueue* queue, VramBudgetMode mode);
    [[nodiscard]] BudgetFeedback budget() const noexcept;

    bool upsertNode(ID3D12GraphicsCommandList* list, std::int64_t epoch,
                    const lod::v2::NodeQuadMesh& mesh, std::uint64_t submissionFence,
                    std::span<const std::uint32_t> palette = {});
    void removeNode(std::int64_t epoch, const lod::v2::NodeKey& key, std::uint64_t submissionFence);
    void clearNodes(std::uint64_t submissionFence);

    void recordPass(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                    const HostFrameAttachments& attachments, const V2PassOptions& options = {},
                    ID3D12CommandQueue* timestampQueue = nullptr);

    void collectCompleted(std::uint64_t completedFence);
    bool releaseWorldResources(std::uint64_t completedFence) noexcept;

    [[nodiscard]] std::uint64_t compositeSurfaceBytes() const noexcept;
    [[nodiscard]] MegaBufferStats megaBufferStats() const noexcept;
    [[nodiscard]] GpuFrameStats lastFrameStats() const noexcept;
    [[nodiscard]] std::uint32_t shaderpackExportSerial() const noexcept;
    [[nodiscard]] VoxyCameraFeedback shaderpackCameraFeedback(std::uint64_t identity) const noexcept;
    [[nodiscard]] std::optional<GpuFrameStats> takeCaptureStats() noexcept;
    [[nodiscard]] std::vector<PageMissRequest> takePageRequests();
    [[nodiscard]] std::size_t residentNodeCount() const noexcept;
    [[nodiscard]] std::size_t pageRequestSweepFrames() const noexcept;

    struct CutEntry {
        lod::v2::NodeKey key;
        std::uint8_t childMask, readyMask;
        float errorPxSq, thresholdPxSq;
    };

    void requestCutTrace() noexcept;
    [[nodiscard]] std::span<const CutEntry> cutTrace() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
