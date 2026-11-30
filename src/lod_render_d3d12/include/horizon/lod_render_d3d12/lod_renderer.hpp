#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_render_d3d12/render_bridge.hpp"

#include <memory>

namespace horizon::render {

struct OcclusionStats { unsigned tested{}, hidden{}; };

class LodRendererD3D12 {
public:
    explicit LodRendererD3D12(ID3D12Device* device, RenderMode mode = RenderMode::StandaloneViewer);
    ~LodRendererD3D12();

    LodRendererD3D12(const LodRendererD3D12&) = delete;
    LodRendererD3D12& operator=(const LodRendererD3D12&) = delete;

    // Record, execute and signal in order on one direct queue. Fence values are monotonic.
    // Wait for the last submission before destroying this renderer.
    void uploadTile(ID3D12GraphicsCommandList* list, const lod::TileKey& key, const lod::TileMesh& mesh,
                    std::uint64_t submissionFence);
    void removeTile(const lod::TileKey& key);
    [[nodiscard]] std::size_t tileCount() const noexcept;
    [[nodiscard]] std::size_t lastVisibleTileCount() const noexcept;
    [[nodiscard]] OcclusionStats completedOcclusion() const noexcept;
    void clearTiles();
    bool releaseWorldResources(std::uint64_t completedFence) noexcept;
    void collectCompleted(std::uint64_t completedFence);

    // Host RTV is in RENDER_TARGET. Input depth is in PIXEL_SHADER_RESOURCE for an SRV
    // or DEPTH_WRITE for a Standard-Z hardware DSV. Report completed fences before reusing SRV slots.
    // A pass-owned list or a host rebinding callback is required. The caller submits the list.
    void recordLodPass(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                       const HostFrameAttachments& attachments);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::render
