#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <vector>

namespace horizon::rd::live {

// 仅诊断。调用方保证 DSV 与 RGBA8 RTV 的采样布局一致、资源处于正确状态，
// 清空颜色目标并在提交完成前保留管线和附件。不写入深度或模板。
class ClearDepthProbe {
public:
    ClearDepthProbe(ID3D12Device* device, DXGI_SAMPLE_DESC samples);
    void record(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_VIEWPORT& viewport,
                const D3D12_RECT& region) const noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_;
};

// 单个在途样本。只在对应提交 fence 完成后读取或复用。
class ClearDepthSample {
public:
    ClearDepthSample(ID3D12Device* device, UINT width, UINT height, DXGI_SAMPLE_DESC samples);
    void record(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv) const noexcept;
    [[nodiscard]] std::vector<std::uint8_t> readCounts() const;
    void prepareLodDepth(ID3D12Device* device);
    void recordLodDepth(ID3D12GraphicsCommandList* list, ID3D12Resource* opaque, ID3D12Resource* transparent) noexcept;
    [[nodiscard]] std::vector<float> readLodDepth() const;
    bool prepareColor(ID3D12Device* device, ID3D12Resource* source, DXGI_FORMAT format);
    void recordColor(ID3D12GraphicsCommandList* list) noexcept;
    [[nodiscard]] std::vector<std::uint8_t> readColor() const;
    [[nodiscard]] UINT width() const noexcept { return width_; }
    [[nodiscard]] UINT height() const noexcept { return height_; }

private:
    ClearDepthProbe probe_;
    UINT width_{}, height_{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout_{};
    UINT64 bytes_{};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_;
    Microsoft::WRL::ComPtr<ID3D12Resource> mask_, resolved_, readback_, lodReadback_;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> lodSources_;
    Microsoft::WRL::ComPtr<ID3D12Resource> colorSource_, colorResolved_, colorReadback_;
    bool colorRecorded_{};
    DXGI_FORMAT colorFormat_{DXGI_FORMAT_UNKNOWN};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorLayout_{};
    UINT64 colorBytes_{};
    UINT64 lodStride_{};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> lodLayouts_{};
};

} // namespace horizon::rd::live
