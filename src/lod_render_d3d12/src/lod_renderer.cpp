#include "horizon/lod_render_d3d12/lod_renderer.hpp"

#include "lod_composite_ps.hpp"
#include "lod_composite_hwdepth_ps.hpp"
#include "lod_composite_vs.hpp"
#include "lod_opaque_ps.hpp"
#include "lod_opaque_vs.hpp"

#include <DirectXMath.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace horizon::render {
namespace {

using Microsoft::WRL::ComPtr;

void check(HRESULT result, std::string_view operation) {
    if (FAILED(result)) {
        throw std::runtime_error(std::format("{} failed (0x{:08X})", operation, static_cast<std::uint32_t>(result)));
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

ComPtr<ID3D12Resource> makeResource(ID3D12Device* device, D3D12_HEAP_TYPE heapType,
                                    const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                                    const D3D12_CLEAR_VALUE* clear) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> resource;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                         IID_PPV_ARGS(resource.GetAddressOf())), "CreateCommittedResource");
    return resource;
}

ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                     UINT count, D3D12_DESCRIPTOR_HEAP_FLAGS flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = flags;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())), "CreateDescriptorHeap");
    return heap;
}

D3D12_SHADER_RESOURCE_VIEW_DESC textureSrv(DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2D.MipLevels = 1;
    return desc;
}

DirectX::XMMATRIX loadMatrix(const Matrix4& source) {
    DirectX::XMFLOAT4X4 storage;
    std::memcpy(storage.m, source.data(), sizeof(storage.m));
    return DirectX::XMLoadFloat4x4(&storage);
}

Matrix4 storeMatrix(const DirectX::XMMATRIX& source) {
    Matrix4 result;
    DirectX::XMFLOAT4X4 storage;
    DirectX::XMStoreFloat4x4(&storage, source);
    std::memcpy(result.data(), storage.m, sizeof(storage.m));
    return result;
}

struct GeometryConstants {
    Matrix4 viewProjection;
    std::array<float, 4> fogColorStart;
    std::array<float, 4> fogEnd;
    std::array<float, 4> sunAndSkyLight;
    std::array<float, 4> reflectionSky;
};

struct TileConstants {
    std::array<float, 4> originAndScale;
};

struct CompositeConstants {
    Matrix4 inverseSceneProjection;
    Matrix4 inverseLodProjection;
    Matrix4 sceneProjection;
    std::array<float, 4> viewport;
    float sceneClearValue;
    float viewEpsilon;
    std::uint32_t depthFlags;
    float fogEnd;
    std::array<float, 4> fogColorStart;
    float outputRadianceScale;
};

static_assert(sizeof(GeometryConstants) == 32 * sizeof(std::uint32_t));
static_assert(sizeof(TileConstants) == 4 * sizeof(std::uint32_t));
static_assert(sizeof(CompositeConstants) == 61 * sizeof(std::uint32_t));

template <class T>
constexpr UINT rootDwords = static_cast<UINT>(sizeof(T) / sizeof(std::uint32_t));

constexpr UINT kSrvCount = 5;
constexpr UINT kSrvSlots = 16;
constexpr std::uint32_t kHasSceneDepth = 1;
constexpr std::uint32_t kSceneReverseZ = 2;
constexpr std::uint32_t kClearDepthOnly = 4;
constexpr std::uint32_t kRightHanded = 8;
constexpr std::uint32_t kOutputSrgbEncode = 16;
constexpr std::uint32_t kUseHostSkyFog = 32;
constexpr std::uint32_t kFlipHostTexturesY = 64;

D3D12_ROOT_PARAMETER constants(UINT shaderRegister, UINT count, D3D12_SHADER_VISIBILITY visibility) {
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants = {shaderRegister, 0, count};
    parameter.ShaderVisibility = visibility;
    return parameter;
}

ComPtr<ID3D12RootSignature> makeRootSignature(ID3D12Device* device, D3D12_ROOT_SIGNATURE_DESC desc) {
    ComPtr<ID3DBlob> signature;
    ComPtr<ID3DBlob> errors;
    const auto result = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                    signature.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(result) && errors) {
        throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
    }
    check(result, "D3D12SerializeRootSignature");
    ComPtr<ID3D12RootSignature> root;
    check(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                      IID_PPV_ARGS(root.GetAddressOf())), "CreateRootSignature");
    return root;
}

