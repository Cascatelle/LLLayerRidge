#pragma once

#include "horizon/lod_render_d3d12/render_mode.hpp"
#include <d3d12.h>

#include <array>
#include <cstdint>
#include <optional>

namespace horizon::render {

using Matrix4 = std::array<float, 16>;

struct FrameViewContext {
    Matrix4 view{};
    Matrix4 proj{};
    Matrix4 invProj{};
    Matrix4 lodProjReverseZ{};
    std::array<double, 3> cameraPosDouble{};
    D3D12_VIEWPORT viewport{};
    std::array<float, 3> fogColor{};
    float fogStart{};
    float fogEnd{512.0F};
    float sceneDepthClearValue{1.0F};
    bool sceneDepthIsReverseZ{};
    bool enableDepthCompare{true};
    bool clearDepthOnly{};
    float terrainRadius{};
    float shadedFogDistance{};
    float classicFogDistance{};
    float depthEpsilon{0.05F};
    std::optional<bool> rightHanded;
    bool outputSrgbEncode{};
    bool outputHdr10{};
    bool hostSkySrgb{true};
    bool scaledSceneDepth{};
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
    std::optional<std::array<float, 3>> skyHorizonColor;
    std::int64_t depthCameraQpc{}, latestCameraQpc{};

    std::array<float, 4> skyLightColor{}, sunriseColor{};
    bool deferredLighting{};

    std::optional<RenderMode> activeRenderMode;
    std::optional<Matrix4> shaderpackReferenceView;
    bool shaderpackUncertainView{};
    std::optional<std::uint64_t> hostPresent;
};

struct HostFrameAttachments {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    DXGI_FORMAT rtvFormat{DXGI_FORMAT_UNKNOWN};

    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> sceneDepthSrv;
    bool sceneDepthComputeReadable{};
    std::uint64_t resourceGeneration{};
    std::uint64_t submissionFence{};

    using RestoreBindings = void (*)(ID3D12GraphicsCommandList*, void*) noexcept;
    RestoreBindings restoreBindings{};
    void* restoreContext{};
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> hostDsv;
    DXGI_FORMAT hostDsvFormat{DXGI_FORMAT_UNKNOWN};
    UINT hostSampleCount{1};
    UINT hostSampleQuality{};
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> hostColorSrv;
    ID3D12Resource* shaderpackTarget{};

    using InspectLodDepth = void (*)(ID3D12GraphicsCommandList*, ID3D12Resource* opaque,
                                    ID3D12Resource* transparent, void*) noexcept;
    InspectLodDepth inspectLodDepth{};
    void* inspectLodDepthContext{};
    bool shaderpackMaterialIds{};
    ID3D12Resource* shaderpackTranslucentTarget{};
    D3D12_CPU_DESCRIPTOR_HANDLE shaderpackTranslucentRtv{};
    ID3D12Resource* shaderpackTiming{};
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

}
