#pragma once

#include "horizon/lod_render_d3d12/render_mode.hpp"
#include <d3d12.h>

#include <array>
#include <cstdint>
#include <optional>

namespace horizon::render {

// Row-major storage, row vectors, D3D clip-space Z in [0, 1].
using Matrix4 = std::array<float, 16>;

struct FrameViewContext {
    Matrix4 view{}; // View of camera-relative coordinates. Camera translation is subtracted on the CPU.
    Matrix4 proj{};
    Matrix4 invProj{};
    Matrix4 lodProjReverseZ{};
    std::array<double, 3> cameraPosDouble{};
    D3D12_VIEWPORT viewport{};
    std::array<float, 3> fogColor{}; // Linear RGB.
    float fogStart{};
    float fogEnd{512.0F};
    float sceneDepthClearValue{1.0F};
    bool sceneDepthIsReverseZ{};
    bool enableDepthCompare{true};
    bool clearDepthOnly{};
    float terrainRadius{}; // Horizontal extent of live terrain, zero for unbounded previews.
    float shadedFogDistance{}; // Depth-tested transition into the host HDR or shaderpack fog band.
    float classicFogDistance{}; // Classic MSAA's native fog band, in blocks. Zero keeps clear samples only.
    float depthEpsilon{0.05F}; // Positive view-space units.
    std::optional<bool> rightHanded; // Defaults to RH in Bedrock modes and LH in StandaloneViewer.
    bool outputSrgbEncode{};
    bool outputHdr10{};
    bool hostSkySrgb{true};
    bool scaledSceneDepth{}; // Full-view scene depth at a different internal rendering resolution.
    bool useHostSkyFog{};
    bool flipHostTexturesY{};
    float outputRadianceScale{1.0F};
    std::array<float, 3> sunDirection{-0.45F, 0.8F, -0.35F};
    float skyLightScale{1.0F};
    float ambientLight{0.18F};
    float displayBrightness{0.5F};
    std::uint32_t animationTick{};
    float rain{};
    bool enableTerrainOcclusion{true};
    std::optional<std::array<float, 3>> skyHorizonColor; // Linear RGB, defaults to fogColor.
    std::int64_t depthCameraQpc{}, latestCameraQpc{}; // 诊断：前者实际用于绘制，后者仅供对照。
    // Linear RGB; alpha indicates a valid sky sample or the host sunrise blend.
    std::array<float, 4> skyLightColor{}, sunriseColor{};
    bool deferredLighting{};
    // The live bridge can switch pipelines while retaining the same GPU renderer.
    std::optional<RenderMode> activeRenderMode;
    std::optional<Matrix4> shaderpackReferenceView; // Newest host view, potentially ahead of the export.
    bool shaderpackUncertainView{};
    std::optional<std::uint64_t> hostPresent; // Detect skipped live draws, including hiding the overlay.
};

struct ArkeTargets {
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> opaque{};
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> translucent{};
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> jitter;
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> occlusion;
};

struct HostFrameAttachments {
    std::optional<ArkeTargets> arke;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    DXGI_FORMAT rtvFormat{DXGI_FORMAT_UNKNOWN};
    // CPU-readable SRV descriptor for a single-sampled, Texture2D<float> depth view.
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> sceneDepthSrv;
    bool sceneDepthComputeReadable{}; // True when host depth is in NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE.
    std::uint64_t resourceGeneration{};
    std::uint64_t submissionFence{}; // Signal this value after executing the recorded direct list.

    // Use a pass-owned direct list, or supply a callback that restores all host bindings.
    using RestoreBindings = void (*)(ID3D12GraphicsCommandList*, void*) noexcept;
    RestoreBindings restoreBindings{};
    void* restoreContext{};
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> hostDsv;
    DXGI_FORMAT hostDsvFormat{DXGI_FORMAT_UNKNOWN};
    UINT hostSampleCount{1};
    UINT hostSampleQuality{};
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> hostColorSrv;
    ID3D12Resource* shaderpackTarget{}; // Optional RGBA32F terrain data destination, in RENDER_TARGET state.
    // 可选诊断：合成后借用两张单采样反向深度，回调须恢复资源状态。
    using InspectLodDepth = void (*)(ID3D12GraphicsCommandList*, ID3D12Resource* opaque,
                                    ID3D12Resource* transparent, void*) noexcept;
    InspectLodDepth inspectLodDepth{};
    void* inspectLodDepthContext{};
    bool shaderpackMaterialIds{}; // Single-texture opt-in. Legacy packs receive v1 kinds.
    ID3D12Resource* shaderpackTranslucentTarget{};
    D3D12_CPU_DESCRIPTOR_HANDLE shaderpackTranslucentRtv{};
    ID3D12Resource* shaderpackTiming{}; // 1x1 phase or 2x1 phase and camera, sampled at splice entry.
    D3D12_RESOURCE_STATES shaderpackTimingState{};
    std::uint64_t shaderpackIdentity{};
};

class IRenderBridge {
public:
    virtual ~IRenderBridge() = default;
    [[nodiscard]] virtual RenderMode mode() const noexcept = 0;
    [[nodiscard]] virtual ID3D12Device* device() const noexcept = 0;
    [[nodiscard]] virtual bool tryGetFrame(FrameViewContext& view, HostFrameAttachments& attachments) = 0;
};

} // namespace horizon::render