constexpr std::array<D3D12_INPUT_ELEMENT_DESC, 3> kInputLayout{{
    {"POSITION", 0, DXGI_FORMAT_R16G16B16A16_SINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}
}};

ComPtr<ID3D12PipelineState> makePipeline(ID3D12Device* device, ID3D12RootSignature* root,
                                        DXGI_FORMAT renderTarget, bool composite, bool blend,
                                        bool rightHanded = false, DXGI_FORMAT hostDsv = DXGI_FORMAT_UNKNOWN,
                                        UINT sampleCount = 1, UINT sampleQuality = 0) {
    const bool hardwareDepth = hostDsv != DXGI_FORMAT_UNKNOWN;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    if (composite) {
        desc.VS = {horizon_lod_composite_vs, sizeof(horizon_lod_composite_vs)};
        desc.PS = hardwareDepth
            ? D3D12_SHADER_BYTECODE{horizon_lod_composite_hwdepth_ps, sizeof(horizon_lod_composite_hwdepth_ps)}
            : D3D12_SHADER_BYTECODE{horizon_lod_composite_ps, sizeof(horizon_lod_composite_ps)};
    } else {
        desc.VS = {horizon_lod_opaque_vs, sizeof(horizon_lod_opaque_vs)};
        desc.PS = {horizon_lod_opaque_ps, sizeof(horizon_lod_opaque_ps)};
        desc.InputLayout = {kInputLayout.data(), static_cast<UINT>(kInputLayout.size())};
    }
    auto& target = desc.BlendState.RenderTarget[0];
    target.BlendEnable = blend ? TRUE : FALSE;
    target.SrcBlend = D3D12_BLEND_ONE;
    target.DestBlend = blend ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
    target.BlendOp = D3D12_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D12_BLEND_ONE;
    target.DestBlendAlpha = target.DestBlend;
    target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    target.LogicOp = D3D12_LOGIC_OP_NOOP;
    target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = std::numeric_limits<UINT>::max();
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = composite ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
    desc.RasterizerState.FrontCounterClockwise = rightHanded;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.MultisampleEnable = sampleCount > 1;
    desc.DepthStencilState.DepthEnable = !composite || hardwareDepth;
    desc.DepthStencilState.DepthWriteMask = composite ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = hardwareDepth ? D3D12_COMPARISON_FUNC_LESS :
        composite ? D3D12_COMPARISON_FUNC_ALWAYS : D3D12_COMPARISON_FUNC_GREATER;
    desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                       D3D12_COMPARISON_FUNC_ALWAYS};
    desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = composite ? 1 : 2;
    if (!composite) {
        desc.RTVFormats[1] = DXGI_FORMAT_R8_UNORM;
        desc.BlendState.IndependentBlendEnable = TRUE;
        desc.BlendState.RenderTarget[1] = target;
        desc.BlendState.RenderTarget[1].BlendEnable = FALSE;
    }
    desc.RTVFormats[0] = renderTarget;
    desc.DSVFormat = composite ? hostDsv : DXGI_FORMAT_D32_FLOAT;
    desc.SampleDesc = {sampleCount, sampleQuality};
    ComPtr<ID3D12PipelineState> pipeline;
    check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pipeline.GetAddressOf())),
          composite ? "Create composite PSO" : blend ? "Create water PSO" : "Create opaque PSO");
    return pipeline;
}

struct Surfaces {
    ComPtr<ID3D12Resource> color, reflection;
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12DescriptorHeap> rtv;
    ComPtr<ID3D12DescriptorHeap> dsv;
    UINT width{};
    UINT height{};
    std::uint64_t generation{};
    std::uint64_t lastUse{};
};

Surfaces makeSurfaces(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT colorFormat,
                      std::uint64_t generation) {
    Surfaces result;
    result.width = width;
    result.height = height;
    result.generation = generation;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = colorFormat;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clearColor{};
    clearColor.Format = colorFormat;
    result.color = makeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearColor);
    desc.Format = clearColor.Format = DXGI_FORMAT_R8_UNORM;
    result.reflection = makeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearColor);
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clearDepth{};
    clearDepth.Format = DXGI_FORMAT_D32_FLOAT;
    clearDepth.DepthStencil.Depth = 0.0F;
    result.depth = makeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearDepth);
    result.rtv = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2);
    auto maskRtv = result.rtv->GetCPUDescriptorHandleForHeapStart();
    maskRtv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    device->CreateRenderTargetView(result.reflection.Get(), nullptr, maskRtv);
    device->CreateRenderTargetView(result.color.Get(), nullptr, result.rtv->GetCPUDescriptorHandleForHeapStart());
    result.dsv = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
    D3D12_DEPTH_STENCIL_VIEW_DESC depthView{};
    depthView.Format = DXGI_FORMAT_D32_FLOAT;
    depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(result.depth.Get(), &depthView, result.dsv->GetCPUDescriptorHandleForHeapStart());
    return result;
}

