#include "clear_depth_probe.hpp"
#include "clear_depth_probe_vs.hpp"
#include "clear_depth_probe_ps.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace horizon::rd::live {
namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(operation);
}
} // namespace

ClearDepthProbe::ClearDepthProbe(ID3D12Device* device, DXGI_SAMPLE_DESC samples) {
    ComPtr<ID3DBlob> serialized;
    D3D12_ROOT_SIGNATURE_DESC signature{};
    check(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,nullptr), "Serialize depth probe root");
    check(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&root_)), "Create depth probe root");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature=root_.Get();
    desc.VS = {horizon_clear_depth_probe_vs, sizeof(horizon_clear_depth_probe_vs)};
    desc.PS = {horizon_clear_depth_probe_ps, sizeof(horizon_clear_depth_probe_ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable=TRUE;
    desc.DepthStencilState.DepthEnable=TRUE;
    desc.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_EQUAL;
    desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.DSVFormat=DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.NumRenderTargets=1;
    desc.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleMask=UINT_MAX;
    desc.SampleDesc=samples;
    check(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&pso_)), "Create clear-depth probe pipeline");
}

void ClearDepthProbe::record(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                             D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_VIEWPORT& viewport,
                             const D3D12_RECT& region) const noexcept {
    list->SetGraphicsRootSignature(root_.Get());
    list->SetPipelineState(pso_.Get());
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &region);
    list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
}

ClearDepthSample::ClearDepthSample(ID3D12Device* device, UINT width, UINT height, DXGI_SAMPLE_DESC samples)
    : probe_(device, samples), width_(width), height_(height) {
    if (samples.Count != 4 || !width || !height || width > 4096 || height > 4096)
        throw std::invalid_argument("Unsupported clear depth sample dimensions or layout");
    const D3D12_HEAP_PROPERTIES gpuHeap{D3D12_HEAP_TYPE_DEFAULT, {}, {}, 1, 1};
    const D3D12_HEAP_PROPERTIES cpuHeap{D3D12_HEAP_TYPE_READBACK, {}, {}, 1, 1};
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    const D3D12_CLEAR_VALUE clear{format, {}};
    D3D12_RESOURCE_DESC tex{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
        format, samples, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    check(device->CreateCommittedResource(&gpuHeap, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&mask_)), "Create multisampled clear mask");
    tex.SampleDesc = {1, 0};
    tex.Flags = D3D12_RESOURCE_FLAG_NONE;
    check(device->CreateCommittedResource(&gpuHeap, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&resolved_)), "Create resolved clear mask");
    device->GetCopyableFootprints(&tex, 0, 1, 0, &layout_, nullptr, nullptr, &bytes_);
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes_, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    check(device->CreateCommittedResource(&cpuHeap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_)), "Create clear mask readback");
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&rtv_)), "Create clear mask RTV heap");
    device->CreateRenderTargetView(mask_.Get(), nullptr, rtv_->GetCPUDescriptorHandleForHeapStart());
}

void ClearDepthSample::record(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv) const noexcept {
    const float clear[4]{};
    const auto rtv = rtv_->GetCPUDescriptorHandleForHeapStart();
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    const D3D12_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
    const D3D12_RECT region{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    probe_.record(list, dsv, rtv, vp, region);
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    };
    transition(mask_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    list->ResolveSubresource(resolved_.Get(), 0, mask_.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    transition(mask_.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(resolved_.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_TEXTURE_COPY_LOCATION dest{readback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {layout_}};
    const D3D12_TEXTURE_COPY_LOCATION src{resolved_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
    transition(resolved_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
}

std::vector<std::uint8_t> ClearDepthSample::readCounts() const {
    std::vector<std::uint8_t> counts(static_cast<std::size_t>(width_) * height_);
    void* ptr{};
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes_)};
    check(readback_->Map(0, &range, &ptr), "Map clear mask");
    const auto* base = static_cast<const std::uint8_t*>(ptr) + layout_.Offset;
    for (UINT y = 0; y < height_; ++y) for (UINT x = 0; x < width_; ++x) {
        counts[static_cast<std::size_t>(y)*width_ + x] = static_cast<std::uint8_t>(
            (base[static_cast<std::size_t>(y)*layout_.Footprint.RowPitch + x*4] * 4u + 127u) / 255u);
    }
    const D3D12_RANGE none{};
    readback_->Unmap(0, &none);
    return counts;
}

void ClearDepthSample::prepareLodDepth(ID3D12Device* device) {
    // 两层均为单采样 32 位；行、子资源偏移分别按 D3D12 对齐。
    const UINT pitch = (width_ * 4u + 255u) & ~255u;
    lodStride_ = (UINT64{pitch} * height_ + 511u) & ~UINT64{511};
    lodLayouts_ = {{{0, {DXGI_FORMAT_R32_TYPELESS, width_, height_, 1, pitch}},
                    {lodStride_, {DXGI_FORMAT_R32_FLOAT, width_, height_, 1, pitch}}}};
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, {}, {}, 1, 1};
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 2 * lodStride_, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&lodReadback_)), "Create LOD depth readback");
}

