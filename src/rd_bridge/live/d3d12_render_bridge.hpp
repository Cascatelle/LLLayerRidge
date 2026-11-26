#pragma once

#include "horizon/lod_core/mesher.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>

namespace horizon::rd::live {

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
    [[nodiscard]] bool usingVanillaPipeline() const noexcept;
    [[nodiscard]] std::string diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::rd::live