struct MeshPart {
    D3D12_VERTEX_BUFFER_VIEW vertices{};
    D3D12_INDEX_BUFFER_VIEW indices{};
    UINT indexCount{};
};

struct GpuTile {
    ComPtr<ID3D12Resource> buffer;
    MeshPart opaque;
    MeshPart water;
    std::int64_t originX{};
    std::int64_t originZ{};
    float scale{};
    std::int16_t minY{}, maxY{};
    std::uint64_t lastUse{};
};

UINT checkedByteCount(std::size_t count, std::size_t stride) {
    if (count > std::numeric_limits<UINT>::max() / stride) {
        throw std::length_error("Tile mesh stream exceeds D3D12 buffer view limits");
    }
    return static_cast<UINT>(count * stride);
}

void validatePart(std::span<const lod::LodVertex> vertices, std::span<const std::uint32_t> indices) {
    if (indices.size() % 3 != 0 || vertices.empty() != indices.empty() ||
        std::ranges::any_of(indices, [&](std::uint32_t index) { return index >= vertices.size(); })) {
        throw std::invalid_argument("Tile mesh contains invalid triangles");
    }
}

struct MeshLayout {
    std::uint64_t vertexOffset;
    std::uint64_t indexOffset;
    UINT vertexBytes;
    UINT indexBytes;
};

MeshLayout layoutPart(std::uint64_t start, std::span<const lod::LodVertex> vertices,
                       std::span<const std::uint32_t> indices) {
    validatePart(vertices, indices);
    const auto vertexBytes = checkedByteCount(vertices.size(), sizeof(lod::LodVertex));
    const auto indexBytes = checkedByteCount(indices.size(), sizeof(std::uint32_t));
    constexpr auto alignment = sizeof(lod::LodVertex);
    const auto aligned = (start + alignment - 1) & ~(alignment - 1);
    return {aligned, aligned + vertexBytes, vertexBytes, indexBytes};
}

MeshPart fillPart(std::byte* destination, D3D12_GPU_VIRTUAL_ADDRESS gpu, MeshLayout layout,
                  std::span<const lod::LodVertex> vertices, std::span<const std::uint32_t> indices) {
    if (indices.empty()) {
        return {};
    }
    std::memcpy(destination + layout.vertexOffset, vertices.data(), layout.vertexBytes);
    std::memcpy(destination + layout.indexOffset, indices.data(), layout.indexBytes);
    return {{gpu + layout.vertexOffset, layout.vertexBytes, sizeof(lod::LodVertex)},
            {gpu + layout.indexOffset, layout.indexBytes, DXGI_FORMAT_R32_UINT}, static_cast<UINT>(indices.size())};
}

void drawPart(ID3D12GraphicsCommandList* list, const MeshPart& part, const TileConstants& constantsForTile) {
    if (part.indexCount != 0) {
        list->SetGraphicsRoot32BitConstants(1, rootDwords<TileConstants>, &constantsForTile, 0);
        list->IASetVertexBuffers(0, 1, &part.vertices);
        list->IASetIndexBuffer(&part.indices);
        list->DrawIndexedInstanced(part.indexCount, 1, 0, 0, 0);
    }
}

std::array<UINT, 2> viewportExtent(const D3D12_VIEWPORT& viewport) {
    constexpr float limit = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    const auto aligned = [](float value) { return std::isfinite(value) && std::floor(value) == value; };
    if (!aligned(viewport.Width) || !aligned(viewport.Height) || !aligned(viewport.TopLeftX) ||
        !aligned(viewport.TopLeftY) || viewport.Width <= 0.0F || viewport.Height <= 0.0F ||
        viewport.TopLeftX < 0.0F || viewport.TopLeftY < 0.0F ||
        viewport.TopLeftX + viewport.Width > limit || viewport.TopLeftY + viewport.Height > limit ||
        viewport.MinDepth != 0.0F || viewport.MaxDepth != 1.0F) {
        throw std::invalid_argument("LOD requires a pixel-aligned viewport with depth range [0, 1]");
    }
    return {static_cast<UINT>(viewport.Width), static_cast<UINT>(viewport.Height)};
}

} // namespace