void ClearDepthSample::recordLodDepth(ID3D12GraphicsCommandList* list, ID3D12Resource* opaque,
                                      ID3D12Resource* transparent) noexcept {
    if (!lodReadback_ || !opaque) return;
    const std::array sources{opaque, transparent};
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!sources[i]) continue;
        const auto d = sources[i]->GetDesc();
        if (d.Width != width_ || d.Height != height_ || d.SampleDesc.Count != 1 ||
            d.Format != lodLayouts_[i].Footprint.Format) return;
    }
    for (std::size_t i = 0; i < sources.size(); ++i) {
        lodSources_[i] = sources[i];
        if (!sources[i]) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {sources[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &b);
        const D3D12_TEXTURE_COPY_LOCATION dest{lodReadback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {lodLayouts_[i]}};
        const D3D12_TEXTURE_COPY_LOCATION src{sources[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
    }
}

std::vector<float> ClearDepthSample::readLodDepth() const {
    if (!lodSources_[0]) return {};
    std::vector<float> depth(static_cast<std::size_t>(width_) * height_);
    void* ptr{};
    const D3D12_RANGE range{0, static_cast<SIZE_T>(2 * lodStride_)};
    check(lodReadback_->Map(0, &range, &ptr), "Map LOD depth");
    for (unsigned i=0; i<lodLayouts_.size(); ++i) {
        if (!lodSources_[i]) continue;
        const auto& layout = lodLayouts_[i];
        const auto* base = static_cast<const std::uint8_t*>(ptr) + layout.Offset;
        for (UINT y = 0; y < height_; ++y) for (UINT x = 0; x < width_; ++x) {
            float value;
            std::memcpy(&value, base + std::size_t(y) * layout.Footprint.RowPitch + x * 4u, sizeof(value));
            auto& pixel = depth[std::size_t(y) * width_ + x];
            pixel = std::max(pixel, value);
        }
    }
    const D3D12_RANGE none{};
    lodReadback_->Unmap(0, &none);
    return depth;
}

bool ClearDepthSample::prepareColor(ID3D12Device* device, ID3D12Resource* source, DXGI_FORMAT format) {
    if (!source || (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM)) return false;
    auto tex = source->GetDesc();
    if (tex.Format != format || tex.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        tex.Width != width_ || tex.Height != height_ || tex.SampleDesc.Count != 4 ||
        tex.MipLevels != 1 || tex.DepthOrArraySize != 1) return false;
    colorFormat_ = format;
    const D3D12_HEAP_PROPERTIES gpuHeap{D3D12_HEAP_TYPE_DEFAULT, {}, {}, 1, 1};
    const D3D12_HEAP_PROPERTIES cpuHeap{D3D12_HEAP_TYPE_READBACK, {}, {}, 1, 1};
    tex.SampleDesc = {1, 0};
    tex.Flags = D3D12_RESOURCE_FLAG_NONE;
    tex.Alignment = 0;
    check(device->CreateCommittedResource(&gpuHeap, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&colorResolved_)), "Create Classic color resolve");
    device->GetCopyableFootprints(&tex, 0, 1, 0, &colorLayout_, nullptr, nullptr, &colorBytes_);
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, colorBytes_, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    check(device->CreateCommittedResource(&cpuHeap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&colorReadback_)), "Create Classic color readback");
    colorSource_ = source;
    return true;
}

void ClearDepthSample::recordColor(ID3D12GraphicsCommandList* list) noexcept {
    if (!colorSource_ || colorRecorded_) return;
    const auto barrier = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &b);
    };
    barrier(colorSource_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    list->ResolveSubresource(colorResolved_.Get(), 0, colorSource_.Get(), 0, colorFormat_);
    barrier(colorSource_.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    barrier(colorResolved_.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_TEXTURE_COPY_LOCATION dest{colorReadback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {colorLayout_}};
    const D3D12_TEXTURE_COPY_LOCATION src{colorResolved_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
    colorRecorded_ = true;
}

std::vector<std::uint8_t> ClearDepthSample::readColor() const {
    if (!colorRecorded_) return {};
    const auto rowBytes = std::size_t(width_) * 4;
    std::vector<std::uint8_t> rgba(rowBytes * height_);
    void* ptr{};
    const D3D12_RANGE range{0, static_cast<SIZE_T>(colorBytes_)};
    check(colorReadback_->Map(0, &range, &ptr), "Map Classic color");
    const auto* base = static_cast<const std::uint8_t*>(ptr) + colorLayout_.Offset;
    for (UINT y = 0; y < height_; ++y)
        std::memcpy(rgba.data() + y * rowBytes, base + std::size_t(y) * colorLayout_.Footprint.RowPitch, rowBytes);
    const D3D12_RANGE none{};
    colorReadback_->Unmap(0, &none);
    if (colorFormat_ == DXGI_FORMAT_B8G8R8A8_UNORM)
        for (std::size_t i = 0; i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
    return rgba;
}

} // namespace horizon::rd::live