struct LodRendererD3D12::Impl {
    struct DeferredObject {
        std::uint64_t fence;
        ComPtr<IUnknown> object;
    };

    Impl(ID3D12Device* inputDevice, RenderMode mode)
        : device(inputDevice), defaultRightHanded(mode != RenderMode::StandaloneViewer) {
        if (!device) {
            throw std::invalid_argument("LOD renderer needs a D3D12 device");
        }
        const std::array geometryParameters{
            constants(0, rootDwords<GeometryConstants>, D3D12_SHADER_VISIBILITY_ALL),
            constants(1, rootDwords<TileConstants>, D3D12_SHADER_VISIBILITY_VERTEX)};
        geometryRoot = makeRootSignature(device.Get(), {static_cast<UINT>(geometryParameters.size()),
            geometryParameters.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvCount, 0, 0, 0};
        std::array<D3D12_ROOT_PARAMETER, 2> compositeParameters{};
        compositeParameters[0] = constants(0, rootDwords<CompositeConstants>, D3D12_SHADER_VISIBILITY_PIXEL);
        compositeParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        compositeParameters[1].DescriptorTable = {1, &range};
        compositeParameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        compositeRoot = makeRootSignature(device.Get(), {static_cast<UINT>(compositeParameters.size()),
            compositeParameters.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        srvHeap = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvSlots * kSrvCount,
                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
        srvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        geometryFor(defaultRightHanded);
    }

    void validateSubmission(ID3D12GraphicsCommandList* list, std::uint64_t fence) const {
        if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            throw std::invalid_argument("LOD renderer requires an open direct command list");
        }
        if (fence <= completed || fence < latestSubmission || fence == std::numeric_limits<std::uint64_t>::max()) {
            throw std::invalid_argument("Invalid LOD submission fence");
        }
    }

    void retire(std::uint64_t fence, IUnknown* object) {
        if (fence > completed && object) {
            deferred.push_back({fence, ComPtr<IUnknown>{object}});
        }
    }

    void ensureSurfaces(UINT width, UINT height, std::uint64_t generation) {
        if (surfaces.width == width && surfaces.height == height && surfaces.generation == generation) {
            return;
        }
        auto replacement = makeSurfaces(device.Get(), width, height, colorFormat, generation);
        retire(surfaces.lastUse, surfaces.color.Get());
        retire(surfaces.lastUse, surfaces.reflection.Get());
        retire(surfaces.lastUse, surfaces.depth.Get());
        retire(surfaces.lastUse, surfaces.rtv.Get());
        retire(surfaces.lastUse, surfaces.dsv.Get());
        surfaces = std::move(replacement);
    }

    struct GeometryPipelines {
        ComPtr<ID3D12PipelineState> opaque, water;
    };

    const GeometryPipelines& geometryFor(bool rightHanded) {
        auto& pipelines = geometryPipelines[rightHanded];
        if (!pipelines.opaque) {
            auto opaque = makePipeline(device.Get(), geometryRoot.Get(), colorFormat, false, false, rightHanded);
            auto water = makePipeline(device.Get(), geometryRoot.Get(), colorFormat, false, true, rightHanded);
            pipelines = {std::move(opaque), std::move(water)};
        }
        return pipelines;
    }

    ID3D12PipelineState* compositeFor(DXGI_FORMAT format, DXGI_FORMAT dsv, UINT samples, UINT quality) {
        const auto key = std::tuple{format, dsv, samples, quality}; // A known DSV format selects the HW-depth shader.
        if (const auto found = compositePipelines.find(key); found != compositePipelines.end()) {
            return found->second.Get();
        }
        auto pso = makePipeline(device.Get(), compositeRoot.Get(), format, true, true, false, dsv, samples, quality);
        return compositePipelines.emplace(key, std::move(pso)).first->second.Get();
    }

    D3D12_GPU_DESCRIPTOR_HANDLE writeCompositeSlot(std::uint64_t fence,
        std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> scene, std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> host) {
        const auto slot = nextSrvSlot % kSrvSlots;
        if (srvFences[slot] > completed) {
            throw std::runtime_error("LOD composite descriptor ring is still in flight");
        }
        const auto offset = slot * kSrvCount * srvStep;
        auto handle = srvHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += offset;
        const auto colorSrv = textureSrv(colorFormat);
        const auto depthSrv = textureSrv(DXGI_FORMAT_R32_FLOAT);
        device->CreateShaderResourceView(surfaces.color.Get(), &colorSrv, handle);
        handle.ptr += srvStep;
        device->CreateShaderResourceView(surfaces.depth.Get(), &depthSrv, handle);
        handle.ptr += srvStep;
        if (scene) {
            device->CopyDescriptorsSimple(1, handle, *scene, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device->CreateShaderResourceView(nullptr, &depthSrv, handle);
        }
        handle.ptr += srvStep;
        if (host) {
            device->CopyDescriptorsSimple(1, handle, *host, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device->CreateShaderResourceView(nullptr, &colorSrv, handle);
        }
        handle.ptr += srvStep;
        const auto mask = textureSrv(DXGI_FORMAT_R8_UNORM);
        device->CreateShaderResourceView(surfaces.reflection.Get(), &mask, handle);
        auto gpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += offset;
        srvFences[slot] = fence;
        ++nextSrvSlot;
        return gpu;
    }

    ComPtr<ID3D12Device> device;
    static constexpr DXGI_FORMAT colorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    bool defaultRightHanded;
    ComPtr<ID3D12RootSignature> geometryRoot;
    ComPtr<ID3D12RootSignature> compositeRoot;
    std::array<GeometryPipelines, 2> geometryPipelines;
    std::map<std::tuple<DXGI_FORMAT, DXGI_FORMAT, UINT, UINT>, ComPtr<ID3D12PipelineState>> compositePipelines;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    std::array<std::uint64_t, kSrvSlots> srvFences{};
    UINT srvStep{};
    UINT nextSrvSlot{};
    Surfaces surfaces;
    std::size_t visible{};
    std::unordered_map<lod::TileKey, GpuTile> tiles;
    std::vector<DeferredObject> deferred;
    std::uint64_t latestSubmission{};
    std::uint64_t completed{};
};

LodRendererD3D12::LodRendererD3D12(ID3D12Device* device, RenderMode mode)
    : impl_(std::make_unique<Impl>(device, mode)) {}

LodRendererD3D12::~LodRendererD3D12() = default;

void LodRendererD3D12::uploadTile(ID3D12GraphicsCommandList* list, const lod::TileKey& key,
                                 const lod::TileMesh& mesh, std::uint64_t submissionFence) {
    auto& impl = *impl_;
    impl.validateSubmission(list, submissionFence);
    const auto tileSize = lod::tileBlockSize(key.lod);
    if (mesh.lod != key.lod || mesh.originBlockX != key.tileX * tileSize ||
        mesh.originBlockZ != key.tileZ * tileSize) {
        throw std::invalid_argument("Mesh origin or level does not match its tile");
    }
    const auto opaque = layoutPart(0, mesh.opaqueVertices, mesh.opaqueIndices);
    const auto water = layoutPart(opaque.indexOffset + opaque.indexBytes, mesh.waterVertices, mesh.waterIndices);
    if (opaque.indexBytes == 0 && water.indexBytes == 0) {
        removeTile(key);
        return;
    }
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = water.indexOffset + water.indexBytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto staging = makeResource(impl.device.Get(), D3D12_HEAP_TYPE_UPLOAD, buffer,
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    GpuTile tile;
    tile.buffer = makeResource(impl.device.Get(), D3D12_HEAP_TYPE_DEFAULT, buffer,
                               D3D12_RESOURCE_STATE_COMMON, nullptr);
    tile.originX = mesh.originBlockX;
    tile.originZ = mesh.originBlockZ;
    tile.scale = static_cast<float>(tileSize / static_cast<std::int64_t>(lod::kTileCols));
    tile.minY = std::numeric_limits<std::int16_t>::max();
    tile.maxY = std::numeric_limits<std::int16_t>::min();
    for (const auto* vertices : {&mesh.opaqueVertices, &mesh.waterVertices}) {
        for (const auto& vertex : *vertices) {
            tile.minY = std::min(tile.minY, vertex.y);
            tile.maxY = std::max(tile.maxY, vertex.y);
        }
    }
    tile.lastUse = submissionFence;
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, 0};
    check(staging->Map(0, &readRange, &mapped), "Map tile upload buffer");
    const auto gpu = tile.buffer->GetGPUVirtualAddress();
    tile.opaque = fillPart(static_cast<std::byte*>(mapped), gpu, opaque, mesh.opaqueVertices, mesh.opaqueIndices);
    tile.water = fillPart(static_cast<std::byte*>(mapped), gpu, water, mesh.waterVertices, mesh.waterIndices);
    staging->Unmap(0, nullptr);

    impl.retire(submissionFence, staging.Get());
    if (const auto existing = impl.tiles.find(key); existing != impl.tiles.end()) {
        impl.retire(existing->second.lastUse, existing->second.buffer.Get());
    }
    auto& uploaded = impl.tiles.insert_or_assign(key, std::move(tile)).first->second;
    impl.latestSubmission = submissionFence;
    // A buffer in COMMON is promoted to COPY_DEST on its first copy.
    list->CopyBufferRegion(uploaded.buffer.Get(), 0, staging.Get(), 0, buffer.Width);
    const auto barrier = transition(uploaded.buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    list->ResourceBarrier(1, &barrier);
}

void LodRendererD3D12::removeTile(const lod::TileKey& key) {
    auto& impl = *impl_;
    if (const auto found = impl.tiles.find(key); found != impl.tiles.end()) {
        impl.retire(found->second.lastUse, found->second.buffer.Get());
        impl.tiles.erase(found);
    }
}

std::size_t LodRendererD3D12::lastVisibleTileCount() const noexcept { return impl_->visible; }

std::size_t LodRendererD3D12::tileCount() const noexcept {
    return impl_->tiles.size();
}

void LodRendererD3D12::clearTiles() {
    auto& impl = *impl_;
    for (const auto& [key, tile] : impl.tiles) {
        impl.retire(tile.lastUse, tile.buffer.Get());
    }
    impl.tiles.clear();
}

void LodRendererD3D12::collectCompleted(std::uint64_t completedFence) {
    if (completedFence == std::numeric_limits<std::uint64_t>::max()) {
        throw std::runtime_error("D3D12 fence reported device removal");
    }
    auto& impl = *impl_;
    impl.completed = std::max(impl.completed, completedFence);
    std::erase_if(impl.deferred, [&](const Impl::DeferredObject& item) { return item.fence <= impl.completed; });
}

void LodRendererD3D12::recordLodPass(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                                    const HostFrameAttachments& attachments) {
    auto& impl = *impl_;
    const auto fence = attachments.submissionFence;
    impl.validateSubmission(list, fence);
    const auto [width, height] = viewportExtent(view.viewport);
    const auto finite = [](auto value) { return std::isfinite(value); };
    if (!std::ranges::all_of(view.view, finite) || !std::ranges::all_of(view.lodProjReverseZ, finite) ||
        !std::ranges::all_of(view.cameraPosDouble, finite) || !std::ranges::all_of(view.fogColor, finite) ||
        !std::isfinite(view.fogStart) || !std::isfinite(view.fogEnd) || view.fogEnd <= view.fogStart) {
        throw std::invalid_argument("Invalid LOD frame camera or fog parameters");
    }
    const bool wantsDepth = view.enableDepthCompare || view.clearDepthOnly;
    const bool rightHanded = view.rightHanded.value_or(impl.defaultRightHanded);
    const bool hardwareDepth = wantsDepth && attachments.hostDsv && attachments.hostDsv->ptr != 0;
    auto scene = wantsDepth && !hardwareDepth ? attachments.sceneDepthSrv : std::nullopt;
    if (scene && scene->ptr == 0) {
        scene.reset();
    }
    const bool composite = attachments.rtv.ptr != 0 && (!wantsDepth || scene.has_value() || hardwareDepth);
    const auto hostColor = view.useHostSkyFog && scene && attachments.hostColorSrv &&
        attachments.hostColorSrv->ptr != 0 ? attachments.hostColorSrv : std::nullopt;
    const auto lodProjection = loadMatrix(view.lodProjReverseZ);
    CompositeConstants compositeConstants{};
    if (composite) {
        if (attachments.rtvFormat == DXGI_FORMAT_UNKNOWN) {
            throw std::invalid_argument("Composite pass requires the host RTV format");
        }
        if (attachments.hostSampleCount == 0 || (hardwareDepth &&
            (attachments.hostDsvFormat == DXGI_FORMAT_UNKNOWN || view.sceneDepthIsReverseZ ||
             view.clearDepthOnly || !std::ranges::all_of(view.proj, finite) ||
             !(view.depthEpsilon >= 0.0F) || !std::isfinite(view.depthEpsilon)))) {
            throw std::invalid_argument("Invalid Standard-Z hardware depth attachments or parameters");
        }
        if (scene && (!(view.sceneDepthClearValue >= 0.0F && view.sceneDepthClearValue <= 1.0F) ||
            !(view.depthEpsilon >= 0.0F) || !std::isfinite(view.depthEpsilon) ||
            (!view.clearDepthOnly && !std::ranges::all_of(view.invProj, finite)))) {
            throw std::invalid_argument("Invalid host depth comparison parameters");
        }
        DirectX::XMVECTOR determinant;
        const auto inverse = DirectX::XMMatrixInverse(&determinant, lodProjection);
        compositeConstants.inverseLodProjection = storeMatrix(inverse);
        if (!std::ranges::all_of(compositeConstants.inverseLodProjection, finite)) {
            throw std::invalid_argument("LOD reverse-Z projection is singular");
        }
        compositeConstants.inverseSceneProjection = view.invProj;
        compositeConstants.sceneProjection = view.proj;
        compositeConstants.viewport = {view.viewport.TopLeftX, view.viewport.TopLeftY,
                                       view.viewport.Width, view.viewport.Height};
        compositeConstants.sceneClearValue = view.sceneDepthClearValue;
        compositeConstants.viewEpsilon = view.depthEpsilon;
        compositeConstants.depthFlags = (scene ? kHasSceneDepth : 0U) |
            (view.sceneDepthIsReverseZ ? kSceneReverseZ : 0U) | (view.clearDepthOnly ? kClearDepthOnly : 0U) |
            (rightHanded ? kRightHanded : 0U) | (view.outputSrgbEncode ? kOutputSrgbEncode : 0U) |
            (hostColor ? kUseHostSkyFog : 0U) | (view.flipHostTexturesY ? kFlipHostTexturesY : 0U);
        compositeConstants.fogEnd = view.fogEnd;
        compositeConstants.fogColorStart = {view.fogColor[0], view.fogColor[1], view.fogColor[2], view.fogStart};
        compositeConstants.outputRadianceScale =
            std::isfinite(view.outputRadianceScale) && view.outputRadianceScale >= 0.0F ? view.outputRadianceScale : 1.0F;
    }
    const auto viewProjection = storeMatrix(DirectX::XMMatrixMultiply(loadMatrix(view.view), lodProjection));
    // Row vectors: each clip coordinate is a dot product with a matrix column.
    // D3D requires -w<=x,y<=w and 0<=z<=w. In reverse-Z, z bounds the far
    // side and w-z the near side. The inequalities themselves do not reverse.
    std::array<std::array<float, 4>, 6> clipPlanes{};
    for (std::size_t row = 0; row < 4; ++row) {
        const auto* p = viewProjection.data() + row * 4;
        clipPlanes[0][row] = p[3] + p[0];
        clipPlanes[1][row] = p[3] - p[0];
        clipPlanes[2][row] = p[3] + p[1];
        clipPlanes[3][row] = p[3] - p[1];
        clipPlanes[4][row] = p[2];
        clipPlanes[5][row] = p[3] - p[2];
    }
    const auto& sky = view.skyHorizonColor && std::ranges::all_of(*view.skyHorizonColor, finite)
        ? *view.skyHorizonColor : view.fogColor;
    const GeometryConstants geometry{viewProjection,
        {view.fogColor[0], view.fogColor[1], view.fogColor[2], view.fogStart},
        {view.fogEnd, std::clamp(view.ambientLight, 0.0F, 1.0F), 0, 0},
        {view.sunDirection[0], view.sunDirection[1], view.sunDirection[2],
         std::clamp(view.skyLightScale, 0.12F, 1.0F)}, {sky[0], sky[1], sky[2], 0}};

    impl.ensureSurfaces(width, height, attachments.resourceGeneration);
    const auto& geometryPsos = impl.geometryFor(rightHanded);
    ID3D12PipelineState* compositePso = nullptr;
    struct Draw {
        GpuTile* tile;
        TileConstants constantsForTile;
        double distance;
    };
    std::vector<Draw> draws;
    draws.reserve(impl.tiles.size());
    const auto& camera = view.cameraPosDouble;
    for (auto& [key, tile] : impl.tiles) {
        const auto origin = lod::computeTileOriginRelative(tile.originX, tile.originZ, camera[0], camera[1], camera[2]);
        const auto half = tile.scale * static_cast<float>(lod::kTileCols / 2);
        const auto halfY = (tile.maxY - tile.minY) * 0.5F;
        const std::array center{origin[0] + half, origin[1] + tile.minY + halfY, origin[2] + half};
        if (std::ranges::any_of(clipPlanes, [&](const auto& plane) {
            const auto furthest = plane[3] + plane[0] * center[0] + plane[1] * center[1] + plane[2] * center[2] +
                (std::abs(plane[0]) + std::abs(plane[2])) * half + std::abs(plane[1]) * halfY;
            return furthest < -0.001F * (1.0F + std::abs(plane[0]) + std::abs(plane[1]) + std::abs(plane[2]));
        })) continue;
        const auto distance = std::hypot(static_cast<double>(tile.originX) - camera[0] + half,
                                         static_cast<double>(tile.originZ) - camera[2] + half);
        draws.push_back({&tile, {{origin[0], origin[1], origin[2], tile.scale}}, distance});
    }
    impl.visible = draws.size();
    std::ranges::sort(draws, std::greater<>{}, &Draw::distance);
    D3D12_GPU_DESCRIPTOR_HANDLE compositeTable{};
    if (composite) {
        compositePso = impl.compositeFor(attachments.rtvFormat,
            hardwareDepth ? attachments.hostDsvFormat : DXGI_FORMAT_UNKNOWN,
            attachments.hostSampleCount, attachments.hostSampleQuality);
        compositeTable = impl.writeCompositeSlot(fence, scene, hostColor);
    }

    impl.latestSubmission = fence;
    auto& surfaces = impl.surfaces;
    surfaces.lastUse = fence;
    const auto rtv = surfaces.rtv->GetCPUDescriptorHandleForHeapStart();
    const auto dsv = surfaces.dsv->GetCPUDescriptorHandleForHeapStart();
    const D3D12_VIEWPORT lodViewport{0, 0, view.viewport.Width, view.viewport.Height, 0, 1};
    const D3D12_RECT lodScissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    constexpr std::array<float, 4> clear{};
    if (attachments.restoreBindings) {
        list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    list->RSSetViewports(1, &lodViewport);
    list->RSSetScissorRects(1, &lodScissor);
    list->OMSetRenderTargets(2, &rtv, TRUE, &dsv);
    auto maskRtv = rtv;
    maskRtv.ptr += impl.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    list->ClearRenderTargetView(maskRtv, clear.data(), 0, nullptr);
    list->ClearRenderTargetView(rtv, clear.data(), 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0F, 0, 0, nullptr);
    list->SetGraphicsRootSignature(impl.geometryRoot.Get());
    list->SetGraphicsRoot32BitConstants(0, rootDwords<GeometryConstants>, &geometry, 0);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(geometryPsos.opaque.Get());
    for (auto it = draws.rbegin(); it != draws.rend(); ++it) {
        const auto& draw = *it;
        draw.tile->lastUse = fence;
        drawPart(list, draw.tile->opaque, draw.constantsForTile);
    }
    list->SetPipelineState(geometryPsos.water.Get());
    for (const auto& draw : draws) {
        drawPart(list, draw.tile->water, draw.constantsForTile);
    }

    if (composite) {
        const std::array toSample{
            transition(surfaces.color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            transition(surfaces.reflection.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            transition(surfaces.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
        list->ResourceBarrier(static_cast<UINT>(toSample.size()), toSample.data());
        const D3D12_RECT scissor{static_cast<LONG>(view.viewport.TopLeftX), static_cast<LONG>(view.viewport.TopLeftY),
            static_cast<LONG>(view.viewport.TopLeftX + view.viewport.Width),
            static_cast<LONG>(view.viewport.TopLeftY + view.viewport.Height)};
        list->RSSetViewports(1, &view.viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &attachments.rtv, FALSE, hardwareDepth ? &*attachments.hostDsv : nullptr);
        list->SetPipelineState(compositePso);
        list->SetGraphicsRootSignature(impl.compositeRoot.Get());
        ID3D12DescriptorHeap* heaps[]{impl.srvHeap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRoot32BitConstants(0, rootDwords<CompositeConstants>, &compositeConstants, 0);
        list->SetGraphicsRootDescriptorTable(1, compositeTable);
        list->DrawInstanced(3, 1, 0, 0);
        const std::array toWrite{
            transition(surfaces.color.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(surfaces.reflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(surfaces.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
        list->ResourceBarrier(static_cast<UINT>(toWrite.size()), toWrite.data());
    }
    if (attachments.restoreBindings) {
        attachments.restoreBindings(list, attachments.restoreContext);
    }
}

} // namespace horizon::render
