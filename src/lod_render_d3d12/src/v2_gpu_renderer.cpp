#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"

#include "composite_constants.hpp"
#include "geometry_path.hpp"
#include "history_projection.hpp"
#include "pipeline_cache.hpp"
#include "v2_composite_hwdepth_ps.hpp"
#include "v2_composite_far_ps.hpp"
#include "v2_sun_opaque_ps.hpp"
#include "v2_sun_cutout_ps.hpp"
#include "v2_sun_water_ps.hpp"
#include "v2_sun_shadow_cs.hpp"
#include "v2_atlas_upload_cs.hpp"
#include "v2_atlas_upload_wide_cs.hpp"
#include "v2_composite_ps.hpp"
#include "lod_composite_vs.hpp"
#include "lod_composite_far_vs.hpp"
#include "v2_hiz_copy_cs.hpp"
#include "v2_hiz_capture_cs.hpp"
#include "v2_hiz_capture_half_cs.hpp"
#include "v2_hiz_filter_cs.hpp"
#include "v2_hiz_reduce_cs.hpp"
#include "v2_hierarchy_prep_cs.hpp"
#include "v2_hierarchy_step_cs.hpp"
#include "v2_quad_arke_alpha_ps.hpp"
#include "v2_quad_arke_cutout_ps.hpp"
#include "v2_quad_arke_edge_ps.hpp"
#include "v2_quad_arke_opaque_ps.hpp"
#include "v2_quad_arke_ms.hpp"
#include "v2_quad_arke_radial_ms.hpp"
#include "v2_quad_arke_radial_vs.hpp"
#include "v2_quad_arke_vs.hpp"
#include "v2_arke_occlusion_vs.hpp"
#include "v2_arke_occlusion_ps.hpp"
#include "v2_quad_cutout_ps.hpp"
#include "v2_quad_opaque_ps.hpp"
#include "v2_quad_shaderpack_cutout_ps.hpp"
#include "v2_quad_shaderpack_opaque_ps.hpp"
#include "v2_quad_shaderpack_edge_ps.hpp"
#include "v2_quad_shaderpack_water_ps.hpp"
#include "v2_quad_translucent_ps.hpp"
#include "v2_quad_vs.hpp"
#include "v2_quad_as.hpp"
#include "v2_quad_ms.hpp"
#include "v2_quad_water_ps.hpp"
#include "v2_mesh_dispatch_cs.hpp"
#include "v2_select_cull_cs.hpp"
#include "v2_select_phase1_cs.hpp"

#include <DirectXMath.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace horizon::render::v2 {

namespace detail {

// 实页即使已知为空，也按空间键否决同一区域的预测页，不依赖四边形数据。
[[nodiscard]] bool realNodeBlocksPrediction(lod::v2::NodeKey predicted, lod::v2::NodeKey real) noexcept {
    if (predicted.worldHash != real.worldHash || predicted.dimension != real.dimension) return false;
    while (predicted.lod < real.lod) predicted = lod::v2::parentOf(predicted);
    while (real.lod < predicted.lod) real = lod::v2::parentOf(real);
    return predicted == real;
}

} // namespace detail

namespace {

using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace lod::v2;

constexpr std::uint64_t kQuadBytes = sizeof(CompactQuad); // 8 bytes
constexpr std::uint64_t kPageBytes = 4ULL * 1024ULL * 1024ULL; // 4 MiB logical page
constexpr std::uint64_t kMiB = 1ULL << 20;
constexpr std::uint64_t kInitialMegaBytes = 8 * kMiB;
constexpr std::uint64_t kMaxMegaBufferBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB single raw SRV cap
constexpr UINT kHiZViews = 14; // A half-size 16384px D3D12 texture has at most 14 mips.
enum class DepthView : UINT {
    HiZMip0,
    HistoryUav = kHiZViews,
    HiZ,
    LodDepth,
    History,
    LodColor,
    TranslucentDepth,
    SunMask,
    SunShadow,
    SunShadowUav,
    Count,
};

enum class StaticView : UINT {
    ArgOpaque, ArgCutout, ArgWater, ArgTranslucent, CountsUav, Requests, CullStats,
    HystUav0, HystUav1, DrawMetaUav, Mega, Style, AtlasMeta, DrawMeta,
    HystSrv0, HystSrv1, HystClear0, HystClear1, NullDrawArgs,
    DummyFloat, DummyHalf, DummyRgba, NullRg, NullFloat, NullR8, NullHalfUav, NullFloatUav,
    Zero, CountsSrv, NullRaw, HierCountersUav, HierCountersSrv,
    Nodes, Cluster, ChildRanges, ChildSlots, Queue0, Queue1, CandidateUav, CandidateSrv,
    Count,
};

constexpr UINT slot(DepthView v) noexcept { return static_cast<UINT>(v); }
constexpr UINT slot(StaticView v) noexcept { return static_cast<UINT>(v); }
static_assert(slot(DepthView::HistoryUav) == slot(DepthView::HiZMip0) + kHiZViews);
static_assert(slot(StaticView::CullStats) == slot(StaticView::ArgOpaque) + 6);
static_assert(slot(StaticView::CullStats) == slot(StaticView::CountsUav) + 2);
static_assert(slot(StaticView::DrawMeta) == slot(StaticView::Mega) + 3);
static_assert(slot(StaticView::ChildSlots) == slot(StaticView::ChildRanges) + 1);
static_assert(slot(StaticView::CandidateUav) == slot(StaticView::Queue0) + 2);
static_assert(slot(StaticView::HystSrv1) == slot(StaticView::HystSrv0) + 1);
static_assert(slot(StaticView::HystUav1) == slot(StaticView::HystUav0) + 1);
static_assert(slot(StaticView::HystClear1) == slot(StaticView::HystClear0) + 1);
constexpr UINT kAtlasPageCount = 32; // Full one-based 16-bit face ID range.
constexpr UINT kAtlasPageSlices = 2048;
constexpr UINT kMaxDescriptorsPerFrame = 384;
constexpr UINT kTotalSrvHeapSize = kFrameRingCount * kMaxDescriptorsPerFrame;
constexpr UINT kInitialIndirectPerChannel = 65536;
constexpr UINT kMaxIndirectPerChannel = 262144;
// 与 CSMeshDispatch 一致：8 个原始计数，后接每桶一条 DispatchMesh 和有效区间数。
constexpr UINT kDrawBins = 8;
constexpr UINT kDrawCountBytes = kDrawBins * sizeof(UINT);
constexpr UINT kDispatchStride = sizeof(D3D12_DISPATCH_MESH_ARGUMENTS) + sizeof(UINT);
constexpr UINT kDrawBufferBytes = kDrawCountBytes + kDrawBins * kDispatchStride;
static_assert(kDispatchStride == 16 && kDrawBufferBytes == 160);
static_assert(kMaxMegaBufferBytes / kQuadBytes <= 32ULL * (1ULL << 22)); // 每组 32 个四边形，DispatchMesh 总组数上限。
constexpr UINT kMaxPageMissRequests = 512;
constexpr UINT kFocusedPageMissRequests = 256;
constexpr UINT kCenterPageMissRequests = 160;
constexpr float kScopedProjectionScale = 5.5F;
constexpr UINT kTimestampCount = 5; // start, after Hi-Z/uploads, cull, geometry and composite

void check(HRESULT hr, std::string_view op) {
    if (FAILED(hr)) {
        throw std::runtime_error(std::format("V2GpuRenderer {} failed (0x{:08X})", op, static_cast<std::uint32_t>(hr)));
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                                  UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, subresource, before, after};
    return b;
}

ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, std::uint64_t bytes,
                                  D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE,
                                  bool allowOutOfMemory = false) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = std::max<std::uint64_t>(bytes, 256);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    // D3D12 buffers on DEFAULT heap always start in COMMON and implicitly promote on first use.
    const auto initialState = (heapType == D3D12_HEAP_TYPE_DEFAULT) ? D3D12_RESOURCE_STATE_COMMON : state;
    ComPtr<ID3D12Resource> res;
    const auto result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr,
                                                        IID_PPV_ARGS(res.GetAddressOf()));
    if (allowOutOfMemory && result == E_OUTOFMEMORY) return {};
    check(result, "CreateBuffer");
    return res;
}

ComPtr<ID3D12Resource> makeTexture2D(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
                                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                     const D3D12_CLEAR_VALUE* clear = nullptr, UINT mips = 1, UINT slices = 1) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = std::max(width, 1U);
    desc.Height = std::max(height, 1U);
    desc.DepthOrArraySize = static_cast<UINT16>(slices);
    desc.MipLevels = static_cast<UINT16>(std::max(mips, 1U));
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> res;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                          IID_PPV_ARGS(res.GetAddressOf())), "CreateTexture2D");
    return res;
}

ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
                                      D3D12_DESCRIPTOR_HEAP_FLAGS flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = flags;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())), "CreateDescriptorHeap");
    return heap;
}

ComPtr<ID3D12RootSignature> makeRootSig(ID3D12Device* device, const D3D12_ROOT_SIGNATURE_DESC& desc) {
    ComPtr<ID3DBlob> sig, err;
    const HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                   sig.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) && err) {
        throw std::runtime_error(static_cast<const char*>(err->GetBufferPointer()));
    }
    check(hr, "SerializeRootSignature");
    ComPtr<ID3D12RootSignature> root;
    check(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                      IID_PPV_ARGS(root.GetAddressOf())), "CreateRootSignature");
    return root;
}

XMMATRIX loadMatrix(const Matrix4& src) {
    XMFLOAT4X4 m;
    std::memcpy(m.m, src.data(), sizeof(m.m));
    return XMLoadFloat4x4(&m);
}

Matrix4 storeMatrix(const XMMATRIX& src) {
    Matrix4 dst;
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, src);
    std::memcpy(dst.data(), m.m, sizeof(m.m));
    return dst;
}

// Cover the incoming screen edges even when the shaderpack sample and the
// recorded pass are separated by a frame of camera rotation. Both projections
// are camera-relative; translating the eye must not change the angular margin.
std::array<float,2> legacyShaderpackGuard(const FrameViewContext& view, const Matrix4* previousView) {
    std::array<float,2> extent{1.06F, 1.06F};
    if (previousView) {
        auto previousRotation = loadMatrix(*previousView);
        previousRotation.r[3] = XMVectorSet(0,0,0,1);
        const auto fromPrevious = XMMatrixTranspose(previousRotation) * loadMatrix(view.view);
        const auto proj = loadMatrix(view.lodProjReverseZ);
        const auto invProj = XMMatrixInverse(nullptr,proj);
        for (float x : {-1.0F,1.0F}) for (float y : {-1.0F,1.0F}) {
            const auto ray = XMVector3TransformCoord(XMVectorSet(x,y,0.5F,1.0F),invProj);
            const auto rotated = XMVector3TransformNormal(ray,fromPrevious);
            XMFLOAT4 clip;
            XMStoreFloat4(&clip,XMVector4Transform(XMVectorSetW(rotated,0.0F),proj));
            const auto w = std::max(0.0001F,clip.w);
            extent[0] = std::max(extent[0],0.04F+std::abs(clip.x)/w);
            extent[1] = std::max(extent[1],0.04F+std::abs(clip.y)/w);
        }
    }
    return {1.0F/std::min(extent[0],1.6F),1.0F/std::min(extent[1],1.6F)};
}

struct VoxyGuard {
    // Extra NDC beyond left, right, bottom and top. Retain two intervals to cover
    // a duplicate host pose, a missed sample or a mouse direction reversal.
    using Margins = std::array<float,4>;
    std::array<Margins,2> recent{};
    std::uint64_t identity{};

    void apply(Matrix4& projection, const FrameViewContext& view, const Matrix4* previous) {
        const auto proj = loadMatrix(projection);
        const auto rotation = [](const Matrix4& m) {
            auto r = loadMatrix(m);
            r.r[3] = XMVectorSet(0,0,0,1);
            return r;
        };
        Margins current{};
        const auto include = [&](const Matrix4* pose, bool incoming) {
            if (!pose) return;
            const auto from = rotation(*pose), to = rotation(view.view);
            // Ignore translation and roundoff on a still camera.
            bool moved{};
            for (unsigned c=0; c<3; ++c) for (unsigned r=0; r<3; ++r)
                moved |= std::abs((*pose)[4*r+c]-view.view[4*r+c]) > 1e-5F;
            if (!moved) return;
            const auto relative = XMMatrixTranspose(from)*to;
            const auto invProj = XMMatrixInverse(nullptr,proj);
            float maxOvershoot = 0.0F;
            Margins overshoots{};
            for (float x : {-1.0F,1.0F}) for (float y : {-1.0F,1.0F}) {
                const auto ray = XMVector3TransformCoord(XMVectorSet(x,y,0.5F,1),invProj);
                for (bool reverse : {false,true}) {
                    const auto rotated = XMVector3TransformNormal(ray,reverse ? XMMatrixTranspose(relative) : relative);
                    XMFLOAT4 p;
                    XMStoreFloat4(&p,XMVector4Transform(XMVectorSetW(rotated,0),proj));
                    const float w = std::max(0.0001F,p.w);
                    const Margins sides{-p.x/w,p.x/w,-p.y/w,p.y/w};
                    const float gain = incoming && !reverse ? 1.15F : 1.04F;
                    for (unsigned i=0; i<4; ++i) {
                        const float over = std::max(0.0F,sides[i]-1.0F);
                        maxOvershoot = std::max(maxOvershoot,over);
                        overshoots[i] = std::max(overshoots[i],gain*over);
                    }
                }
            }
            // Scale the additive guard floor with angular velocity so gentle pans stay sharp while fast turns keep full 6% margin.
            const float basePad = std::min(0.06F, 0.015F + 0.45F * maxOvershoot);
            for (unsigned i=0; i<4; ++i) {
                current[i] = std::max(current[i], basePad + overshoots[i]);
            }
        };
        include(previous,false);
        if (view.shaderpackReferenceView) include(&*view.shaderpackReferenceView,true);
        Margins guard{};
        for (unsigned i=0; i<4; ++i)
            guard[i] = std::min(5.0F,std::max({current[i], recent[0][i], recent[1][i]*0.5F,
                                                view.shaderpackUncertainView ? 0.06F : 0.0F}));
        recent[1] = recent[0];
        recent[0] = current;
        // Map the whole off-centre interval [-1-low,1+high] back to clip [-w,w].
        for (unsigned c=0; c<2; ++c) {
            const float low = guard[2*c], high = guard[2*c+1];
            if (low == 0 && high == 0) continue;
            const float scale = 2.0F/(2.0F+low+high), offset = 0.5F*(low-high)*scale;
            for (unsigned r=0; r<4; ++r)
                projection[4*r+c] = scale*projection[4*r+c] + offset*projection[4*r+3];
        }
    }
};

// Extract 6 inward-pointing normalized frustum planes for row-vector mul(v, viewProj) with D3D Z in [0, 1].
// Reverse-Z only swaps what 0 and w mean, so the six clip inequalities are identical; no mode flag is needed.
std::array<std::array<float, 4>, 6> extractFrustumPlanes(const Matrix4& vp) {
    // Row-major Matrix4: element (r, c) is vp[r*4 + c].
    // Column c of VP is (vp[c], vp[4+c], vp[8+c], vp[12+c]).
    const auto col = [&](int c) -> std::array<float, 4> {
        return {vp[c], vp[4 + c], vp[8 + c], vp[12 + c]};
    };
    const auto c0 = col(0), c1 = col(1), c2 = col(2), c3 = col(3);
    const auto norm = [](std::array<float, 4> p) {
        const float len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (len > 1e-8F) {
            for (float& x : p) x /= len;
        }
        return p;
    };
    const auto add = [&](const auto& a, const auto& b) {
        return norm({a[0] + b[0], a[1] + b[1], a[2] + b[2], a[3] + b[3]});
    };
    const auto sub = [&](const auto& a, const auto& b) {
        return norm({a[0] - b[0], a[1] - b[1], a[2] - b[2], a[3] - b[3]});
    };
    // D3D clip volume: -w <= x <= w, -w <= y <= w, 0 <= z <= w.
    return {
        add(c3, c0), // Left:   x + w >= 0
        sub(c3, c0), // Right:  w - x >= 0
        add(c3, c1), // Bottom: y + w >= 0
        sub(c3, c1), // Top:    w - y >= 0
        norm(c2),    // Z >= 0 (far in reverse-Z, near in standard-Z)
        sub(c3, c2), // Z <= w (near in reverse-Z, far in standard-Z)
    };
}

// GPU struct mirrors (must match HLSL shaders byte-for-byte).
struct GpuNodeRecord {
    std::array<std::int32_t, 4> originBlockAndLod{}; // xyz = world origin in blocks, w = lod (0..9)
    std::array<std::uint32_t, 4> boundsAndRanges{};  // x = minX|(minY<<8)|(minZ<<16), y = maxX|(maxY<<8)|(maxZ<<16), z = rangeOffset, w = stylePaletteBytes
    std::array<std::uint32_t, 4> channelOffsets{};
    std::array<std::uint32_t, 4> channelCounts{};
    std::array<std::uint32_t, 4> hierarchy{};
};
static_assert(sizeof(GpuNodeRecord) == 80);

struct GpuDrawMeta {
    std::uint32_t nodeSlot{};
    std::uint32_t firstQuad{};
    std::uint32_t quadCount{};
};
static_assert(sizeof(GpuDrawMeta) == 12);
static_assert(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) == 20);

struct GpuPageMissRequest {
    std::uint32_t nodeSlot{};
    std::uint32_t missingChildMask{};
    std::uint32_t priorityBits{};
    std::uint32_t worldEpochLow{};
};
static_assert(sizeof(GpuPageMissRequest) == 16);

struct GpuCullStats {
    std::uint32_t candidateNodes{};
    std::uint32_t frustumCulled{};
    std::uint32_t lodSkipped{};
    std::uint32_t hiZCulled{};
    std::uint32_t drawnNodes{};
    std::uint32_t pageMissCount{};
    std::array<std::uint32_t, 4> indirectDraws{};
    std::array<std::uint32_t, 4> drawnQuads{};
    std::array<std::uint32_t, 10> selectedNodesByLod{};
    std::array<std::uint32_t, 2> selectedKeyFingerprint{};
    std::uint32_t watchedFlags{}, watchedChildren{}, focusedMissCount{}, centerMissCount{};
    std::uint32_t hierarchyLodPruned{};
};
static_assert(sizeof(GpuCullStats) == 124);

struct alignas(256) CullConstants {
    Matrix4 hiZViewProj{};
    Matrix4 legacyClipViewProj{};
    std::array<std::array<float, 4>, 6> frustumPlanes{};
    std::array<float, 4> hiZSize{};
    std::array<float, 4> lodParams{};
    std::array<std::uint32_t, 4> configFlags{};
    std::array<std::uint32_t, 4> limits{};
    std::array<std::int32_t, 4> cameraBlockAndFlags{};
    std::array<float, 4> cameraFracAndFocal{};
    std::array<float, 4> detailParams{};
    std::uint32_t requestWindowStart{};
    std::uint32_t requestWindowSize{};
    std::uint32_t waitForFineCoverage{};
    std::uint32_t squareTerrainRadius{};
    std::uint32_t traceSelectedKeys{}, focusedRequestLimit{};
    std::uint32_t centerRequestLimit{}, _pad{};
    std::array<float, 4> crosshairRay{};
    float nativeTerrainDistance{};
};
static_assert(sizeof(CullConstants) == 512);

struct alignas(256) DrawFrameConstants {
    Matrix4 viewProjection{};
    std::array<float, 4> fogColorStart{};
    std::array<float, 4> fogEndPadding{};
    std::array<float, 4> sunAndSkyLight{};
    std::array<float, 3> reflectionSky{};
    std::uint32_t animationTick{};
    float displayBrightness{0.5F};
    float shaderpackRadius{};
    float aoStrength{kStandardAoStrength};
    std::uint32_t renderFlags{};
    std::array<float, 4> skyLightColor{}, sunriseColor{}, cameraPhase{};
    std::array<std::int32_t, 4> cameraBlock{};
    std::array<float, 4> cameraFrac{};
    std::array<float, 4> lightingTint{1.0F, 1.0F, 1.0F, 0.0F};
    std::array<float, 4> lightingSunAndIrradiance{0.33F, 0.30F, 0.25F, 1.0F};
};
static_assert(sizeof(DrawFrameConstants) == 256);
static_assert(offsetof(DrawFrameConstants, aoStrength) == 136);
static_assert(offsetof(DrawFrameConstants, renderFlags) == 140);
static_assert(offsetof(DrawFrameConstants, skyLightColor) == 144);
static_assert(offsetof(DrawFrameConstants, sunriseColor) == 160);
static_assert(offsetof(DrawFrameConstants, cameraPhase) == 176);
static_assert(offsetof(DrawFrameConstants, cameraBlock) == 192);
static_assert(offsetof(DrawFrameConstants, cameraFrac) == 208);
static_assert(offsetof(DrawFrameConstants, lightingTint) == 224);
static_assert(offsetof(DrawFrameConstants, lightingSunAndIrradiance) == 240);
static_assert(DrawFrameConstants{}.aoStrength == kStandardAoStrength);

constexpr std::size_t kPackHeaderOffset =
    (sizeof(CullConstants) + sizeof(DrawFrameConstants) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
    ~(std::size_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);

constexpr std::size_t kCompositeOffset = kPackHeaderOffset + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
constexpr std::size_t kCompositeStride = (sizeof(CompositeConstants) + 255u) & ~std::size_t{255};
constexpr std::size_t kCullPhase2Offset = kCompositeOffset + 2 * kCompositeStride;
static_assert(kCompositeOffset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0);
static_assert(kCullPhase2Offset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0);

constexpr std::uint32_t kCompHasSceneDepth = 1;
constexpr std::uint32_t kCompSceneReverseZ = 2;
constexpr std::uint32_t kCompClearDepthOnly = 4;
constexpr std::uint32_t kCompRightHanded = 8;
constexpr std::uint32_t kCompOutputSrgbEncode = 16;
constexpr std::uint32_t kCompUseHostSkyFog = 32;
constexpr std::uint32_t kCompFlipHostTexturesY = 64;
constexpr std::uint32_t kCompClassicSkyRemainder = 128;
constexpr std::uint32_t kCompDisableNativeEdgeBlend = 65536;
constexpr std::uint32_t kCompOutputHdr10 = 256;
constexpr std::uint32_t kCompHostSkySrgb = 512;
constexpr std::uint32_t kCompScaledSceneDepth = 1024;
constexpr std::uint32_t kCompShadedFogBand = 2048;
constexpr std::uint32_t kCompDisableDetailSharpen = 4096;
constexpr std::uint32_t kCompDisableWaterReflection = 8192;
constexpr std::uint32_t kCompNoWaterLayers = 16384;
constexpr std::uint32_t kCompNoTransparentDepth = 32768;
constexpr std::uint32_t kDisableTwoTap = 1;
constexpr std::uint32_t kSimpleWater = 2;
constexpr std::uint32_t kHostAerial = 4;
constexpr std::uint32_t kDeferredLighting = 8;
constexpr std::uint32_t kLiveFog = 16;
constexpr std::uint32_t kAniso4x = 32;
constexpr std::uint32_t kUltraWater = 64;
constexpr std::uint32_t kMicroDetail = 128;
constexpr std::uint32_t kShaderpackMaterialIds = 256;
constexpr std::uint32_t kShaderpackDualLayers = 512;
constexpr std::uint32_t kArkeJitter = 1024;
constexpr UINT kDrawDescriptors = 5 + kAtlasPageCount + 3; // t37 抖动，t38 遮挡，t39 网格派发参数。

struct FreeSpan {
    std::uint32_t offsetQuads{};
    std::uint32_t countQuads{};
};

struct RetiredSpan {
    std::uint32_t offsetQuads{};
    std::uint32_t countQuads{};
    std::uint64_t fence{};
};

struct DeferredResource {
    ComPtr<ID3D12Resource> resource;
    std::uint64_t fence{};
};

// Virtual branches connect resident descendants through evicted intermediate levels.
struct SpatialLink {
    SpatialLink* parent{};
    std::array<SpatialLink*,8> children{};
    UINT slot{UINT_MAX};
    std::uint8_t octant{};
};

struct ResidentNode {
    SpatialLink* link{};
    std::array<std::int64_t,3> origin{};
    UINT keyHash{};
    NodeKey key{};
    std::uint64_t revision{};
    std::uint8_t childMask{};
    std::uint8_t readyMask{};
    bool knownEmpty{};
    bool enclosedSolid{};
    bool airWithUnknown{};
    bool hasUnobservedBoundary{};
    bool faceBucketed{};
    bool clustered{};
    std::uint8_t faceOctants{0xff};
    std::uint8_t uncertainOctants{};
    bool active{};
    std::uint32_t gpuSlot{};
    std::uint32_t rangeOffset{UINT_MAX};
    std::uint32_t rangeCount{};
    std::array<std::int8_t, 3> minCell{0, 0, 0};
    std::array<std::int8_t, 3> maxCell{32, 32, 32};
    std::uint32_t quadOffset{};
    std::uint32_t quadCapacity{};
    std::uint32_t allocationSlots{};
    std::array<std::uint32_t, kChannelCount> channelOffsets{};
    std::array<std::uint32_t, kChannelCount> channelCounts{};
    std::array<UINT, kChannelCount> drawBudget{};
};

// These are the only view/option inputs baked into a node record. Normal
// camera rotations change GPU frustum planes but not radial screen error.
struct RecordInputs {
    std::array<double,3> eye;
    Matrix4 legacyClip;
    float focalLengthPx, screenErrorScale, subdivide, coarsen, blockDetailDistance;
    bool legacyError, traceKeys;
    std::optional<std::array<std::int32_t,5>> watched;
    bool operator==(const RecordInputs&) const = default;
};

// A menu change can withdraw an opaque parent even when the camera is stationary.
struct HistoryCut {
    float terrainRadius, maxRadius, subdivide, coarsen, detailDistance, innerNativeRelax, retainedFocalScaleSq;
    bool waitForFineCoverage, projectedError;
    bool operator==(const HistoryCut&) const = default;
};

struct FrameReadbackSlot {
    ComPtr<ID3D12Resource> timingReadback, timingSource;
    std::uint64_t timingIdentity{};
    ComPtr<ID3D12Resource> statsReadback;
    ComPtr<ID3D12Resource> requestsReadback;
    ComPtr<ID3D12Resource> timestampReadback;
    ComPtr<ID3D12Resource> cbUpload;
    std::uint8_t* cbMapped{};
    void* statsMapped{};
    void* requestsMapped{};
    void* timestampsMapped{};
    void* timingMapped{};
    std::uint64_t fence{};
    std::int64_t epoch{}, depthCameraQpc{}, latestCameraQpc{};
    std::array<double, 3> cameraPosition{};
    std::vector<NodeKey> clearedSlotKeys; // Populated only if clearNodes() runs while readbacks are in flight.
    bool hasPendingReadback{};
    detail::GeometryPath geometryPath{};
    bool usedOpaqueHistory{}, usedTwoPhaseHiZ{};
    bool hasTimestamps{};
    bool traceSelectedKeys{}, retainCaptureStats{};
    std::uint32_t focusedRequestLimit{}, centerRequestLimit{};
    std::optional<std::array<std::int32_t, 5>> watchedNode;
};

struct Surfaces {
    UINT width{};
    UINT height{};
    UINT hiZMips{};
    ComPtr<ID3D12Resource> lodColor;
    ComPtr<ID3D12Resource> lodDepth;
    ComPtr<ID3D12Resource> opaqueHistoryHalf; // Half-res RG32F (minD, maxD) built directly from lodDepth after Opaque.
    ComPtr<ID3D12Resource> translucentDepth;
    ComPtr<ID3D12Resource> sunMask; // R8: zero for sky/water, positive for an opaque caster
    D3D12_RESOURCE_STATES sunMaskState{D3D12_RESOURCE_STATE_RENDER_TARGET};
    ComPtr<ID3D12Resource> sunShadowHalf; // Half-res R8_UNORM sun occlusion buffer
    D3D12_RESOURCE_STATES sunShadowHalfState{D3D12_RESOURCE_STATE_COMMON};
    ComPtr<ID3D12Resource> hiZ;
    D3D12_RESOURCE_STATES lodColorState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES lodDepthState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES opaqueHistoryHalfState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES translucentDepthState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES hiZState{};
    UINT baseWidth{}, baseHeight{};
    std::array<UINT, 2> tailGroups{};
    // [0..kHiZViews-1]=mip UAVs, [kHiZViews]=half UAV, [+1]=hiZ SRV, [+2]=lodDepth SRV, [+3]=half SRV,
    // [+4]=lodColor SRV, [+5]=translucentDepth SRV, [+6]=sunMask SRV, [+7]=sunShadowHalf SRV, [+8]=sunShadowHalf UAV
    ComPtr<ID3D12DescriptorHeap> depthViews;
};

std::uint64_t graphicsPipelineHash() {
    // Bump the schema when a PSO description or graphics root signature changes.
    static const auto hash = [] {
        const std::array<std::span<const unsigned char>, 29> shaders{
            horizon_v2_composite_hwdepth_ps,
            horizon_v2_composite_far_ps,
            horizon_v2_sun_opaque_ps,
            horizon_v2_sun_cutout_ps,
            horizon_v2_sun_water_ps,
            horizon_v2_composite_ps,
            horizon_lod_composite_vs,
            horizon_lod_composite_far_vs,
            horizon_v2_quad_arke_alpha_ps,
            horizon_v2_quad_arke_cutout_ps,
            horizon_v2_quad_arke_edge_ps,
            horizon_v2_quad_arke_opaque_ps,
            horizon_v2_quad_arke_ms,
            horizon_v2_quad_arke_radial_ms,
            horizon_v2_quad_arke_radial_vs,
            horizon_v2_quad_arke_vs,
            horizon_v2_arke_occlusion_vs,
            horizon_v2_arke_occlusion_ps,
            horizon_v2_quad_cutout_ps,
            horizon_v2_quad_opaque_ps,
            horizon_v2_quad_shaderpack_cutout_ps,
            horizon_v2_quad_shaderpack_opaque_ps,
            horizon_v2_quad_shaderpack_edge_ps,
            horizon_v2_quad_shaderpack_water_ps,
            horizon_v2_quad_translucent_ps,
            horizon_v2_quad_vs,
            horizon_v2_quad_as,
            horizon_v2_quad_ms,
            horizon_v2_quad_water_ps,
        };
        std::uint64_t value = 2;
        for (const auto shader : shaders) value = detail::pipelineHash(shader, value);
        return value;
    }();
    return hash;
}

struct CompositePsoKey {
    DXGI_FORMAT rtvFormat{};
    DXGI_FORMAT dsvFormat{};
    UINT sampleCount{1};
    UINT sampleQuality{};
    bool farDepthOnly{};
    bool operator==(const CompositePsoKey&) const = default;
    bool operator<(const CompositePsoKey& o) const noexcept {
        return std::tie(rtvFormat, dsvFormat, sampleCount, sampleQuality, farDepthOnly) <
               std::tie(o.rtvFormat, o.dsvFormat, o.sampleCount, o.sampleQuality, o.farDepthOnly);
    }
};

} // namespace

struct V2GpuRenderer::Impl {
    Impl(ID3D12Device* dev, RenderMode modeVal, std::uint64_t initialPoolBytes)
        : device(dev), mode(modeVal) {
        if (!device) throw std::invalid_argument("V2GpuRenderer requires a valid ID3D12Device");
        srvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        srvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTotalSrvHeapSize,
                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
        staticCpuViews = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slot(StaticView::Count));
        rtvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3);
        dsvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);

        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&budgetAdapter));
        pipelineCache.open(device, budgetAdapter.Get(), graphicsPipelineHash());
        createPipelines();
        createStaticDummies();

        const std::uint64_t alignedPool = std::clamp<std::uint64_t>(
            ((initialPoolBytes + kPageBytes - 1) / kPageBytes) * kPageBytes,
            kPageBytes, kMaxMegaBufferBytes);
        initMegaBuffer(alignedPool);
        initGpuBuffers();
        initFixedStaticViews();

        // Initialize fallback style table (entry 0).
        styleDirty = true;

        // Initialize query heap for GPU timing.
        D3D12_QUERY_HEAP_DESC qdesc{};
        qdesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qdesc.Count = kTimestampCount * kFrameRingCount;
        if (SUCCEEDED(device->CreateQueryHeap(&qdesc, IID_PPV_ARGS(timestampHeap.GetAddressOf())))) {
            timestampsSupported = true;
        }

        // Initialize frame ring readbacks & constant upload buffers.
        for (UINT i = 0; i < kFrameRingCount; ++i) {
            auto& slot = frames[i];
            slot.statsReadback = makeBuffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(GpuCullStats),
                                            D3D12_RESOURCE_STATE_COPY_DEST);
            slot.requestsReadback = makeBuffer(device, D3D12_HEAP_TYPE_READBACK,
                                               sizeof(GpuPageMissRequest) * kMaxPageMissRequests,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
            slot.timestampReadback = makeBuffer(device, D3D12_HEAP_TYPE_READBACK,
                                                sizeof(std::uint64_t) * kTimestampCount,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
            check(slot.statsReadback->Map(0, nullptr, &slot.statsMapped), "Map cull stats");
            check(slot.requestsReadback->Map(0, nullptr, &slot.requestsMapped), "Map page requests");
            check(slot.timestampReadback->Map(0, nullptr, &slot.timestampsMapped), "Map timestamps");
            slot.cbUpload = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD,
                                       kCullPhase2Offset + sizeof(CullConstants),
                                       D3D12_RESOURCE_STATE_GENERIC_READ);
            check(slot.cbUpload->Map(0, nullptr, reinterpret_cast<void**>(&slot.cbMapped)), "Map frame CB");
        }


        refreshBudget(nullptr);
    }

    ~Impl() {
        if (tileFence && tileSerial && tileFence->GetCompletedValue() < tileSerial)
            tileFence->SetEventOnCompletion(tileSerial, nullptr);
        for (auto& slot : frames) {
            if (slot.cbUpload && slot.cbMapped) {
                slot.cbUpload->Unmap(0, nullptr);
                slot.cbMapped = nullptr;
            }
        }
    }

    void createPipelines() {
        // 1. Hi-Z Root Signature & PSOs
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
            D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kHiZViews + 1, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = {0, 0, 9};
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {1, &srvRange};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = {1, &uavRange};
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hiZRoot = makeRootSig(device, {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                                           D3D12_ROOT_SIGNATURE_FLAG_NONE});

            D3D12_COMPUTE_PIPELINE_STATE_DESC copyDesc{};
            copyDesc.pRootSignature = hiZRoot.Get();
            copyDesc.CS = {horizon_v2_hiz_copy_cs, sizeof(horizon_v2_hiz_copy_cs)};
            check(device->CreateComputePipelineState(&copyDesc, IID_PPV_ARGS(hiZCopyPso.GetAddressOf())), "HiZCopyPSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC capDesc{};
            capDesc.pRootSignature = hiZRoot.Get();
            capDesc.CS = {horizon_v2_hiz_capture_cs, sizeof(horizon_v2_hiz_capture_cs)};
            check(device->CreateComputePipelineState(&capDesc, IID_PPV_ARGS(hiZCapturePso.GetAddressOf())), "HiZCapturePSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC capHalfDesc{};
            capHalfDesc.pRootSignature = hiZRoot.Get();
            capHalfDesc.CS = {horizon_v2_hiz_capture_half_cs, sizeof(horizon_v2_hiz_capture_half_cs)};
            check(device->CreateComputePipelineState(&capHalfDesc, IID_PPV_ARGS(hiZCaptureHalfPso.GetAddressOf())), "HiZCaptureHalfPSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC filtDesc{};
            filtDesc.pRootSignature = hiZRoot.Get();
            filtDesc.CS = {horizon_v2_hiz_filter_cs, sizeof(horizon_v2_hiz_filter_cs)};
            check(device->CreateComputePipelineState(&filtDesc, IID_PPV_ARGS(hiZFilterPso.GetAddressOf())), "HiZFilterPSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC redDesc{};
            redDesc.pRootSignature = hiZRoot.Get();
            redDesc.CS = {horizon_v2_hiz_reduce_cs, sizeof(horizon_v2_hiz_reduce_cs)};
            check(device->CreateComputePipelineState(&redDesc, IID_PPV_ARGS(hiZReducePso.GetAddressOf())), "HiZReducePSO");
        }

        // 2. Select & Cull Root Signature & PSO + Top-Down Hierarchy Traversal PSOs & DispatchIndirect Sig
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6u, 0, 0, 0};
            D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 9u, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = {0, 0};
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {1, &srvRange};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = {1, &uavRange};
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            selectRoot = makeRootSig(device, {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                                              D3D12_ROOT_SIGNATURE_FLAG_NONE});

            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = selectRoot.Get();
            desc.CS = {horizon_v2_select_cull_cs, sizeof(horizon_v2_select_cull_cs)};
            check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(selectPso.GetAddressOf())), "SelectCullPSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC p1Desc{};
            p1Desc.pRootSignature = selectRoot.Get();
            p1Desc.CS = {horizon_v2_select_phase1_cs, sizeof(horizon_v2_select_phase1_cs)};
            check(device->CreateComputePipelineState(&p1Desc, IID_PPV_ARGS(selectPhase1Pso.GetAddressOf())), "SelectPhase1PSO");

            D3D12_DESCRIPTOR_RANGE hSrvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4u, 0, 0, 0};
            const std::array hUavRanges{
                D3D12_DESCRIPTOR_RANGE{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4u, 0, 0, 0},
                D3D12_DESCRIPTOR_RANGE{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 5, 0, 4},
            };
            std::array<D3D12_ROOT_PARAMETER, 5> hParams{};
            hParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            hParams[0].Descriptor = {0, 0};
            hParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            hParams[1].Constants = {1, 0, 4};
            hParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            hParams[2].DescriptorTable = {1, &hSrvRange};
            hParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            hParams[3].DescriptorTable = {static_cast<UINT>(hUavRanges.size()), hUavRanges.data()};
            hParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            hParams[4].Descriptor = {4, 0};
            hParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hierarchyRoot = makeRootSig(device, {static_cast<UINT>(hParams.size()), hParams.data(), 0, nullptr,
                                                 D3D12_ROOT_SIGNATURE_FLAG_NONE});

            D3D12_COMPUTE_PIPELINE_STATE_DESC prepDesc{};
            prepDesc.pRootSignature = hierarchyRoot.Get();
            prepDesc.CS = {horizon_v2_hierarchy_prep_cs, sizeof(horizon_v2_hierarchy_prep_cs)};
            check(device->CreateComputePipelineState(&prepDesc, IID_PPV_ARGS(hierarchyPrepPso.GetAddressOf())), "HierarchyPrepPSO");

            D3D12_COMPUTE_PIPELINE_STATE_DESC stepDesc{};
            stepDesc.pRootSignature = hierarchyRoot.Get();
            stepDesc.CS = {horizon_v2_hierarchy_step_cs, sizeof(horizon_v2_hierarchy_step_cs)};
            check(device->CreateComputePipelineState(&stepDesc, IID_PPV_ARGS(hierarchyStepPso.GetAddressOf())), "HierarchyStepPSO");

            D3D12_INDIRECT_ARGUMENT_DESC dArg{};
            dArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            D3D12_COMMAND_SIGNATURE_DESC dSig{};
            dSig.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
            dSig.NumArgumentDescs = 1;
            dSig.pArgumentDescs = &dArg;
            check(device->CreateCommandSignature(&dSig, nullptr, IID_PPV_ARGS(dispatchCommandSig.GetAddressOf())), "DispatchCmdSig");
        }

        // 3. Quad Render Root Signature, Pure DRAW_INDEXED Command Signature & Channel PSOs (LH + RH)
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kDrawDescriptors, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = {2, 0, 2}; // b2: channelIndex, metaBaseOffset
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[1].Descriptor = {1, 0}; // b1: FrameConstants
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = {1, &srvRange}; // t0..t4 + atlas
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            std::array<D3D12_STATIC_SAMPLER_DESC, 4> samplers{};
            for (UINT i = 0; i < samplers.size(); ++i) {
                auto& sampler = samplers[i];
                sampler.Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT : i == 1 ?
                    D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR : D3D12_FILTER_ANISOTROPIC;
                sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                sampler.MaxAnisotropy = i == 3 ? 8 : i == 2 ? 4 : 1;
                sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
                sampler.MaxLOD = D3D12_FLOAT32_MAX;
                sampler.ShaderRegister = i;
                sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            }
            drawRoot = makeRootSig(device, {static_cast<UINT>(params.size()), params.data(),
                static_cast<UINT>(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});

            // Pure DRAW_INDEXED Command Signature (no per-draw root constants -> full GPU batching!).
            D3D12_INDIRECT_ARGUMENT_DESC drawArg{};
            drawArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
            D3D12_COMMAND_SIGNATURE_DESC csDesc{};
            csDesc.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
            csDesc.NumArgumentDescs = 1;
            csDesc.pArgumentDescs = &drawArg;
            check(device->CreateCommandSignature(&csDesc, nullptr, IID_PPV_ARGS(commandSig.GetAddressOf())),
                  "CreateCommandSignature");

            // 一桶一条纯 DispatchMesh；AS 按实际区间读取元数据，不用驱动展开逐条根参数修改。
            D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
            D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_5};
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device2.GetAddressOf()))) &&
                SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                sm.HighestShaderModel >= D3D_SHADER_MODEL_6_5 &&
                SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof(opts7))) &&
                opts7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1) {
                auto meshParams = params;
                meshParams[0].Constants = {2, 0, 3}; // b2: channelIndex, metaBaseOffset, meshBin
                meshParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                meshDrawRoot = makeRootSig(device, {static_cast<UINT>(meshParams.size()), meshParams.data(),
                    static_cast<UINT>(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE});

                D3D12_INDIRECT_ARGUMENT_DESC meshArg{};
                meshArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
                D3D12_COMMAND_SIGNATURE_DESC meshCsDesc{sizeof(D3D12_DISPATCH_MESH_ARGUMENTS), 1, &meshArg, 0};
                D3D12_COMPUTE_PIPELINE_STATE_DESC prep{};
                prep.pRootSignature = selectRoot.Get();
                prep.CS = {horizon_v2_mesh_dispatch_cs, sizeof(horizon_v2_mesh_dispatch_cs)};
                meshShadersAvailable = SUCCEEDED(device->CreateCommandSignature(&meshCsDesc, nullptr,
                    IID_PPV_ARGS(meshCommandSig.GetAddressOf()))) && SUCCEEDED(device->CreateComputePipelineState(
                    &prep, IID_PPV_ARGS(meshDispatchPso.GetAddressOf())));
            }

        }

        // 4. Composite Root Signature (matches lod_composite.hlsl with V2_SUN_SHADOWS)
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 2> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = {0, 0};
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {1, &srvRange};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            compositeRoot = makeRootSig(device, {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                                                 D3D12_ROOT_SIGNATURE_FLAG_NONE});
        }

        // 5. Half-Res Sun Shadow Compute Root Signature & PSO
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
            D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = {0, 0};
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {1, &srvRange};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = {1, &uavRange};
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            sunShadowRoot = makeRootSig(device, {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                                                 D3D12_ROOT_SIGNATURE_FLAG_NONE});

            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = sunShadowRoot.Get();
            desc.CS = {horizon_v2_sun_shadow_cs, sizeof(horizon_v2_sun_shadow_cs)};
            check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(sunShadowPso.GetAddressOf())), "SunShadowPSO");
        }
        // The typeless atlas is sampled as UNORM/sRGB and written as exact RGBA bytes.
        D3D12_FEATURE_DATA_D3D12_OPTIONS binding{};
        wideAtlasUpload = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &binding, sizeof(binding))) &&
                          binding.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3;
        D3D12_DESCRIPTOR_RANGE atlasRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, wideAtlasUpload ? 5 * kAtlasPageCount : 5, 0, 0, 0};
        std::array<D3D12_ROOT_PARAMETER, 2> atlasParams{};
        atlasParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        atlasParams[0].Descriptor = {0, 0};
        atlasParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        atlasParams[1].DescriptorTable = {1, &atlasRange};
        atlasUploadRoot = makeRootSig(device, {static_cast<UINT>(atlasParams.size()), atlasParams.data(), 0, nullptr,
                                               D3D12_ROOT_SIGNATURE_FLAG_NONE});
        D3D12_COMPUTE_PIPELINE_STATE_DESC atlasDesc{};
        atlasDesc.pRootSignature = atlasUploadRoot.Get();
        atlasDesc.CS = wideAtlasUpload
            ? D3D12_SHADER_BYTECODE{horizon_v2_atlas_upload_wide_cs, sizeof(horizon_v2_atlas_upload_wide_cs)}
            : D3D12_SHADER_BYTECODE{horizon_v2_atlas_upload_cs, sizeof(horizon_v2_atlas_upload_cs)};
        check(device->CreateComputePipelineState(&atlasDesc, IID_PPV_ARGS(&atlasUploadPso)), "CreateAtlasScatterPSO");
    }

    ComPtr<ID3D12PipelineState> createGraphicsPso(const wchar_t* name,
                                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
        ComPtr<ID3D12PipelineState> pso;
        if (auto* entry = pipelineCache.lookup(name)) {
            const auto result = entry->LoadGraphicsPipeline(name, &desc, IID_PPV_ARGS(&pso));
            if (SUCCEEDED(result)) {
                pipelineCache.hit();
                return pso;
            }
            pipelineCache.rebuild();
        }
        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "CreateGraphicsPipelineState");
        pipelineCache.store(name, pso.Get());
        ++graphicsPsoCompilations;
        return pso;
    }

    ID3D12PipelineState* getChannelPso(std::size_t ch, bool rightHanded, bool sunMask, bool useMesh) {
        const auto variant = unsigned(rightHanded) | (unsigned(sunMask) << 1u) | (unsigned(useMesh) << 2u);
        auto& cached = channelPsos[variant][ch];
        if (cached) return cached.Get();
    static constexpr D3D12_INPUT_ELEMENT_DESC kDrawIdInput{
        "DRAW_INDEX", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1};

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
        desc.InputLayout = {&kDrawIdInput, 1};
        desc.VS = {horizon_v2_quad_vs, sizeof(horizon_v2_quad_vs)};
        if (ch == 0) desc.PS = {horizon_v2_quad_opaque_ps, sizeof(horizon_v2_quad_opaque_ps)};
        else if (ch == 1) desc.PS = {horizon_v2_quad_cutout_ps, sizeof(horizon_v2_quad_cutout_ps)};
        else if (ch == 2) desc.PS = {horizon_v2_quad_water_ps, sizeof(horizon_v2_quad_water_ps)};
        else desc.PS = {horizon_v2_quad_translucent_ps, sizeof(horizon_v2_quad_translucent_ps)};

        if (sunMask) {
            const D3D12_SHADER_BYTECODE shaders[]{
                {horizon_v2_sun_opaque_ps, sizeof(horizon_v2_sun_opaque_ps)},
                {horizon_v2_sun_cutout_ps, sizeof(horizon_v2_sun_cutout_ps)},
                {horizon_v2_sun_water_ps, sizeof(horizon_v2_sun_water_ps)}};
            desc.PS = shaders[ch];
        }
        auto& rt0 = desc.BlendState.RenderTarget[0];
        const bool blended = (ch == 2 || ch == 3);
        rt0.BlendEnable = blended ? TRUE : FALSE;
        rt0.SrcBlend = D3D12_BLEND_ONE;
        rt0.DestBlend = blended ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
        rt0.BlendOp = D3D12_BLEND_OP_ADD;
        rt0.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt0.DestBlendAlpha = rt0.DestBlend;
        rt0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt0.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt0.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        desc.SampleMask = std::numeric_limits<UINT>::max();
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = (ch == 1) ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = rightHanded ? TRUE : FALSE;
        desc.RasterizerState.DepthClipEnable = TRUE;

        desc.DepthStencilState.DepthEnable = TRUE;
        // Opaque, Cutout, and Water write Reverse-Z depth; Translucent tests depth without writing
        // so stained glass never clips water behind it while writing SV_Target1 translucentDepth.
        desc.DepthStencilState.DepthWriteMask = (ch == 3)
            ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (ch == 3) {
            desc.NumRenderTargets = 2;
            desc.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
            desc.BlendState.IndependentBlendEnable = TRUE;
            auto& rt1 = desc.BlendState.RenderTarget[1];
            rt1.BlendEnable = TRUE;
            rt1.SrcBlend = D3D12_BLEND_ONE;
            rt1.DestBlend = D3D12_BLEND_ONE;
            rt1.BlendOp = D3D12_BLEND_OP_MAX;
            rt1.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt1.DestBlendAlpha = D3D12_BLEND_ONE;
            rt1.BlendOpAlpha = D3D12_BLEND_OP_MAX;
            rt1.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        } else if (sunMask) {
            desc.NumRenderTargets = 2;
            desc.RTVFormats[1] = DXGI_FORMAT_R8_UNORM;
            desc.BlendState.IndependentBlendEnable = TRUE;
            desc.BlendState.RenderTarget[1] = rt0;
            desc.BlendState.RenderTarget[1].BlendEnable = FALSE;
        } else {
            desc.NumRenderTargets = 1;
        }
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};

        auto name = std::format(L"terrain-{}-{}", variant, ch);
        cached = useMesh ? createMeshPso(name.c_str(), desc) : createGraphicsPso(name.c_str(), desc);
        if (!cached) throw std::runtime_error("Unable to create terrain mesh PSO");
        return cached.Get();
    }

    ID3D12PipelineState* getCompositePso(DXGI_FORMAT rtvFormat, DXGI_FORMAT dsvFormat,
                                         UINT sampleCount, UINT sampleQuality, bool farDepthOnly = false) {
        const CompositePsoKey key{rtvFormat, dsvFormat, sampleCount, sampleQuality, farDepthOnly};
        if (const auto it = compositePsos.find(key); it != compositePsos.end()) {
            return it->second.Get();
        }
        const bool hwDepth = (dsvFormat != DXGI_FORMAT_UNKNOWN);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = compositeRoot.Get();
        desc.VS = (hwDepth && farDepthOnly)
            ? D3D12_SHADER_BYTECODE{horizon_lod_composite_far_vs, sizeof(horizon_lod_composite_far_vs)}
            : D3D12_SHADER_BYTECODE{horizon_lod_composite_vs, sizeof(horizon_lod_composite_vs)};
        desc.PS = (hwDepth && farDepthOnly)
            ? D3D12_SHADER_BYTECODE{horizon_v2_composite_far_ps, sizeof(horizon_v2_composite_far_ps)}
            : hwDepth
                ? D3D12_SHADER_BYTECODE{horizon_v2_composite_hwdepth_ps, sizeof(horizon_v2_composite_hwdepth_ps)}
                : D3D12_SHADER_BYTECODE{horizon_v2_composite_ps, sizeof(horizon_v2_composite_ps)};

        auto& rt0 = desc.BlendState.RenderTarget[0];
        rt0.BlendEnable = TRUE;
        rt0.SrcBlend = D3D12_BLEND_ONE;
        rt0.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        rt0.BlendOp = D3D12_BLEND_OP_ADD;
        rt0.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt0.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        rt0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt0.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        desc.SampleMask = std::numeric_limits<UINT>::max();
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = sampleCount > 1;
        desc.DepthStencilState.DepthEnable = hwDepth ? TRUE : FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = hwDepth ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_ALWAYS;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = rtvFormat;
        desc.DSVFormat = dsvFormat;
        desc.SampleDesc = {sampleCount, sampleQuality};

        auto name = std::format(L"composite-{}-{}-{}-{}-{}", int(rtvFormat), int(dsvFormat),
                                sampleCount, sampleQuality, farDepthOnly);
        auto pso = createGraphicsPso(name.c_str(), desc);
        auto* raw = pso.Get();
        compositePsos.emplace(key, std::move(pso));
        return raw;
    }

    template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
    struct alignas(void*) PsoSubobject {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{Type};
        T value{};
    };

    ComPtr<ID3D12PipelineState> createMeshPso(const wchar_t* name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& g,
                                               const unsigned char* msBytes = nullptr, UINT msSize = 0) {
        if (!device2 || !meshDrawRoot) return {};
        struct MeshPsoStream {
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> rootSig;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> amplification;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sampleMask;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depthStencil;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtvFormats;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsvFormat;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sampleDesc;
            PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        } stream{};
        stream.rootSig.value = meshDrawRoot.Get();
        stream.amplification.value = {horizon_v2_quad_as, sizeof(horizon_v2_quad_as)};
        stream.ms.value = msBytes ? D3D12_SHADER_BYTECODE{msBytes, msSize}
                                  : D3D12_SHADER_BYTECODE{horizon_v2_quad_ms, sizeof(horizon_v2_quad_ms)};
        stream.ps.value = g.PS;
        stream.blend.value = g.BlendState;
        stream.sampleMask.value = g.SampleMask;
        stream.rasterizer.value = g.RasterizerState;
        stream.depthStencil.value = g.DepthStencilState;
        stream.rtvFormats.value.NumRenderTargets = g.NumRenderTargets;
        for (UINT i = 0; i < 8; ++i) stream.rtvFormats.value.RTFormats[i] = g.RTVFormats[i];
        stream.dsvFormat.value = g.DSVFormat;
        stream.sampleDesc.value = g.SampleDesc;
        stream.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

        D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{sizeof(stream), &stream};
        ComPtr<ID3D12PipelineState> pso;
        if (auto* library = pipelineCache.lookup(name)) {
            const auto result = library->LoadPipeline(name, &streamDesc, IID_PPV_ARGS(&pso));
            if (SUCCEEDED(result)) {
                pipelineCache.hit();
                return pso;
            }
            pipelineCache.rebuild();
        }
        if (FAILED(device2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(&pso)))) return {};
        pipelineCache.store(name, pso.Get());
        ++graphicsPsoCompilations;
        return pso;
    }

    ID3D12PipelineState* getArkeOcclusionPso(bool useMesh) {
        auto& pso = useMesh ? meshArkeOcclusionPso : arkeOcclusionPso;
        if (pso) return pso.Get();
        const wchar_t* name = useMesh ? L"arke-occlusion-mesh" : L"arke-occlusion-indexed";
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = (useMesh ? meshDrawRoot : drawRoot).Get();
        desc.VS = {horizon_v2_arke_occlusion_vs, sizeof(horizon_v2_arke_occlusion_vs)};
        desc.PS = {horizon_v2_arke_occlusion_ps, sizeof(horizon_v2_arke_occlusion_ps)};
        desc.SampleMask = std::numeric_limits<UINT>::max();
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = FALSE;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};
        pso = createGraphicsPso(name, desc);
        return pso.Get();
    }

    ID3D12PipelineState* getArkePso(std::size_t kind, bool rightHanded, bool useMesh = false) {
        const std::size_t idx = kind * 2U + (rightHanded ? 1U : 0U);
        auto& cache = useMesh ? meshArkePsos : arkePsos;
        if (cache[idx]) return cache[idx].Get();

        static constexpr D3D12_INPUT_ELEMENT_DESC kDrawIdInput{
            "DRAW_INDEX", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1};
        const auto psoName = std::format(L"arke-{}-{}", idx, useMesh);
        const auto* name = psoName.c_str();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
        desc.InputLayout = {&kDrawIdInput, 1};
        desc.VS = kind == 0 ? D3D12_SHADER_BYTECODE{horizon_v2_quad_arke_vs, sizeof(horizon_v2_quad_arke_vs)}
                            : D3D12_SHADER_BYTECODE{horizon_v2_quad_arke_radial_vs, sizeof(horizon_v2_quad_arke_radial_vs)};
        if (kind == 0) {
            desc.PS = {horizon_v2_quad_arke_opaque_ps, sizeof(horizon_v2_quad_arke_opaque_ps)};
        } else if (kind == 1 || kind >= 4) {
            desc.PS = {horizon_v2_quad_arke_cutout_ps, sizeof(horizon_v2_quad_arke_cutout_ps)};
        } else if (kind == 2) {
            desc.PS = {horizon_v2_quad_arke_edge_ps, sizeof(horizon_v2_quad_arke_edge_ps)};
        } else {
            desc.PS = {horizon_v2_quad_arke_alpha_ps, sizeof(horizon_v2_quad_arke_alpha_ps)};
        }
        const UINT targets = kind == 3 ? 2U : 3U;
        for (UINT target = 0; target < targets; ++target) {
            auto& rt = desc.BlendState.RenderTarget[target];
            rt.BlendEnable = FALSE;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        desc.BlendState.IndependentBlendEnable = FALSE;
        desc.SampleMask = std::numeric_limits<UINT>::max();
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = kind == 1 ? D3D12_CULL_MODE_NONE : kind == 5 ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = rightHanded ? TRUE : FALSE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = targets;
        desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
        desc.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
        if (targets == 3U) desc.RTVFormats[2] = DXGI_FORMAT_R32_FLOAT;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};

        if (useMesh) {
            cache[idx] = kind == 0
                ? createMeshPso(name, desc, horizon_v2_quad_arke_ms, sizeof(horizon_v2_quad_arke_ms))
                : createMeshPso(name, desc, horizon_v2_quad_arke_radial_ms, sizeof(horizon_v2_quad_arke_radial_ms));
            if (!cache[idx]) throw std::runtime_error("CreateV2ArkeMeshPSO failed");
            return cache[idx].Get();
        }
        cache[idx] = createGraphicsPso(name, desc);
        return cache[idx].Get();
    }

    ID3D12PipelineState* getShaderpackPso(std::size_t kind, bool rightHanded, bool useMesh = false) {
        const std::size_t idx = kind * 2U + (rightHanded ? 1U : 0U);
        auto& cache = useMesh ? meshShaderpackPsos : shaderpackPsos;
        if (cache[idx]) return cache[idx].Get();

        static constexpr D3D12_INPUT_ELEMENT_DESC kDrawIdInput{
            "DRAW_INDEX", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1};
        const auto psoName = std::format(L"shaderpack-{}-{}", idx, useMesh);
        const auto* name = psoName.c_str();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
        desc.InputLayout = {&kDrawIdInput, 1};
        desc.VS = {horizon_v2_quad_vs, sizeof(horizon_v2_quad_vs)};
        if (kind == 0) {
            desc.PS = {horizon_v2_quad_shaderpack_opaque_ps, sizeof(horizon_v2_quad_shaderpack_opaque_ps)};
        } else if (kind == 3) {
            desc.PS = {horizon_v2_quad_shaderpack_edge_ps, sizeof(horizon_v2_quad_shaderpack_edge_ps)};
        } else if (kind == 1) {
            desc.PS = {horizon_v2_quad_shaderpack_cutout_ps, sizeof(horizon_v2_quad_shaderpack_cutout_ps)};
        } else {
            desc.PS = {horizon_v2_quad_shaderpack_water_ps, sizeof(horizon_v2_quad_shaderpack_water_ps)};
        }

        auto& rt0 = desc.BlendState.RenderTarget[0];
        rt0.BlendEnable = FALSE;
        rt0.LogicOp = D3D12_LOGIC_OP_NOOP;
        // Water pass writes ONLY the blue channel so submerged bed color/normal/light/depth survive.
        rt0.RenderTargetWriteMask = (kind == 2) ? D3D12_COLOR_WRITE_ENABLE_BLUE : D3D12_COLOR_WRITE_ENABLE_ALL;

        desc.SampleMask = std::numeric_limits<UINT>::max();
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = (kind == 1) ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = rightHanded ? TRUE : FALSE;
        desc.RasterizerState.DepthClipEnable = TRUE;

        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};

        if (useMesh) {
            cache[idx] = createMeshPso(name, desc);
            if (!cache[idx]) throw std::runtime_error("CreateV2ShaderpackMeshPSO failed");
            return cache[idx].Get();
        }
        cache[idx] = createGraphicsPso(name, desc);
        return cache[idx].Get();
    }

    std::uint32_t exportSerial{};
    float previousExportRadius{};
    // 首个真实帧的垂直投影作为"正常 FOV"基准，避免猜一个固定视角导致阈值整体偏移。
    float referenceProjY{};
    // Voxy-style post-spyglass focal retention: keeps already-resident fine subtrees rendered after zooming out.
    float retainedFocalPx{};
    std::array<float,4> timingPacket{};
    std::array<float,4> timingCamera{};
    VoxyGuard voxyGuard;
    std::uint64_t timingIdentity{}, timingFence{};

    // Photon reports its own clock and mode. Never substitute presentation count:
    // skipped exports, F9 and pack reloads can change the relative phase.
    std::array<float,3> voxyRaster(std::uint64_t identity, UINT width) const {
        const auto [serial, frame, mode, magic] = timingPacket;
        const float age = float(exportSerial + 1) - serial;
        if (!width || !identity || identity != timingIdentity || magic != -8192.0F ||
            !(serial >= 1 && age >= 1 && age <= 16 && frame >= 0 && frame < 16777216) ||
            !(mode == 1 || (mode <= -0.5F && mode >= -1))) return {1,0,0};
        const float scale = mode < 0 ? -mode : 1.0F;
        const float gain = mode < 0 ? 1.0F / scale : 0.66F;
        const auto jitter = [&](float step) {
            const float p = (frame + age) * step + 0.5F;
            return (2.0F * (p - std::floor(p)) - 1.0F) / float(width) * gain;
        };
        return {scale, jitter(1.3247179572F), jitter(1.7548776662F)};
    }

    void readTiming(ID3D12GraphicsCommandList* list, const HostFrameAttachments& att, FrameReadbackSlot& slot) {
        if (!att.shaderpackTiming) return;
        const auto desc = att.shaderpackTiming->GetDesc();
        if ((desc.Width != 1 && desc.Width != 2) || desc.Height != 1 ||
            desc.Format != DXGI_FORMAT_R32G32B32A32_FLOAT) return;
        if (!slot.timingMapped) {
            slot.timingReadback = makeBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT,
                                             D3D12_RESOURCE_STATE_COPY_DEST);
            check(slot.timingReadback->Map(0, nullptr, &slot.timingMapped), "Map camera feedback");
        }
        slot.timingSource = att.shaderpackTiming;
        slot.timingIdentity = att.shaderpackIdentity;
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = slot.timingSource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = slot.timingReadback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        const auto width = static_cast<UINT>(src.pResource->GetDesc().Width);
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT,width,1,1,D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        auto barrier = transition(src.pResource, att.shaderpackTimingState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const bool change = !(att.shaderpackTimingState & D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (change) list->ResourceBarrier(1, &barrier);
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        if (change) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            list->ResourceBarrier(1, &barrier);
        }
    }

    void writeShaderpackHeader(ID3D12GraphicsCommandList* list, ID3D12Resource* target,
                               float radius, const Matrix4& projection, FrameReadbackSlot& slot,
                               bool materialIds, ID3D12Resource* translucent, const std::array<float,3>& raster) {
        std::array<std::array<float,4>,7> header{};
        header[0][0] = radius;
        header[4][0] = materialIds ? 1.0F : 0.0F;
        header[4][3] = -2048.0F; // Long-range water carries three bits of surface skylight.
        if (translucent) {
            exportSerial = (exportSerial % 0x00ffffffu) + 1;
            header[4] = {2.0F, previousExportRadius > 0 ? previousExportRadius : radius,
                         static_cast<float>(exportSerial), -4096.0F};
            header[5] = {raster[0], raster[1], raster[2], -4097.0F};
            header[6] = {float(slot.cameraPosition[0]), float(slot.cameraPosition[1]),
                         float(slot.cameraPosition[2]), -4098.0F};
            previousExportRadius = radius;
        }
        // The reader transforms its current world ray into this recorded pass's clip X/Y/W.
        // Nonnegative RGB and negative A keep metadata invisible to older surface/water readers.
        for (unsigned row = 1; row <= 3; ++row) {
            const unsigned col = row == 3 ? 3 : row - 1;
            unsigned signs{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                const float value = projection[4 * axis + col];
                header[row][axis] = std::abs(value);
                if (value < 0) signs |= 1u << axis;
            }
            header[row][3] = -1024.0F - static_cast<float>(signs);
        }
        std::memcpy(slot.cbMapped + kPackHeaderOffset, header.data(), sizeof(header));
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = slot.cbUpload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = kPackHeaderOffset;
        const UINT width = static_cast<UINT>(std::min<UINT64>(target->GetDesc().Width, translucent && target->GetDesc().Width >= 7 ? 7 : 5));
        from.PlacedFootprint.Footprint = {
            DXGI_FORMAT_R32G32B32A32_FLOAT, width, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        for (auto* layer : {target, translucent}) {
            if (!layer) continue;
            to.pResource = layer;
            auto barrier = transition(layer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &barrier);
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            list->ResourceBarrier(1, &barrier);
        }
    }

    void createStaticDummies() {
        dummyFloatTex = makeTexture2D(device, 1, 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                      D3D12_RESOURCE_STATE_COPY_DEST);
        dummyHalfTex = makeTexture2D(device, 1, 1, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST);
        dummyRgbaTex = makeTexture2D(device, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST);
        zeroStatsUpload = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        check(zeroStatsUpload->Map(0, nullptr, &mapped), "Map zero upload");
        std::memset(mapped, 0, 256);
        zeroStatsUpload->Unmap(0, nullptr);
    }

    void freeEraseSize(std::uint32_t count, std::uint32_t offset) {
        const auto [first, last] = freeBySize.equal_range(count);
        for (auto it = first; it != last; ++it) {
            if (it->second == offset) {
                freeBySize.erase(it);
                return;
            }
        }
    }

    void releaseFreeSpan(std::uint32_t offset, std::uint32_t count) {
        if (count == 0) return;
        auto next = freeByOffset.lower_bound(offset);
        if (next != freeByOffset.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == offset) {
                freeEraseSize(prev->second, prev->first);
                offset = prev->first;
                count += prev->second;
                freeByOffset.erase(prev);
            }
        }
        if (next != freeByOffset.end() && offset + count == next->first) {
            freeEraseSize(next->second, next->first);
            count += next->second;
            freeByOffset.erase(next);
        }
        freeByOffset.emplace(offset, count);
        freeBySize.emplace(count, offset);
    }

    void initMegaBuffer(std::uint64_t bytes) {
        megaBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON);
        megaBufferState = D3D12_RESOURCE_STATE_COMMON;
        megaCapacityBytes = bytes;
        const auto totalQuads = static_cast<std::uint32_t>(bytes / kQuadBytes);
        freeByOffset.clear();
        freeBySize.clear();
        liveByOffset.clear();
        releaseFreeSpan(0, totalQuads);
        megaStats.capacityBytes = bytes;
        megaStats.pageCount = static_cast<std::uint32_t>((bytes + kPageBytes - 1) / kPageBytes);
    }

    void initGpuBuffers() {
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            argBuffers[ch] = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                                        meshShadersAvailable ? 256 : indexedArgBytes(ch, indirectCapacity),
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            argStates[ch] = D3D12_RESOURCE_STATE_COMMON;
        }
        indexedArgCapacity = meshShadersAvailable ? 0 : indirectCapacity;
        drawMetaBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                                    sizeof(GpuDrawMeta) * indirectCapacity * kDrawBins,
                                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        drawMetaState = D3D12_RESOURCE_STATE_COMMON;
        drawCountsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, kDrawBufferBytes,
                                      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        drawCountsState = D3D12_RESOURCE_STATE_COMMON;
        pageRequestsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                                        sizeof(GpuPageMissRequest) * kMaxPageMissRequests,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        pageRequestsState = D3D12_RESOURCE_STATE_COMMON;
        cullStatsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(GpuCullStats),
                                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        cullStatsState = D3D12_RESOURCE_STATE_COMMON;
        hierCountersBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 256,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        hierCountersState = D3D12_RESOURCE_STATE_COMMON;
        dispatchArgsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 256,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        for (auto& args : depthDispatchArgs)
            args = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }

    void syncResidentTree(ID3D12GraphicsCommandList* list, std::uint64_t fence) {
        const auto nodeCount = static_cast<std::uint32_t>(resident.size());
        if (nodeCount == 0) {
            rootSlotCount = 0;
            maxTreeDepth = 0;
            treeDirty = false;
            return;
        }
        // Ensure GPU traversal scratch buffers cover at least nodeCount slots.
        if (hierQueueCapacity < nodeCount) {
            const UINT nextCap = std::max(nodeCount, std::max(hierQueueCapacity * 2u, 1024u));
            const std::uint64_t bytes = static_cast<std::uint64_t>(nextCap) * sizeof(std::uint32_t);
            for (int q = 0; q < 2; ++q) {
                if (hierQueueBuffers[q]) deferredResources.push_back({std::move(hierQueueBuffers[q]), fence});
                hierQueueBuffers[q] = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes,
                                                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                hierQueueStates[q] = D3D12_RESOURCE_STATE_COMMON;
            }
            if (candidateSlotsBuffer) deferredResources.push_back({std::move(candidateSlotsBuffer), fence});
            candidateSlotsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes,
                                              D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            candidateSlotsState = D3D12_RESOURCE_STATE_COMMON;
            hierQueueCapacity = nextCap;
        }
        if (!treeDirty) return;

        // Build flat CSR of direct resident parent -> resident children in O(N) using reusable scratch vectors.
        treeCounts.assign(nodeCount, 0u);
        treeRoots.clear();
        for (auto& bucket : treeByLod) bucket.clear();
        std::uint32_t totalChildren = 0;
        for (std::uint32_t s = 0; s < nodeCount; ++s) {
            if (!resident[s].active) continue;
            const auto lod = std::min<std::size_t>(resident[s].key.lod, kV2MaxLod);
            treeByLod[lod].push_back(s);
            const auto p = records[s].hierarchy[2];
            if (p < nodeCount && resident[p].active) {
                ++treeCounts[p];
                ++totalChildren;
            } else {
                treeRoots.push_back(s);
            }
        }
        treeRanges.resize(nodeCount);
        treeWritePos.resize(nodeCount);
        treeDepths.assign(nodeCount, 0u);
        std::uint32_t cursor = 0;
        for (std::uint32_t s = 0; s < nodeCount; ++s) {
            treeRanges[s] = {cursor, treeCounts[s], resident[s].active ? 1u : 0u, 0u};
            treeWritePos[s] = cursor;
            cursor += treeCounts[s];
        }
        treeChildren.assign(std::max<std::uint32_t>(1u, totalChildren), 0u);
        for (std::uint32_t s = 0; s < nodeCount; ++s) {
            if (!resident[s].active) continue;
            const auto p = records[s].hierarchy[2];
            if (p < nodeCount && resident[p].active) {
                treeChildren[treeWritePos[p]++] = s;
                treeRanges[p][3] |= (records[s].hierarchy[1] >> 16u) & 255u;
            }
        }
        // Bottom-up O(N) pass (LOD 0 -> kV2MaxLod): every resident parent has strictly higher LOD than its children.
        UINT depthMax = 0;
        for (std::size_t lod = 0; lod <= kV2MaxLod; ++lod) {
            for (const auto s : treeByLod[lod]) {
                const auto p = records[s].hierarchy[2];
                if (p < nodeCount && resident[p].active) {
                    treeRanges[p][2] += treeRanges[s][2];
                    treeDepths[p] = std::max(treeDepths[p], treeDepths[s] + 1u);
                } else {
                    depthMax = std::max(depthMax, treeDepths[s]);
                }
            }
        }
        rootSlotCount = static_cast<UINT>(treeRoots.size());
        childSlotCount = static_cast<UINT>(treeChildren.size());
        maxTreeDepth = depthMax;
        if (treeRoots.empty()) treeRoots.push_back(0u);

        // Single batched upload & 2 barrier calls for all 3 CSR buffers (instead of 3 stage() + 6 barriers).
        const auto align16 = [](std::uint64_t n) noexcept { return (n + 15ULL) & ~15ULL; };
        const std::uint64_t rootsBytes = treeRoots.size() * sizeof(std::uint32_t);
        const std::uint64_t rangesBytes = treeRanges.size() * sizeof(treeRanges[0]);
        const std::uint64_t childrenBytes = treeChildren.size() * sizeof(std::uint32_t);
        const std::uint64_t offRanges = align16(rootsBytes);
        const std::uint64_t offChildren = offRanges + align16(rangesBytes);
        const auto staging = stage(offChildren + childrenBytes, fence);
        std::memcpy(staging.data, treeRoots.data(), rootsBytes);
        std::memcpy(staging.data + offRanges, treeRanges.data(), rangesBytes);
        std::memcpy(staging.data + offChildren, treeChildren.data(), childrenBytes);

        std::array<D3D12_RESOURCE_BARRIER, 3> preBars{};
        UINT nPre = 0;
        const auto prepBuf = [&](ComPtr<ID3D12Resource>& buf, std::uint64_t& cap, std::uint64_t bytes,
                                 D3D12_RESOURCE_STATES readState) {
            if (!buf || cap < bytes) {
                const auto grown = std::max({bytes, cap * 2, std::uint64_t{4096}});
                auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, grown, D3D12_RESOURCE_STATE_COPY_DEST);
                if (buf) deferredResources.push_back({std::move(buf), fence});
                buf = std::move(next);
                cap = grown;
            } else {
                preBars[nPre++] = transition(buf.Get(), readState, D3D12_RESOURCE_STATE_COPY_DEST);
            }
        };
        prepBuf(rootSlotsBuffer, rootSlotsCapacity, rootsBytes, D3D12_RESOURCE_STATE_COPY_SOURCE);
        prepBuf(childRangeBuffer, childRangeCapacity, rangesBytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        prepBuf(childSlotsBuffer, childSlotsCapacity, childrenBytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (nPre) list->ResourceBarrier(nPre, preBars.data());

        list->CopyBufferRegion(rootSlotsBuffer.Get(), 0, staging.resource, staging.offset, rootsBytes);
        list->CopyBufferRegion(childRangeBuffer.Get(), 0, staging.resource, staging.offset + offRanges, rangesBytes);
        list->CopyBufferRegion(childSlotsBuffer.Get(), 0, staging.resource, staging.offset + offChildren, childrenBytes);

        const std::array<D3D12_RESOURCE_BARRIER, 3> postBars{
            transition(rootSlotsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(childRangeBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(childSlotsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        };
        list->ResourceBarrier(static_cast<UINT>(postBars.size()), postBars.data());
        treeDirty = false;
    }

    void ensureDrawIdBuffer(ID3D12GraphicsCommandList* list, std::uint64_t fence) {
        if (drawIdBuffer && drawIdCapacity >= indirectCapacity) return;
        const UINT capacity = indirectCapacity;
        const std::uint64_t bytes = static_cast<std::uint64_t>(capacity) * sizeof(std::uint32_t);
        const auto staging = stage(bytes, fence);
        auto* ids = reinterpret_cast<std::uint32_t*>(staging.data);
        for (UINT i = 0; i < capacity; ++i) ids[i] = i;
        auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
        if (drawIdBuffer) deferredResources.push_back({std::move(drawIdBuffer), fence});
        drawIdBuffer = std::move(next);
        drawIdCapacity = capacity;
        list->CopyBufferRegion(drawIdBuffer.Get(), 0, staging.resource, staging.offset, bytes);
        const auto ready = transition(drawIdBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                      D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        list->ResourceBarrier(1, &ready);
    }

    static std::uint64_t indexedArgBytes(std::size_t channel, UINT capacity) noexcept {
        return sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) * std::uint64_t{capacity} * (channel == 0 ? 5 : 1);
    }

    void ensureIndirectCapacity(UINT needed, std::uint64_t fence, bool useMeshShaders) {
        auto capacity = indirectCapacity;
        while (capacity < needed && capacity < kMaxIndirectPerChannel)
            capacity = std::min(capacity * 2, kMaxIndirectPerChannel);

        ComPtr<ID3D12Resource> nextMeta;
        if (!drawMetaBuffer || capacity != indirectCapacity) {
            nextMeta = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(GpuDrawMeta) * capacity * kDrawBins,
                                  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
            if (!nextMeta) {
                if (!drawMetaBuffer) throw std::runtime_error("Cannot allocate indirect draw metadata");
                capacity = indirectCapacity;
            }
        }
        decltype(argBuffers) replacements;
        const bool allocateArgs = !useMeshShaders && indexedArgCapacity < capacity;
        if (allocateArgs) {
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                replacements[ch] = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, indexedArgBytes(ch, capacity),
                                              D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
                if (!replacements[ch]) {
                    // Indexed argument offsets and the GPU bin stride must agree.
                    if (indexedArgCapacity < indirectCapacity)
                        throw std::runtime_error("Cannot allocate indexed indirect argument buffers");
                    return;
                }
            }
        }
        deferredResources.reserve(deferredResources.size() + (nextMeta ? 1 : 0) + (allocateArgs ? kChannelCount : 0));
        if (nextMeta) {
            deferredResources.push_back({drawMetaBuffer, fence});
            drawMetaBuffer = std::move(nextMeta);
            drawMetaState = D3D12_RESOURCE_STATE_COMMON;
            indirectCapacity = capacity;
        }
        if (allocateArgs) {
            for (auto& buffer : argBuffers) deferredResources.push_back({buffer, fence});
            argBuffers = std::move(replacements);
            argStates.fill(D3D12_RESOURCE_STATE_COMMON);
            indexedArgCapacity = capacity;
        }
    }

    std::optional<std::uint32_t> tryAllocQuads(std::uint32_t count) {
        if (count == 0) return 0U;
        const auto it = freeBySize.lower_bound(count);
        if (it == freeBySize.end()) return std::nullopt;
        const auto spanCount = it->first;
        const auto offset = it->second;
        freeBySize.erase(it);
        freeByOffset.erase(offset);
        if (spanCount > count) {
            const auto remOffset = offset + count;
            const auto remCount = spanCount - count;
            freeByOffset.emplace(remOffset, remCount);
            freeBySize.emplace(remCount, remOffset);
        }
        return offset;
    }

    std::optional<std::uint32_t> tryAllocQuadsBelow(std::uint32_t count, std::uint32_t maxEndOffset) {
        if (count == 0) return 0U;
        if (freeBySize.empty() || freeBySize.rbegin()->first < count) return std::nullopt;
        for (auto it = freeByOffset.begin(); it != freeByOffset.end(); ++it) {
            if (it->first + count > maxEndOffset) break;
            if (it->second >= count) {
                const auto offset = it->first;
                const auto spanCount = it->second;
                freeEraseSize(spanCount, offset);
                freeByOffset.erase(it);
                if (spanCount > count) {
                    const auto remOffset = offset + count;
                    const auto remCount = spanCount - count;
                    freeByOffset.emplace(remOffset, remCount);
                    freeBySize.emplace(remCount, remOffset);
                }
                return offset;
            }
        }
        return std::nullopt;
    }

    std::uint64_t hostMemoryReserve(std::uint64_t budget) const noexcept {
        const auto reserve = budgetMode == VramBudgetMode::High || budgetMode == VramBudgetMode::Ultra
            ? 384 * kMiB : 256 * kMiB;
        return std::min(budget / 3, reserve);
    }

    std::uint64_t freeAfterReserve(const BudgetFeedback& info) const noexcept {
        const auto free = info.localBudgetBytes - std::min(info.localBudgetBytes, info.localUsageBytes);
        return free - std::min(free, hostMemoryReserve(info.localBudgetBytes));
    }

    void updateMegaTileMapping(ID3D12Resource* resource, UINT firstPage, UINT pages, ID3D12Heap* heap) {
        constexpr UINT tilesPerPage = static_cast<UINT>(kPageBytes / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
        static_assert(kPageBytes % D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES == 0);
        const D3D12_TILED_RESOURCE_COORDINATE coordinate{firstPage * tilesPerPage, 0, 0, 0};
        const UINT tiles = pages * tilesPerPage;
        const D3D12_TILE_REGION_SIZE region{tiles, FALSE, 0, 0, 0};
        const auto flag = heap ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL;
        const UINT heapStart = 0;
        tileQueue->UpdateTileMappings(resource, 1, &coordinate, &region, heap, 1, &flag, &heapStart, &tiles,
                                      D3D12_TILE_MAPPING_FLAG_NONE);
    }

    void collectMegaTileHeaps() {
        if (!tileFence) return;
        const auto done = tileFence->GetCompletedValue();
        std::erase_if(retiredTileHeaps, [done](const auto& item) { return item.second <= done; });
    }

    bool resizeMegaTiles(ID3D12Resource* resource, std::uint64_t bytes) {
        const auto pages = static_cast<UINT>(bytes / kPageBytes);
        const auto oldPages = static_cast<UINT>(tileHeaps.size());
        collectMegaTileHeaps();
        if (pages == oldPages) return true;
        if (pages < oldPages) {
            retiredTileHeaps.reserve(retiredTileHeaps.size() + oldPages - pages);
            updateMegaTileMapping(resource, pages, oldPages - pages, nullptr);
            ++tileSerial;
            for (UINT page = pages; page < oldPages; ++page)
                retiredTileHeaps.emplace_back(std::move(tileHeaps[page]), tileSerial);
            tileHeaps.resize(pages);
        } else {
            std::vector<ComPtr<ID3D12Heap>> added(pages - oldPages);
            D3D12_HEAP_DESC desc{};
            desc.SizeInBytes = kPageBytes;
            desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            desc.Properties.CreationNodeMask = desc.Properties.VisibleNodeMask = 1;
            desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
            for (auto& heap : added) {
                const auto hr = device->CreateHeap(&desc, IID_PPV_ARGS(&heap));
                if (hr == E_OUTOFMEMORY) return false;
                check(hr, "CreateMegaTileHeap");
            }
            tileHeaps.reserve(pages);
            for (auto& heap : added) {
                updateMegaTileMapping(resource, static_cast<UINT>(tileHeaps.size()), 1, heap.Get());
                tileHeaps.push_back(std::move(heap));
            }
            ++tileSerial;
        }
        check(tileQueue->Signal(tileFence.Get(), tileSerial), "SignalMegaTileMappings");
        return true;
    }

    void enableMegaTiles(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, std::uint64_t fence) {
        if (!queue || tileAttempted) {
            if (queue && tileQueue && queue != tileQueue.Get()) throw std::invalid_argument("Mega-Buffer requires its mapping queue");
            return;
        }
        tileAttempted = true;
        DXGI_ADAPTER_DESC1 adapter{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (!budgetAdapter || FAILED(budgetAdapter->GetDesc1(&adapter)) || (adapter.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
            options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_1 ||
            megaCapacityBytes > freeAfterReserve(budgetInfo) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&tileFence)))) return;

        auto desc = megaBuffer->GetDesc();
        desc.Width = kMaxMegaBufferBytes;
        ComPtr<ID3D12Resource> reserved;
        if (FAILED(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&reserved)))) return;
        // Reserve CPU retirement storage before publishing a queue mapping.
        deferredResources.reserve(deferredResources.size() + 1);
        tileQueue = queue;
        if (!resizeMegaTiles(reserved.Get(), megaCapacityBytes)) {
            tileQueue.Reset();
            return;
        }
        // Initial uploads may already be in this very list. Migrate their live span
        // once, then keep the same GPU VA for subsequent expansions and trims.
        const auto bytes = megaHighWaterBytes();
        if (bytes) {
            if (megaBufferState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                const auto barrier = transition(megaBuffer.Get(), megaBufferState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->ResourceBarrier(1, &barrier);
            }
            list->CopyBufferRegion(reserved.Get(), 0, megaBuffer.Get(), 0, bytes);
            megaStats.replacementCopyBytes += bytes;
        }
        deferredResources.push_back({std::move(megaBuffer), fence});
        megaBuffer = std::move(reserved);
        megaBufferState = bytes ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
        megaStats.reservedResource = true;
        megaBytesSinceBudgetSample += megaCapacityBytes;
    }

    bool replaceMegaBuffer(ID3D12GraphicsCommandList* list, std::uint64_t capacity, std::uint64_t copyBytes,
                           std::uint64_t fence) {
        if (megaStats.reservedResource) {
            const auto additional = capacity - std::min(capacity, megaCapacityBytes);
            if (additional > freeAfterReserve(budgetInfo) || !resizeMegaTiles(megaBuffer.Get(), capacity)) return false;
            megaCapacityBytes = megaStats.capacityBytes = capacity;
            megaStats.pageCount = static_cast<std::uint32_t>(capacity / kPageBytes);
            megaBytesSinceBudgetSample += additional;
            return true;
        }
        // A committed buffer replacement briefly owns the entire new allocation as
        // well as the old allocation, which may still be in use by an older frame.
        if (capacity > freeAfterReserve(budgetInfo)) return false;
        auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, capacity, D3D12_RESOURCE_STATE_COPY_DEST,
                               D3D12_RESOURCE_FLAG_NONE, true);
        if (!next) return false;
        deferredResources.push_back({megaBuffer, fence});
        if (copyBytes) {
            if (megaBufferState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                const auto barrier = transition(megaBuffer.Get(), megaBufferState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->ResourceBarrier(1, &barrier);
            }
            list->CopyBufferRegion(next.Get(), 0, megaBuffer.Get(), 0, copyBytes);
            megaStats.replacementCopyBytes += copyBytes;
        }
        megaBuffer = std::move(next);
        megaBufferState = copyBytes ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
        megaCapacityBytes = megaStats.capacityBytes = capacity;
        megaStats.pageCount = static_cast<std::uint32_t>(capacity / kPageBytes);
        megaBytesSinceBudgetSample += capacity;
        return true;
    }

    bool growMegaBuffer(ID3D12GraphicsCommandList* list, std::uint64_t requiredBytes, std::uint64_t fence) {
        refreshBudget(nullptr);
        const auto oldBytes = megaCapacityBytes;
        const auto oldQuads = static_cast<std::uint32_t>(oldBytes / kQuadBytes);
        const auto available = freeAfterReserve(budgetInfo) + (megaStats.reservedResource ? oldBytes : 0);
        const auto limit = std::min(budgetInfo.poolTargetBytes, available) / kPageBytes * kPageBytes;
        if (limit <= oldBytes) return false;
        std::uint64_t tailBytes{};
        if (!freeByOffset.empty()) {
            const auto [offset, slots] = *freeByOffset.rbegin();
            if (offset + slots == oldQuads) tailBytes = std::uint64_t{slots} * kQuadBytes;
        }
        const auto needed = oldBytes + std::max(kPageBytes, requiredBytes - std::min(requiredBytes, tailBytes));
        const auto rounded = (needed + kPageBytes - 1) / kPageBytes * kPageBytes;
        if (rounded > limit) return false;

        const auto increment = oldBytes < 128 * kMiB ? oldBytes : oldBytes < 512 * kMiB ? 64 * kMiB : 128 * kMiB;
        const auto grown = std::min(limit, std::max(oldBytes + increment, rounded));
        if (!replaceMegaBuffer(list, grown, oldBytes - tailBytes, fence)) return false;
        releaseFreeSpan(oldQuads, static_cast<std::uint32_t>((grown - oldBytes) / kQuadBytes));
        megaLowWaterFrames = 0;
        return true;
    }

    std::uint64_t megaHighWaterBytes() const noexcept {
        if (liveByOffset.empty()) return 0;
        const auto& last = resident[liveByOffset.rbegin()->second];
        return (std::uint64_t{last.quadOffset} + last.allocationSlots) * kQuadBytes;
    }

    void shrinkMegaBuffer(ID3D12GraphicsCommandList* list, std::uint64_t fence) {
        const auto high = megaHighWaterBytes();
        if (megaCapacityBytes <= 64 * kMiB || high >= megaCapacityBytes / 3) {
            megaLowWaterFrames = 0;
            return;
        }
        if (megaLowWaterFrames < 120) ++megaLowWaterFrames;
        if (megaLowWaterFrames != 120 || !retiredSpans.empty()) return;
        const auto target = std::max(64 * kMiB, (2 * high + kPageBytes - 1) / kPageBytes * kPageBytes);
        if (target >= megaCapacityBytes) return;
        refreshBudget(nullptr);
        if (!replaceMegaBuffer(list, target, high, fence)) return;

        const auto end = static_cast<std::uint32_t>(target / kQuadBytes);
        for (auto it = freeByOffset.begin(); it != freeByOffset.end();) {
            const auto [offset, size] = *it;
            if (offset + size <= end) { ++it; continue; }
            freeEraseSize(size, offset);
            it = freeByOffset.erase(it);
            if (offset < end) {
                freeByOffset.emplace(offset, end - offset);
                freeBySize.emplace(end - offset, offset);
            }
        }
        megaLowWaterFrames = 0;
    }

    void retireQuads(const ResidentNode& node, std::uint64_t fence) {
        const auto count = node.allocationSlots;
        if (count == 0) return;
        liveByOffset.erase(node.quadOffset);
        const auto bytes = static_cast<std::uint64_t>(count) * kQuadBytes;
        retiredSpans.push_back({node.quadOffset, count, fence});
        megaStats.liveUsedBytes -= bytes;
        megaStats.residentQuads -= node.quadCapacity;
        megaStats.pendingRecycleBytes += bytes;
    }

    void compactMegaBuffer(ID3D12GraphicsCommandList* list, std::uint64_t fence) {
        if (liveByOffset.empty() || freeByOffset.empty()) return;
        const auto highWaterQuads = megaHighWaterBytes() / kQuadBytes;
        const auto liveQuads = megaStats.liveUsedBytes / kQuadBytes;
        if (highWaterQuads <= liveQuads + liveQuads / 4 + 4096) return;
        if (freeByOffset.begin()->first >= highWaterQuads / 2) return;

        constexpr unsigned kMaxMovesPerFrame = 24;
        constexpr std::uint64_t kMaxMoveBytes = 2 * kMiB;
        struct MoveOp {
            std::uint32_t slotIdx, oldOffset, newOffset, slots;
            std::uint64_t scratchOffset;
        };
        std::array<MoveOp, kMaxMovesPerFrame> moves{};
        unsigned moveCount{};
        std::uint64_t totalBytes{};
        retiredSpans.reserve(retiredSpans.size() + kMaxMovesPerFrame);
        unsigned attempts = 0;
        for (auto it = liveByOffset.rbegin(); it != liveByOffset.rend() && moveCount < moves.size() && attempts < 64;
             ++it, ++attempts) {
            if (freeByOffset.empty() || it->first <= freeByOffset.begin()->first) break;
            const auto slotIdx = it->second;
            const auto& node = resident[slotIdx];
            const auto bytes = std::uint64_t{node.allocationSlots} * kQuadBytes;
            if (!node.active || !bytes || bytes > kMaxMoveBytes - totalBytes) continue;
            if (const auto dst = tryAllocQuadsBelow(node.allocationSlots, node.quadOffset)) {
                moves[moveCount++] = {slotIdx, node.quadOffset, *dst, node.allocationSlots, totalBytes};
                totalBytes += bytes;
            }
        }
        if (!moveCount) return;

        if (!compactScratch) {
            compactScratch = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, kMaxMoveBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_FLAG_NONE, true);
            if (!compactScratch) {
                for (unsigned i = 0; i < moveCount; ++i) releaseFreeSpan(moves[i].newOffset, moves[i].slots);
                return;
            }
            compactScratchState = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        std::array<D3D12_RESOURCE_BARRIER, 2> prepare{};
        UINT count{};
        if (megaBufferState != D3D12_RESOURCE_STATE_COPY_SOURCE)
            prepare[count++] = transition(megaBuffer.Get(), megaBufferState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (compactScratchState != D3D12_RESOURCE_STATE_COPY_DEST)
            prepare[count++] = transition(compactScratch.Get(), compactScratchState, D3D12_RESOURCE_STATE_COPY_DEST);
        if (count) list->ResourceBarrier(count, prepare.data());
        for (unsigned i = 0; i < moveCount; ++i) {
            const auto& move = moves[i];
            list->CopyBufferRegion(compactScratch.Get(), move.scratchOffset, megaBuffer.Get(),
                                   std::uint64_t{move.oldOffset} * kQuadBytes, std::uint64_t{move.slots} * kQuadBytes);
        }
        const std::array switchCopy{
            transition(compactScratch.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(megaBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
        };
        list->ResourceBarrier(static_cast<UINT>(switchCopy.size()), switchCopy.data());
        compactScratchState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        megaBufferState = D3D12_RESOURCE_STATE_COPY_DEST;
        for (unsigned i = 0; i < moveCount; ++i) {
            const auto& m = moves[i];
            const auto bytes = std::uint64_t{m.slots} * kQuadBytes;
            list->CopyBufferRegion(megaBuffer.Get(), std::uint64_t{m.newOffset} * kQuadBytes,
                                   compactScratch.Get(), m.scratchOffset, bytes);

            auto& node = resident[m.slotIdx];
            liveByOffset.erase(m.oldOffset);
            liveByOffset.emplace(m.newOffset, m.slotIdx);
            node.quadOffset = m.newOffset;
            std::uint32_t cursor = m.newOffset;
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                node.channelOffsets[ch] = cursor;
                cursor += node.channelCounts[ch];
            }
            if (m.slotIdx < records.size()) {
                records[m.slotIdx].channelOffsets = node.channelOffsets;
                records[m.slotIdx].boundsAndRanges[3] = node.allocationSlots > node.quadCapacity
                    ? static_cast<std::uint32_t>((node.quadOffset + node.quadCapacity) * kQuadBytes) : 0u;
                markSlotDirty(m.slotIdx);
            }
            retiredSpans.push_back({m.oldOffset, m.slots, fence});
            megaStats.pendingRecycleBytes += bytes;
        }
        megaStats.compactedNodes += moveCount;
        ++megaStats.compactionBatches;
    }

    SpatialLink& spatialLink(const NodeKey& key) {
        auto [it, inserted] = links.try_emplace(key);
        auto& link = it->second; // References survive unordered_map rehash.
        if (inserted && key.lod < kV2MaxLod) {
            link.parent = &spatialLink(parentOf(key));
            link.octant = octantOf(key.x,key.y,key.z);
            link.parent->children[link.octant] = &link;
        }
        return link;
    }

    void unlink(NodeKey key, SpatialLink* link) {
        link->slot = UINT_MAX;
        while (link && link->slot == UINT_MAX && std::ranges::none_of(link->children, [](auto* p) { return p != nullptr; })) {
            auto* parent = link->parent;
            if (parent) parent->children[link->octant] = nullptr;
            links.erase(key);
            link = parent;
            key = parentOf(key);
        }
    }

    void markSlotDirty(std::size_t slot) {
        if (slot >= slotDirty.size()) slotDirty.resize(slot + 1, 0);
        if (!slotDirty[slot]) {
            slotDirty[slot] = 1;
            dirtySlots.push_back(static_cast<std::uint32_t>(slot));
        }
    }

    void freeRangeSlice(std::uint32_t offset, std::uint32_t count) {
        if (offset == UINT_MAX || count == 0) return;
        if (count == 8) freeRanges8.push_back(offset);
        else if (count == 9) freeRanges9.push_back(offset);
        else if (count == 57) freeRanges57.push_back(offset);
    }

    std::uint32_t allocRangeSlice(std::uint32_t count) {
        auto& pool = count == 8 ? freeRanges8 : count == 9 ? freeRanges9 : freeRanges57;
        if (!pool.empty()) {
            const auto off = pool.back();
            pool.pop_back();
            return off;
        }
        const auto off = static_cast<std::uint32_t>(rangeData.size());
        rangeData.resize(rangeData.size() + count, {});
        return off;
    }

    void writeRangeSlice(std::uint32_t offset, std::span<const std::array<std::uint32_t, 4>> entries) {
        std::copy(entries.begin(), entries.end(), rangeData.begin() + offset);
        dirtyRangeWrites.push_back({offset, static_cast<std::uint32_t>(entries.size())});
    }

    void adjustDrawBudget(const ResidentNode& node, int sign) {
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            if (sign > 0) totalChannelDrawBudget[ch] += node.drawBudget[ch];
            else totalChannelDrawBudget[ch] = totalChannelDrawBudget[ch] >= node.drawBudget[ch]
                ? totalChannelDrawBudget[ch] - node.drawBudget[ch] : 0;
            maxChannelDraws[ch] = std::min<UINT>(kMaxIndirectPerChannel,
                static_cast<UINT>(std::min<std::uint64_t>(totalChannelDrawBudget[ch], kMaxIndirectPerChannel)));
        }
    }

    std::uint8_t computeNodeReadyMask(const ResidentNode& node, bool enableLodSelection, bool debugLegacyReady) const {
        if (!enableLodSelection || node.key.lod == 0 || !node.link) return 0;
        std::uint8_t mask = 0;
        for (std::uint8_t oct = 0; oct < 8; ++oct) {
            if ((node.childMask & (1U << oct)) == 0) continue;
            const auto* childLink = node.link->children[oct];
            if (!childLink || childLink->slot == UINT_MAX) continue;
            const auto& child = resident[childLink->slot];
            const bool noParentFaces = node.quadCapacity != 0 && !(node.faceOctants & (1u << oct));
            const bool uncertainParent = (node.uncertainOctants & (1u << oct)) != 0;
            const bool drawableReplacement = child.quadCapacity != 0 &&
                (!child.hasUnobservedBoundary || noParentFaces || uncertainParent);
            if (child.active && (debugLegacyReady || child.knownEmpty || child.enclosedSolid || drawableReplacement ||
                (child.airWithUnknown && noParentFaces) ||
                (child.childMask != 0 && child.readyMask == child.childMask))) {
                mask |= static_cast<std::uint8_t>(1U << oct);
            }
        }
        return mask;
    }

    void populateStaticRecord(std::size_t slot, bool enableLodSelection, bool debugLegacyReady,
                              bool traceSelectedKeys, const std::optional<std::array<std::int32_t, 5>>& watchedNode) {
        if (slot >= records.size()) records.resize(std::max<std::size_t>(1, resident.size()));
        auto& node = resident[slot];
        auto& r = records[slot];
        if (!node.active) {
            r = {};
            markSlotDirty(slot);
            return;
        }
        node.readyMask = computeNodeReadyMask(node, enableLodSelection, debugLegacyReady);
        std::uint32_t parentSlot = 0xFFFFFFFFU;
        std::uint32_t parentOctantMask = 0;
        for (auto* branch = node.link; branch && branch->parent; branch = branch->parent) {
            const auto pSlot = branch->parent->slot;
            if (pSlot == UINT_MAX) continue;
            const auto& ancestor = resident[pSlot];
            const auto octant = 1u << branch->octant;
            if (((ancestor.childMask | (ancestor.quadCapacity ? ancestor.faceOctants : 0)) & octant) != 0) {
                parentSlot = pSlot;
                parentOctantMask = octant;
                break;
            }
        }

        r.originBlockAndLod = {
            static_cast<std::int32_t>(node.origin[0]),
            static_cast<std::int32_t>(node.origin[1]),
            static_cast<std::int32_t>(node.origin[2]),
            static_cast<std::int32_t>(node.key.lod),
        };
        const auto packCell = [](const std::array<std::int8_t, 3>& c) noexcept -> std::uint32_t {
            return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c[0]))) |
                   (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c[1])) << 8U) |
                   (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c[2])) << 16U);
        };
        r.boundsAndRanges = {
            packCell(node.minCell),
            packCell(node.maxCell),
            node.rangeOffset,
            node.allocationSlots > node.quadCapacity
                ? static_cast<std::uint32_t>((node.quadOffset + node.quadCapacity) * kQuadBytes) : 0u,
        };
        r.channelOffsets = node.channelOffsets;
        r.channelCounts = node.channelCounts;

        const bool noFallback = !node.knownEmpty && node.quadCapacity == 0;
        const bool shoreline = node.channelCounts[2] && (node.channelCounts[0] || node.channelCounts[1]);
        std::uint32_t flags = 1U;
        if (node.knownEmpty) flags |= 2U;
        if (parentSlot != 0xFFFFFFFFU) flags |= 4U;
        if (noFallback) flags |= 16U;
        if (node.clustered) flags |= 64U;
        if (node.hasUnobservedBoundary) flags |= 128U;
        if (shoreline) flags |= (1U << 24U);
        if (node.faceBucketed) flags |= (1U << 25U);
        if (watchedNode) {
            const auto& target = *watchedNode;
            if (target == std::array<std::int32_t, 5>{node.key.dimension, node.key.lod,
                    node.key.x, node.key.y, node.key.z}) flags |= 32U;
            if (node.key.dimension == target[0] && node.key.lod < target[1] && target[1] <= kV2MaxLod) {
                auto branch = node.key;
                while (branch.lod + 1 < target[1]) branch = parentOf(branch);
                const auto parent = parentOf(branch);
                if (parent.x == target[2] && parent.y == target[3] && parent.z == target[4]) {
                    const unsigned shift = branch.lod == node.key.lod ? 8u : 16u;
                    flags |= 1u << (shift + octantOf(branch.x, branch.y, branch.z));
                }
            }
        }
        const auto oldParentSlot = r.hierarchy[2];
        r.hierarchy[0] = flags;
        r.hierarchy[1] = node.childMask | (static_cast<std::uint32_t>(node.readyMask) << 8U) |
                         (parentOctantMask << 16U) | (static_cast<std::uint32_t>(node.faceOctants) << 24U);
        r.hierarchy[2] = parentSlot;
        r.hierarchy[3] = traceSelectedKeys ? node.keyHash : 0u;
        if (parentSlot != oldParentSlot) treeDirty = true;
        markSlotDirty(slot);
    }

    void propagateHierarchyUp(SpatialLink* startParent) {
        if (!cachedHierarchyOptions) return;
        const auto [enableLod, legacyReady] = *cachedHierarchyOptions;
        for (auto* link = startParent; link; link = link->parent) {
            if (link->slot == UINT_MAX) continue;
            auto& node = resident[link->slot];
            if (!node.active) continue;
            const auto nextReady = computeNodeReadyMask(node, enableLod, legacyReady);
            if (nextReady == node.readyMask) break;
            node.readyMask = nextReady;
            if (link->slot < records.size()) {
                auto& h1 = records[link->slot].hierarchy[1];
                h1 = (h1 & ~(0xFFU << 8U)) | (static_cast<std::uint32_t>(nextReady) << 8U);
                markSlotDirty(link->slot);
            }
        }
    }

    void propagateParentDown(SpatialLink* rootLink) {
        if (!cachedHierarchyOptions || !rootLink) return;
        const auto [enableLod, legacyReady] = *cachedHierarchyOptions;
        // Traverse only through non-resident virtual links until hitting the first resident child frontier.
        std::vector<SpatialLink*> stack;
        for (auto* child : rootLink->children) if (child) stack.push_back(child);
        while (!stack.empty()) {
            auto* cur = stack.back();
            stack.pop_back();
            if (cur->slot != UINT_MAX && cur->slot < resident.size() && resident[cur->slot].active) {
                populateStaticRecord(cur->slot, enableLod, legacyReady, cachedTraceKeys, cachedWatchedNode);
            } else {
                for (auto* child : cur->children) if (child) stack.push_back(child);
            }
        }
    }

    bool upsertNode(ID3D12GraphicsCommandList* list, std::int64_t epoch,
                    const NodeQuadMesh& mesh, std::uint64_t submissionFence,
                    std::span<const std::uint32_t> palette) {
        if (epoch != worldEpoch || !list) return false;
        latestSubmission = std::max(latestSubmission, submissionFence);

        // Allocate or reuse resident slot.
        std::uint32_t slotIdx = 0;
        bool isNew = false;
        if (const auto it = keyToSlot.find(mesh.key); it != keyToSlot.end()) {
            slotIdx = it->second;
            auto& existing = resident[slotIdx];
            if (existing.active && existing.revision > mesh.revision) return true;
        } else {
            isNew = true;
            if (!freeNodeSlots.empty()) {
                slotIdx = freeNodeSlots.back();
                freeNodeSlots.pop_back();
            } else {
                slotIdx = static_cast<std::uint32_t>(resident.size());
                resident.emplace_back();
                if (records.size() < resident.size()) records.resize(resident.size());
            }
            keyToSlot.emplace(mesh.key, slotIdx);
        }

        const auto totalQuads = static_cast<std::uint32_t>(mesh.totalQuads());
        if (palette.empty()) palette = mesh.residentStyleIds;
        if (!totalQuads) palette = {};
        const auto slots = totalQuads + static_cast<std::uint32_t>((palette.size() + 1) / 2);
        std::uint32_t offset = 0;
        if (totalQuads > 0) {
            auto alloc = tryAllocQuads(slots);
            if (!alloc) {
                if (growMegaBuffer(list, static_cast<std::uint64_t>(slots) * kQuadBytes, submissionFence)) {
                    alloc = tryAllocQuads(slots);
                }
            }
            if (!alloc) {
                if (isNew) {
                    keyToSlot.erase(mesh.key);
                    resident[slotIdx] = {};
                    freeNodeSlots.push_back(slotIdx);
                }
                return false;
            }
            offset = *alloc;

            const std::uint64_t uploadBytes = static_cast<std::uint64_t>(slots) * kQuadBytes;
            UploadSlice staging;
            try {
                staging = stage(uploadBytes, submissionFence);
                auto* dst = reinterpret_cast<CompactQuad*>(staging.data);
                std::uint32_t cursor = 0;
                for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                    const auto& quads = mesh.channels[ch];
                    if (!quads.empty()) {
                        std::memcpy(dst + cursor, quads.data(), quads.size() * sizeof(CompactQuad));
                        cursor += static_cast<std::uint32_t>(quads.size());
                    }
                }
                if (!palette.empty()) {
                    dst[slots - 1] = {};
                    std::memcpy(dst + totalQuads, palette.data(),
                                palette.size() * sizeof(std::uint32_t));
                }
            } catch (...) {
                releaseFreeSpan(offset, slots);
                if (isNew) {
                    keyToSlot.erase(mesh.key);
                    resident[slotIdx] = {};
                    freeNodeSlots.push_back(slotIdx);
                }
                throw;
            }

            if (megaBufferState != D3D12_RESOURCE_STATE_COPY_DEST) {
                const auto b = transition(megaBuffer.Get(), megaBufferState, D3D12_RESOURCE_STATE_COPY_DEST);
                list->ResourceBarrier(1, &b);
                megaBufferState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            list->CopyBufferRegion(megaBuffer.Get(), static_cast<std::uint64_t>(offset) * kQuadBytes,
                                   staging.resource, staging.offset, uploadBytes);
            megaStats.liveUsedBytes += uploadBytes;
            megaStats.uploadedBytesTotal += uploadBytes;
            megaStats.residentQuads += totalQuads;
        }

        auto& node = resident[slotIdx];
        const bool wasActive = node.active;
        const auto oldChildMask = node.childMask;
        const auto oldFaceOctants = node.faceOctants;
        const bool oldHasQuads = node.quadCapacity > 0;
        if (wasActive) {
            adjustDrawBudget(node, -1);
            retireQuads(node, submissionFence);
            freeRangeSlice(node.rangeOffset, node.rangeCount);
            node.rangeOffset = UINT_MAX;
            node.rangeCount = 0;
            // In-place edit of an existing active node can expose space behind removed blocks;
            // newly streamed nodes (isNew) never invalidate prior opaque occlusion!
            if (node.quadCapacity > 0) reusableDepth = false;
        } else {
            ++megaStats.residentNodes;
        }
        if (totalQuads > 0) liveByOffset.emplace(offset, slotIdx);
        if (!node.link) {
            node.link = &spatialLink(mesh.key);
            node.link->slot = slotIdx;
        }
        node.key = mesh.key;
        node.origin = nodeOriginBlock(mesh.key);
        node.keyHash = static_cast<UINT>(NodeKeyHash{}(mesh.key));
        node.revision = mesh.revision;
        node.childMask = mesh.childMask;
        if (mesh.key.lod && mesh.childMask) {
            for (unsigned oct = 0; oct < 8; ++oct)
                for (std::size_t ch = 0; ch < kChannelCount; ++ch)
                    if (mesh.octantQuadCount(ch, oct)) node.childMask |= static_cast<std::uint8_t>(1u << oct);
        }
        node.knownEmpty = mesh.knownEmpty;
        node.enclosedSolid = mesh.enclosedSolid && totalQuads == 0 && mesh.key.lod == 0;
        node.airWithUnknown = mesh.airWithUnknown && totalQuads == 0;
        node.hasUnobservedBoundary = mesh.hasUnobservedBoundary;
        node.faceOctants = mesh.faceOctants;
        node.uncertainOctants = mesh.uncertainOctants;
        node.active = true;
        node.gpuSlot = slotIdx;
        node.minCell = mesh.hasGeometry() ? mesh.minCell : std::array<std::int8_t, 3>{0, 0, 0};
        node.maxCell = mesh.hasGeometry() ? mesh.maxCell : std::array<std::int8_t, 3>{32, 32, 32};
        node.quadOffset = offset;
        node.quadCapacity = totalQuads;
        node.allocationSlots = slots;
        std::uint32_t chCursor = offset;
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            node.channelOffsets[ch] = chCursor;
            node.channelCounts[ch] = static_cast<std::uint32_t>(mesh.channels[ch].size());
            requiredQuads = std::max(requiredQuads, node.channelCounts[ch]);
            chCursor += node.channelCounts[ch];
        }

        // Populate unified range slice (face buckets and/or octant clusters).
        const bool validFaceLod0 = mesh.faceBucketed && mesh.key.lod == 0 && totalQuads > 0 &&
            std::ranges::all_of(std::array<std::size_t, 4>{0, 1, 2, 3}, [&](auto ch) {
                return mesh.faceQuadStarts[ch][NodeQuadMesh::kFaceBucketCount] == node.channelCounts[ch];
            });
        const bool validFaceClustered = mesh.faceBucketed && mesh.key.lod != 0 && totalQuads > 0 &&
            std::ranges::all_of(std::array<std::size_t, 4>{0, 1, 2, 3}, [&](auto ch) {
                return mesh.octantFaceQuadStarts[ch][NodeQuadMesh::kFaceBucketCount * 8U] == node.channelCounts[ch];
            });
        const bool validLegacyClustered = !mesh.faceBucketed && mesh.key.lod != 0 && totalQuads > 0 &&
            std::ranges::all_of(std::array<std::size_t, 4>{0, 1, 2, 3}, [&](auto ch) {
                return mesh.octantQuadStarts[ch][8] == node.channelCounts[ch];
            });

        node.faceBucketed = validFaceLod0 || validFaceClustered;
        node.clustered = validFaceClustered || validLegacyClustered;
        if (validFaceClustered) {
            constexpr std::uint32_t kLen = NodeQuadMesh::kFaceBucketCount * 8U + 1U; // 57
            std::array<std::array<std::uint32_t, 4>, kLen> slice{};
            for (std::uint32_t i = 0; i < kLen; ++i)
                for (std::size_t ch = 0; ch < kChannelCount; ++ch)
                    slice[i][ch] = mesh.octantFaceQuadStarts[ch][i];
            node.rangeOffset = allocRangeSlice(kLen);
            node.rangeCount = kLen;
            writeRangeSlice(node.rangeOffset, slice);
        } else if (validFaceLod0) {
            constexpr std::uint32_t kLen = NodeQuadMesh::kFaceBucketCount + 1U; // 8
            std::array<std::array<std::uint32_t, 4>, kLen> slice{};
            for (std::uint32_t i = 0; i < kLen; ++i)
                for (std::size_t ch = 0; ch < kChannelCount; ++ch)
                    slice[i][ch] = mesh.faceQuadStarts[ch][i];
            node.rangeOffset = allocRangeSlice(kLen);
            node.rangeCount = kLen;
            writeRangeSlice(node.rangeOffset, slice);
        } else if (validLegacyClustered) {
            constexpr std::uint32_t kLen = 9U;
            std::array<std::array<std::uint32_t, 4>, kLen> slice{};
            for (std::uint32_t i = 0; i < kLen; ++i)
                for (std::size_t ch = 0; ch < kChannelCount; ++ch)
                    slice[i][ch] = mesh.octantQuadStarts[ch][i];
            node.rangeOffset = allocRangeSlice(kLen);
            node.rangeCount = kLen;
            writeRangeSlice(node.rangeOffset, slice);
        }

        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            const UINT maxRanges = (ch == 1)
                ? (node.clustered ? (node.faceBucketed ? 28U : 8U) : 1U)
                : (!node.faceBucketed ? (node.clustered ? 8U : 1U) : (node.clustered ? 28U : 4U));
            node.drawBudget[ch] = std::min(maxRanges, node.channelCounts[ch]);
        }
        adjustDrawBudget(node, +1);

        if (isNew) dirtyHysteresisClearSlots.push_back(slotIdx);
        if (isNew || !wasActive || !cachedHierarchyOptions) treeDirty = true;
        if (cachedHierarchyOptions) {
            const auto [enableLod, legacyReady] = *cachedHierarchyOptions;
            populateStaticRecord(slotIdx, enableLod, legacyReady, cachedTraceKeys, cachedWatchedNode);
            propagateHierarchyUp(node.link->parent);
            if (!wasActive || oldChildMask != node.childMask || oldFaceOctants != node.faceOctants ||
                oldHasQuads != (node.quadCapacity > 0)) {
                propagateParentDown(node.link);
            }
        }
        return true;
    }

    void removeNode(std::int64_t epoch, const NodeKey& key, std::uint64_t submissionFence) {
        if (epoch != worldEpoch) return;
        const auto it = keyToSlot.find(key);
        if (it == keyToSlot.end()) return;
        const auto slotIdx = it->second;
        auto& node = resident[slotIdx];
        auto* parentLink = node.link ? node.link->parent : nullptr;
        auto* oldLink = node.link;
        if (node.active) {
            adjustDrawBudget(node, -1);
            if (node.quadCapacity > 0) reusableDepth = false;
            retireQuads(node, submissionFence);
            freeRangeSlice(node.rangeOffset, node.rangeCount);
            --megaStats.residentNodes;
        }
        // Keep node.key intact for in-flight readbacks until submissionFence completes!
        const auto preservedKey = node.key;
        if (oldLink) {
            oldLink->slot = UINT_MAX;
            propagateParentDown(oldLink);
            unlink(key, oldLink);
        }
        node = {};
        node.key = preservedKey;
        if (slotIdx < records.size()) {
            records[slotIdx] = {};
            markSlotDirty(slotIdx);
        }
        dirtyHysteresisClearSlots.push_back(slotIdx);
        treeDirty = true;
        if (cachedHierarchyOptions) propagateHierarchyUp(parentLink);
        retiredNodeSlots.push_back({slotIdx, submissionFence});
        keyToSlot.erase(it);
    }

    void clearNodes(std::uint64_t submissionFence) {
        // Snapshot keys only for currently in-flight readback frames before clearing resident[].
        std::vector<NodeKey> snapshot;
        for (auto& frame : frames) {
            if (frame.hasPendingReadback && frame.epoch == worldEpoch && frame.clearedSlotKeys.empty()) {
                if (snapshot.empty()) {
                    snapshot.resize(resident.size());
                    for (std::size_t i = 0; i < resident.size(); ++i) snapshot[i] = resident[i].key;
                }
                frame.clearedSlotKeys = snapshot;
            }
        }
        for (auto& node : resident) {
            if (node.active) {
                retireQuads(node, submissionFence);
            }
            node = {};
        }
        resident.clear();
        records.clear();
        slotDirty.clear();
        dirtySlots.clear();
        dirtyHysteresisClearSlots.clear();
        rangeData.clear();
        freeRanges8.clear();
        freeRanges9.clear();
        freeRanges57.clear();
        dirtyRangeWrites.clear();
        fullRangeUpload = true;
        fullNodeUpload = true;
        treeDirty = true;
        hasPrevVisible = false;
        retainedFocalPx = 0.0F;
        hysteresisNeedsClear = true;
        totalChannelDrawBudget.fill(0);
        maxChannelDraws.fill(0);
        reusableDepth = false;
        hiZBuiltFromOpaque = false;
        cachedHierarchyOptions.reset();
        keyToSlot.clear();
        links.clear();
        freeNodeSlots.clear();
        retiredNodeSlots.clear();
        requestWindowCursor = 0;
        lastRequestWindowLimit = kMaxPageMissRequests;
        megaStats.residentNodes = 0;
        hasPrevFrameDepth = false;
    }

    BudgetFeedback refreshBudget(ID3D12CommandQueue* /*queue*/) {
        BudgetFeedback info{};
        if (simulatedBudgetBytes) {
            info.simulated = true;
            info.localBudgetBytes = *simulatedBudgetBytes;
            info.localUsageBytes = simulatedLocalUsage.value_or(megaStats.liveUsedBytes + megaStats.pendingRecycleBytes);
        } else {
            const auto now = std::chrono::steady_clock::now();
            if (budgetAdapter && now >= nextBudgetQuery) {
                DXGI_QUERY_VIDEO_MEMORY_INFO sample{};
                if (SUCCEEDED(budgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &sample))) {
                    memorySample = sample;
                    megaBytesSinceBudgetSample = 0;
                }
                nextBudgetQuery = now + std::chrono::seconds(1);
            }
            info.localBudgetBytes = memorySample.Budget;
            info.localUsageBytes = memorySample.CurrentUsage + megaBytesSinceBudgetSample;
            if (info.localBudgetBytes == 0) {
                info.localBudgetBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
            }
        }
        const auto usable = info.localBudgetBytes - hostMemoryReserve(info.localBudgetBytes);
        std::uint64_t target = usable / 2;
        auto modeCap = 384 * kMiB;
        double pressureStart = 0.75;
        switch (budgetMode) {
        case VramBudgetMode::Low:
            modeCap = 192 * kMiB;
            target = usable / 3;
            pressureStart = 0.60;
            break;
        case VramBudgetMode::Auto:
            break;
        case VramBudgetMode::High:
            modeCap = 640 * kMiB;
            target = usable - usable / 3;
            pressureStart = 0.85;
            break;
        case VramBudgetMode::Ultra:
            modeCap = kMaxMegaBufferBytes;
            target = usable - usable / 5;
            pressureStart = 0.90;
            break;
        }
        info.poolTargetBytes = std::min({target, modeCap,
            megaCapacityBytes + freeAfterReserve(info) / 2, info.localBudgetBytes});

        const double usageRatio = info.poolTargetBytes > 0
            ? static_cast<double>(megaStats.liveUsedBytes) / static_cast<double>(info.poolTargetBytes)
            : 1.0;
        const double globalPressure = info.localBudgetBytes > 0
            ? static_cast<double>(info.localUsageBytes) / static_cast<double>(info.localBudgetBytes)
            : 0.0;
        const double pressure = std::max(usageRatio, globalPressure);
        if (pressure > pressureStart) {
            info.underPressure = true;
            // Smoothly relax distant subdivision error threshold up to 4x while keeping coarse coverage intact.
            info.errorScale = static_cast<float>(1.0 + std::clamp((pressure - pressureStart) / (1.0 - pressureStart), 0.0, 1.0) * 3.0);
        } else {
            info.underPressure = false;
            info.errorScale = 1.0F;
        }
        budgetInfo = info;
        return info;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE ensureSunMask() {
        auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += 2 * rtvStride;
        if (!surfaces.sunMask) {
            D3D12_CLEAR_VALUE clear{};
            clear.Format = DXGI_FORMAT_R8_UNORM;
            surfaces.sunMask = makeTexture2D(device, surfaces.width, surfaces.height, clear.Format,
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear);
            surfaces.sunMaskState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            device->CreateRenderTargetView(surfaces.sunMask.Get(), nullptr, rtv);
            const auto handle = depthViewHandle(DepthView::SunMask);
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(surfaces.sunMask.Get(), &srv, handle);
        }
        if (!surfaces.sunShadowHalf) {
            const UINT halfW = std::max(1U, (surfaces.width + 1U) / 2U);
            const UINT halfH = std::max(1U, (surfaces.height + 1U) / 2U);
            surfaces.sunShadowHalf = makeTexture2D(device, halfW, halfH, DXGI_FORMAT_R8_UNORM,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            surfaces.sunShadowHalfState = D3D12_RESOURCE_STATE_COMMON;
            const auto handle = depthViewHandle(DepthView::SunShadow);
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(surfaces.sunShadowHalf.Get(), &srv, handle);
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(surfaces.sunShadowHalf.Get(), nullptr, &uav, depthViewHandle(DepthView::SunShadowUav));
        }
        return rtv;
    }

    void ensureCompositeSurfaces(UINT width, UINT height) {
        D3D12_CLEAR_VALUE colorClear{};
        colorClear.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        auto color = makeTexture2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear);

        D3D12_CLEAR_VALUE tDepthClear{};
        tDepthClear.Format = DXGI_FORMAT_R32_FLOAT;
        auto depth = makeTexture2D(device, width, height, DXGI_FORMAT_R32_FLOAT,
                                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, &tDepthClear);
        surfaces.lodColor = std::move(color);
        surfaces.translucentDepth = std::move(depth);
        surfaces.lodColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        surfaces.translucentDepthState = D3D12_RESOURCE_STATE_RENDER_TARGET;

        auto rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(surfaces.lodColor.Get(), nullptr, rtv0);
        auto rtv1 = rtv0;
        rtv1.ptr += rtvStride;
        device->CreateRenderTargetView(surfaces.translucentDepth.Get(), nullptr, rtv1);

        const auto handle = depthViewHandle(DepthView::LodColor);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(surfaces.lodColor.Get(), &srv, handle);
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(surfaces.translucentDepth.Get(), &srv, depthViewHandle(DepthView::TranslucentDepth));
    }

    void ensureSurfaces(UINT width, UINT height, std::uint64_t fence, bool exportOnly) {
        if (surfaces.width == width && surfaces.height == height && surfaces.lodDepth) {
            if (!exportOnly && !surfaces.lodColor) ensureCompositeSurfaces(width, height);
            return;
        }
        const auto retain = [&](const ComPtr<ID3D12Resource>& surface) {
            if (surface) deferredResources.push_back({surface, fence});
        };
        retain(surfaces.lodColor);
        retain(surfaces.lodDepth);
        retain(surfaces.translucentDepth);
        retain(surfaces.sunMask);
        retain(surfaces.sunShadowHalf);
        retain(surfaces.opaqueHistoryHalf);
        retain(surfaces.hiZ);
        surfaces = {};
        surfaces.width = width;
        surfaces.height = height;
        surfaces.baseWidth = ((width + 1) / 2 + 15u) & ~15u;
        surfaces.baseHeight = ((height + 1) / 2 + 15u) & ~15u;
        surfaces.hiZMips = std::bit_width(std::max(surfaces.baseWidth, surfaces.baseHeight));
        for (UINT mip = 5; mip < surfaces.hiZMips; ++mip)
            surfaces.tailGroups[mip >= 9u] += std::max(1u, surfaces.baseWidth >> mip) * std::max(1u, surfaces.baseHeight >> mip);

        surfaces.depthViews = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slot(DepthView::Count));
        if (!exportOnly) ensureCompositeSurfaces(width, height);
        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = DXGI_FORMAT_D32_FLOAT;
        depthClear.DepthStencil.Depth = 0.0F; // Reverse-Z clear = 0.0
        surfaces.lodDepth = makeTexture2D(device, width, height, DXGI_FORMAT_R32_TYPELESS,
                                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear);
        surfaces.lodDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;

        surfaces.hiZ = makeTexture2D(device, surfaces.baseWidth, surfaces.baseHeight, DXGI_FORMAT_R32_FLOAT,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_COMMON, nullptr, surfaces.hiZMips);
        surfaces.opaqueHistoryHalf = makeTexture2D(device, surfaces.baseWidth, surfaces.baseHeight, DXGI_FORMAT_R32G32_FLOAT,
                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, 1);
        surfaces.opaqueHistoryHalfState = D3D12_RESOURCE_STATE_COMMON;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        for (UINT mip = 0; mip < kHiZViews; ++mip) {
            uav.Texture2D.MipSlice = mip < surfaces.hiZMips ? mip : 0;
            device->CreateUnorderedAccessView(mip < surfaces.hiZMips ? surfaces.hiZ.Get() : nullptr, nullptr, &uav, depthViewHandle(DepthView::HiZMip0, mip));
        }
        uav.Format = DXGI_FORMAT_R32G32_FLOAT;
        uav.Texture2D.MipSlice = 0;
        device->CreateUnorderedAccessView(surfaces.opaqueHistoryHalf.Get(), nullptr, &uav, depthViewHandle(DepthView::HistoryUav));

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = surfaces.hiZMips;
        device->CreateShaderResourceView(surfaces.hiZ.Get(), &srv, depthViewHandle(DepthView::HiZ));
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(surfaces.lodDepth.Get(), &srv, depthViewHandle(DepthView::LodDepth));
        srv.Format = DXGI_FORMAT_R32G32_FLOAT;
        device->CreateShaderResourceView(surfaces.opaqueHistoryHalf.Get(), &srv, depthViewHandle(DepthView::History));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(surfaces.lodDepth.Get(), &dsvDesc,
                                       dsvHeap->GetCPUDescriptorHandleForHeapStart());
        hasPrevFrameDepth = false;
        hiZBuiltFromOpaque = false;
    }

    struct UploadSlice {
        ID3D12Resource* resource{};
        std::uint64_t offset{};
        std::byte* data{};
    };
    struct UploadRange { std::uint64_t fence, end; };
    ComPtr<ID3D12Resource> uploadRing;
    std::byte* uploadMapped{};
    static constexpr auto kMinUploadBytes = 4 * kMiB;
    static constexpr auto kMaxUploadBytes = 32 * kMiB;
    std::uint64_t uploadCapacity{}, uploadHead{}, uploadTail{}, frameUploadBytes{};
    unsigned uploadIdleFrames{};
    std::deque<UploadRange> uploadRanges;

    bool replaceUploadRing(std::uint64_t size) {
        auto next = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ,
                               D3D12_RESOURCE_FLAG_NONE, true);
        if (!next) return false;
        void* data{};
        const D3D12_RANGE noRead{};
        check(next->Map(0, &noRead, &data), "Map upload ring");
        if (!uploadRanges.empty()) deferredResources.push_back({uploadRing, uploadRanges.back().fence});
        uploadRing = std::move(next);
        uploadMapped = static_cast<std::byte*>(data);
        uploadCapacity = size;
        uploadHead = uploadTail = 0;
        uploadRanges.clear();
        uploadIdleFrames = 0;
        ++megaStats.stagingAllocations;
        return true;
    }

    void maintainUploadRing() {
        const auto previousFrame = std::exchange(frameUploadBytes, 0);
        if (uploadCapacity <= kMinUploadBytes || previousFrame >= uploadCapacity / 4) uploadIdleFrames = 0;
        else if (uploadIdleFrames < 300) ++uploadIdleFrames;
        if (uploadIdleFrames == 300) replaceUploadRing(kMinUploadBytes);
    }

    UploadSlice temporaryUpload(std::uint64_t bytes, std::uint64_t fence) {
        auto buffer = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped{};
        const D3D12_RANGE noRead{};
        check(buffer->Map(0, &noRead, &mapped), "Map temporary upload");
        const UploadSlice slice{buffer.Get(), 0, static_cast<std::byte*>(mapped)};
        deferredResources.push_back({std::move(buffer), fence});
        ++megaStats.stagingAllocations;
        ++megaStats.temporaryUploads;
        return slice;
    }

    // Monotonic cursors distinguish a full ring from an empty one. A slice
    // never wraps physically and every temporary buffer is owned by its fence.
    UploadSlice stage(std::uint64_t bytes, std::uint64_t fence, std::uint64_t alignment = 16) {
        frameUploadBytes += bytes;
        if (bytes > 8 * kMiB) return temporaryUpload(bytes, fence);
        auto begin = (uploadHead + alignment - 1) & ~(alignment - 1);
        if (uploadCapacity && begin % uploadCapacity + bytes > uploadCapacity)
            begin += uploadCapacity - begin % uploadCapacity;
        if (!uploadRing || begin + bytes - uploadTail > uploadCapacity) {
            const auto size = std::min(kMaxUploadBytes,
                std::max({kMinUploadBytes, uploadCapacity * 2, (bytes + 511) & ~std::uint64_t{511}}));
            if (uploadCapacity == kMaxUploadBytes || !replaceUploadRing(size)) return temporaryUpload(bytes, fence);
            begin = 0;
        }
        const auto end = begin + bytes;
        if (!uploadRanges.empty() && fence <= uploadRanges.back().fence) uploadRanges.back().end = end;
        else uploadRanges.push_back({fence, end});
        uploadHead = end;
        const auto offset = begin % uploadCapacity;
        return {uploadRing.Get(), offset, uploadMapped + offset};
    }

    void uploadTable(ID3D12GraphicsCommandList* list, std::uint64_t fence,
                     ComPtr<ID3D12Resource>& buffer, std::uint64_t& capacity,
                     const void* data, std::uint64_t bytes, D3D12_RESOURCE_STATES readState) {
        const auto staging = stage(bytes, fence);
        std::memcpy(staging.data, data, bytes);
        if (!buffer || capacity < bytes) {
            const auto grown = std::max({bytes, capacity * 2, std::uint64_t{4096}});
            auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, grown, D3D12_RESOURCE_STATE_COPY_DEST);
            if (buffer) deferredResources.push_back({buffer, fence});
            buffer = std::move(next);
            capacity = grown;
        } else {
            const auto toCopy = transition(buffer.Get(), readState, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &toCopy);
        }
        list->CopyBufferRegion(buffer.Get(), 0, staging.resource, staging.offset, bytes);
        const auto ready = transition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, readState);
        list->ResourceBarrier(1, &ready);
    }

    void uploadStylesAndAtlasIfNeeded(ID3D12GraphicsCommandList* list, std::uint64_t fence) {
        if (!dummiesInitialized) {
            D3D12_TEXTURE_COPY_LOCATION srcFloat{}, dstFloat{}, srcHalf{}, dstHalf{}, srcRgba{}, dstRgba{};
            srcFloat.pResource = zeroStatsUpload.Get();
            srcFloat.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcFloat.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            dstFloat.pResource = dummyFloatTex.Get();
            dstFloat.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dstFloat, 0, 0, 0, &srcFloat, nullptr);

            srcHalf.pResource = zeroStatsUpload.Get();
            srcHalf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcHalf.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            dstHalf.pResource = dummyHalfTex.Get();
            dstHalf.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dstHalf, 0, 0, 0, &srcHalf, nullptr);

            srcRgba.pResource = zeroStatsUpload.Get();
            srcRgba.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcRgba.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            dstRgba.pResource = dummyRgbaTex.Get();
            dstRgba.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dstRgba, 0, 0, 0, &srcRgba, nullptr);

            const std::array<D3D12_RESOURCE_BARRIER, 3> ready{
                transition(dummyFloatTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transition(dummyHalfTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transition(dummyRgbaTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            };
            list->ResourceBarrier(static_cast<UINT>(ready.size()), ready.data());
            dummiesInitialized = true;
        }
        if (styleDirty) {
            constexpr auto readState =
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (!styleFullUpload && styleBuffer && !styleDelta.empty() && styleDeltaOffset == uploadedStyleCount) {
                const auto totalCount = styleDeltaOffset + styleDelta.size();
                const auto totalBytes = static_cast<std::uint64_t>(totalCount) * sizeof(GpuQuadStyle);
                const auto prefixBytes = static_cast<std::uint64_t>(uploadedStyleCount) * sizeof(GpuQuadStyle);
                const auto deltaBytes = static_cast<std::uint64_t>(styleDelta.size()) * sizeof(GpuQuadStyle);
                const auto staging = stage(deltaBytes, fence);
                std::memcpy(staging.data, styleDelta.data(), deltaBytes);
                if (styleBufferCapacity < totalBytes) {
                    const auto grown = std::max({totalBytes, styleBufferCapacity * 2, std::uint64_t{4096}});
                    auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, grown, D3D12_RESOURCE_STATE_COPY_DEST);
                    if (prefixBytes > 0) {
                        const auto toSrc = transition(styleBuffer.Get(), readState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        list->ResourceBarrier(1, &toSrc);
                        list->CopyBufferRegion(next.Get(), 0, styleBuffer.Get(), 0, prefixBytes);
                    }
                    deferredResources.push_back({std::move(styleBuffer), fence});
                    styleBuffer = std::move(next);
                    styleBufferCapacity = grown;
                } else {
                    const auto toCopy = transition(styleBuffer.Get(), readState, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->ResourceBarrier(1, &toCopy);
                }
                list->CopyBufferRegion(styleBuffer.Get(), prefixBytes, staging.resource, staging.offset, deltaBytes);
                const auto ready = transition(styleBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, readState);
                list->ResourceBarrier(1, &ready);
                uploadedStyleCount = static_cast<UINT>(totalCount);
                styleDelta.clear();
            } else {
                const GpuQuadStyle fallback{};
                uploadTable(list, fence, styleBuffer, styleBufferCapacity,
                            styleCpu && !styleCpu->empty() ? styleCpu->data() : &fallback,
                            static_cast<std::size_t>(styleCount) * sizeof(GpuQuadStyle), readState);
                uploadedStyleCount = styleCpu && !styleCpu->empty() ? static_cast<UINT>(styleCpu->size()) : 0u;
                styleCpu.reset();
                styleDelta.clear();
            }
            styleFullUpload = false;
            styleDirty = false;
        }

        if (atlasDirty && pendingAtlas) {
            const auto count = static_cast<UINT>(std::min<std::size_t>(pendingAtlas->faces.size(), UINT16_MAX));
            std::vector<std::array<UINT, 2>> meta(std::max(1u, count));
            for (const auto& [face, anim] : pendingAtlas->animations)
                if (face && face <= count) meta[face - 1][0] = anim;
            for (const auto& [face, dense] : pendingAtlas->distantLeaves)
                if (face && face <= count) meta[face - 1][1] = dense;
            uploadTable(list, fence, atlasBuffer, metaCapacity, meta.data(), meta.size() * sizeof(meta[0]),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            for (const auto& page : atlasPages)
                if (page) deferredResources.push_back({page, fence});
            atlasPages = {};
            if (count) {
                static_assert(lod::FaceTextureAtlas::texelsPerFace == 341);
                constexpr UINT mips = 5;
                const auto faceBytes = sizeof(pendingAtlas->faces[0]);
                const auto staging = stage(faceBytes * count, fence);
                std::memcpy(staging.data, pendingAtlas->faces.data(), faceBytes * count);

                const UINT pages = (count + kAtlasPageSlices - 1u) / kAtlasPageSlices;
                const UINT descriptorPages = wideAtlasUpload ? kAtlasPageCount : pages;
                auto heap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                     descriptorPages * mips, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
                deferredAtlasHeaps.emplace_back(heap, fence);
                auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
                auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
                ID3D12DescriptorHeap* heaps[]{heap.Get()};
                list->SetDescriptorHeaps(1, heaps);
                list->SetComputeRootSignature(atlasUploadRoot.Get());
                list->SetPipelineState(atlasUploadPso.Get());

                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R8G8B8A8_UINT;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                for (UINT index = 0; index < descriptorPages; ++index) {
                    auto& page = atlasPages[index];
                    const UINT first = index * kAtlasPageSlices;
                    const UINT slices = first < count ? std::min(kAtlasPageSlices, count - first) : 0;
                    if (slices) {
                        page = makeTexture2D(device, 16, 16, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, mips, slices);
                    }
                    uav.Texture2DArray.ArraySize = std::max(1u, slices);
                    for (UINT mip = 0; mip < mips; ++mip) {
                        uav.Texture2DArray.MipSlice = page ? mip : 0;
                        device->CreateUnorderedAccessView(page.Get(), nullptr, &uav, cpu);
                        cpu.ptr += srvStride;
                    }
                    if (!wideAtlasUpload) {
                        list->SetComputeRootShaderResourceView(0, staging.resource->GetGPUVirtualAddress() + staging.offset +
                                                               faceBytes * first);
                        list->SetComputeRootDescriptorTable(1, gpu);
                        list->Dispatch(2, 2, slices);
                        gpu.ptr += mips * srvStride;
                    }
                }
                if (wideAtlasUpload) {
                    list->SetComputeRootShaderResourceView(0, staging.resource->GetGPUVirtualAddress() + staging.offset);
                    list->SetComputeRootDescriptorTable(1, gpu);
                    list->Dispatch(2, 2, count);
                }
                std::array<D3D12_RESOURCE_BARRIER, kAtlasPageCount> ready{};
                for (UINT index = 0; index < pages; ++index) {
                    ready[index] = transition(atlasPages[index].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
                list->ResourceBarrier(pages, ready.data());
            }
        }
        if (atlasDirty || !atlasViews) {
            if (!atlasViews) atlasViews = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * kAtlasPageCount);
            D3D12_SHADER_RESOURCE_VIEW_DESC pageSrv{};
            pageSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            pageSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            pageSrv.Texture2DArray.MipLevels = 5;
            auto handle = atlasViews->GetCPUDescriptorHandleForHeapStart();
            for (const auto format : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM}) {
                pageSrv.Format = format;
                for (UINT i = 0; i < atlasPages.size(); ++i) {
                    auto* page = atlasPages[i].Get();
                    pageSrv.Texture2DArray.ArraySize = page ? page->GetDesc().DepthOrArraySize : 1;
                    device->CreateShaderResourceView(page, &pageSrv, handle);
                    handle.ptr += srvStride;
                }
            }
            atlasDirty = false;
        }
    }

    void rebuildNodeHierarchy(const V2PassOptions& options) {
        const auto count = resident.size();
        records.assign(std::max<std::size_t>(1, count), {});
        constexpr int kUncomputed = -1;
        std::vector<int> readyMasks(options.enableLodSelection ? count : 0, kUncomputed);
        const auto readyChildren = [&](auto&& self, std::size_t slot) -> std::uint8_t {
            auto& cached = readyMasks[slot];
            if (cached != kUncomputed) return static_cast<std::uint8_t>(cached);
            auto& node = resident[slot];
            std::uint8_t mask = 0;
            if (node.key.lod > 0 && node.link) {
                for (std::uint8_t oct = 0; oct < 8; ++oct) {
                    if ((node.childMask & (1U << oct)) == 0) continue;
                    const auto* childLink = node.link->children[oct];
                    if (!childLink || childLink->slot == UINT_MAX) continue;
                    const auto& child = resident[childLink->slot];
                    const bool noParentFaces = node.quadCapacity != 0 && !(node.faceOctants & (1u << oct));
                    const bool uncertainParent = (node.uncertainOctants & (1u << oct)) != 0;
                    const bool drawableReplacement = child.quadCapacity != 0 &&
                        (!child.hasUnobservedBoundary || noParentFaces || uncertainParent);
                    if (child.active && (options.debugLegacyReady || child.knownEmpty || child.enclosedSolid || drawableReplacement ||
                        (child.airWithUnknown && noParentFaces) ||
                        (child.childMask != 0 && self(self, childLink->slot) == child.childMask))) {
                        mask |= static_cast<std::uint8_t>(1U << oct);
                    }
                }
            }
            node.readyMask = mask;
            cached = mask;
            return mask;
        };

        for (std::size_t i = 0; i < count; ++i) {
            if (resident[i].active && options.enableLodSelection) (void)readyChildren(readyChildren, i);
        }
        for (std::size_t i = 0; i < count; ++i) {
            populateStaticRecord(i, options.enableLodSelection, options.debugLegacyReady,
                                 options.traceSelectedKeys, options.watchedNode);
        }
        fullNodeUpload = true;
    }

    void ensureHysteresisBuffers(ID3D12GraphicsCommandList* list, std::size_t neededSlots, std::uint64_t fence) {
        const auto required = std::max<std::size_t>(1, neededSlots);
        const auto requiredBytes = static_cast<std::uint64_t>(required) * sizeof(std::uint32_t);
        if (!hysteresisBuffers[0] || hysteresisCapacity < requiredBytes) {
            const auto grown = std::max({requiredBytes, hysteresisCapacity * 2, std::uint64_t{4096}});
            const auto oldCap = hysteresisCapacity;
            const bool preserve = oldCap > 0 && !hysteresisNeedsClear;
            for (int b = 0; b < 2; ++b) {
                auto next = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, grown, D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                if (preserve) {
                    if (hysteresisStates[b] != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                        const auto toSrc = transition(hysteresisBuffers[b].Get(), hysteresisStates[b], D3D12_RESOURCE_STATE_COPY_SOURCE);
                        list->ResourceBarrier(1, &toSrc);
                    }
                    list->CopyBufferRegion(next.Get(), 0, hysteresisBuffers[b].Get(), 0, oldCap);
                    // Zero the newly grown tail.
                    const auto tailBytes = grown - oldCap;
                    const auto staging = stage(tailBytes, fence);
                    std::memset(staging.data, 0, tailBytes);
                    list->CopyBufferRegion(next.Get(), oldCap, staging.resource, staging.offset, tailBytes);
                } else {
                    const auto staging = stage(grown, fence);
                    std::memset(staging.data, 0, grown);
                    list->CopyBufferRegion(next.Get(), 0, staging.resource, staging.offset, grown);
                }
                if (hysteresisBuffers[b]) deferredResources.push_back({std::move(hysteresisBuffers[b]), fence});
                hysteresisBuffers[b] = std::move(next);
                hysteresisStates[b] = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            hysteresisCapacity = grown;
            hysteresisNeedsClear = false;
            if (!preserve) dirtyHysteresisClearSlots.clear();
        } else if (hysteresisNeedsClear) {
            const auto staging = stage(hysteresisCapacity, fence);
            std::memset(staging.data, 0, hysteresisCapacity);
            std::array<D3D12_RESOURCE_BARRIER, 2> bars{};
            UINT nBars = 0;
            for (int b = 0; b < 2; ++b) {
                if (hysteresisStates[b] != D3D12_RESOURCE_STATE_COPY_DEST) {
                    bars[nBars++] = transition(hysteresisBuffers[b].Get(), hysteresisStates[b], D3D12_RESOURCE_STATE_COPY_DEST);
                    hysteresisStates[b] = D3D12_RESOURCE_STATE_COPY_DEST;
                }
            }
            if (nBars) list->ResourceBarrier(nBars, bars.data());
            for (int b = 0; b < 2; ++b)
                list->CopyBufferRegion(hysteresisBuffers[b].Get(), 0, staging.resource, staging.offset, hysteresisCapacity);
            hysteresisNeedsClear = false;
            dirtyHysteresisClearSlots.clear();
        }
    }

    void clearDirtyHysteresis(ID3D12GraphicsCommandList* list, std::uint64_t fence, int prevIdx, bool clearNext) {
        if (dirtyHysteresisClearSlots.empty()) return;
        std::ranges::sort(dirtyHysteresisClearSlots);
        const auto unique = std::ranges::unique(dirtyHysteresisClearSlots);
        dirtyHysteresisClearSlots.erase(unique.begin(), unique.end());
        std::array<D3D12_RESOURCE_BARRIER, 2> barriers{};
        UINT barrierCount{};
        const int buffers = clearNext ? 1 : 2;
        for (int i = 0; i < buffers; ++i) {
            const auto ping = prevIdx ^ i;
            auto& state = hysteresisStates[ping];
            if (state == D3D12_RESOURCE_STATE_COPY_DEST) continue;
            barriers[barrierCount++] = transition(hysteresisBuffers[ping].Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
            state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        if (barrierCount) list->ResourceBarrier(barrierCount, barriers.data());

        for (auto it = dirtyHysteresisClearSlots.begin(); it != dirtyHysteresisClearSlots.end();) {
            const auto first = *it++;
            auto last = first;
            while (it != dirtyHysteresisClearSlots.end() && *it == last + 1) last = *it++;
            const auto offset = std::uint64_t{first} * sizeof(UINT);
            const auto bytes = std::uint64_t{last - first + 1} * sizeof(UINT);
            if (offset >= hysteresisCapacity) break;
            const auto size = std::min(bytes, hysteresisCapacity - offset);
            UploadSlice zero{zeroStatsUpload.Get(), 0, nullptr};
            if (size > 256) {
                zero = stage(size, fence);
                std::memset(zero.data, 0, size);
            }
            for (int i = 0; i < buffers; ++i)
                list->CopyBufferRegion(hysteresisBuffers[prevIdx ^ i].Get(), offset, zero.resource, zero.offset, size);
        }
        dirtyHysteresisClearSlots.clear();
    }

    // Dirty-only upload of static GpuNodeRecords and range table. Camera movement does ZERO CPU work and uploads ZERO bytes!
    void uploadNodeRecords(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                           const V2PassOptions& options, std::uint64_t fence,
                           bool squareTerrainRadius, bool useMeshShaders) {
        const std::size_t count = resident.size();
        const auto hierarchyOptions = std::pair{options.enableLodSelection, options.debugLegacyReady};
        if (cachedHierarchyOptions != hierarchyOptions ||
            cachedTraceKeys != options.traceSelectedKeys ||
            cachedWatchedNode != options.watchedNode ||
            records.size() < std::max<std::size_t>(1, count)) {
            if (cachedHierarchyOptions && cachedHierarchyOptions != hierarchyOptions) reusableDepth = false;
            rebuildNodeHierarchy(options);
            cachedHierarchyOptions = hierarchyOptions;
            cachedTraceKeys = options.traceSelectedKeys;
            cachedWatchedNode = options.watchedNode;
        }

        ensureIndirectCapacity(*std::ranges::max_element(maxChannelDraws), fence, useMeshShaders);
        const auto drawCapacity = useMeshShaders ? indirectCapacity : std::min(indexedArgCapacity, indirectCapacity);
        for (auto& draws : maxChannelDraws) draws = std::min(draws, drawCapacity);
        ensureHysteresisBuffers(list, std::max<std::size_t>(1, count), fence);

        // Upload rangeBuffer (dirty slices only, or full on growth).
        if (rangeData.empty()) rangeData.push_back({});
        const auto rangeBytes = static_cast<std::uint64_t>(rangeData.size()) * sizeof(rangeData[0]);
        if (!clusterBuffer || clusterCapacity < rangeBytes || fullRangeUpload) {
            uploadTable(list, fence, clusterBuffer, clusterCapacity, rangeData.data(), rangeBytes,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            fullRangeUpload = false;
            dirtyRangeWrites.clear();
        } else if (!dirtyRangeWrites.empty()) {
            std::ranges::sort(dirtyRangeWrites);
            std::size_t merged = 0;
            for (const auto [offset, count] : dirtyRangeWrites) {
                if (merged && offset <= dirtyRangeWrites[merged - 1].first + dirtyRangeWrites[merged - 1].second) {
                    auto& [start, length] = dirtyRangeWrites[merged - 1];
                    length = std::max(start + length, offset + count) - start;
                } else {
                    dirtyRangeWrites[merged++] = {offset, count};
                }
            }
            dirtyRangeWrites.resize(merged);
            const auto toCopy = transition(clusterBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &toCopy);
            std::uint64_t totalDirtyBytes = 0;
            for (const auto& [off, cnt] : dirtyRangeWrites) totalDirtyBytes += static_cast<std::uint64_t>(cnt) * sizeof(rangeData[0]);
            const auto staging = stage(totalDirtyBytes, fence);
            std::uint64_t stagingCursor = 0;
            for (const auto& [off, cnt] : dirtyRangeWrites) {
                const auto sliceBytes = static_cast<std::uint64_t>(cnt) * sizeof(rangeData[0]);
                std::memcpy(staging.data + stagingCursor, rangeData.data() + off, sliceBytes);
                list->CopyBufferRegion(clusterBuffer.Get(), static_cast<std::uint64_t>(off) * sizeof(rangeData[0]),
                                       staging.resource, staging.offset + stagingCursor, sliceBytes);
                stagingCursor += sliceBytes;
            }
            const auto ready = transition(clusterBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &ready);
            dirtyRangeWrites.clear();
        }
        clusterRangeCount = static_cast<UINT>(rangeData.size());

        // Upload nodeBuffer (dirty slots only, or full on growth/rebuild).
        const auto nodeBytes = static_cast<std::uint64_t>(records.size()) * sizeof(GpuNodeRecord);
        if (!nodeBuffer || nodeBufferCapacity < nodeBytes || fullNodeUpload || dirtySlots.size() * 4 >= records.size()) {
            uploadTable(list, fence, nodeBuffer, nodeBufferCapacity, records.data(), nodeBytes,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            fullNodeUpload = false;
            for (const auto s : dirtySlots) if (s < slotDirty.size()) slotDirty[s] = 0;
            dirtySlots.clear();
        } else if (!dirtySlots.empty()) {
            std::ranges::sort(dirtySlots);
            const auto toCopy = transition(nodeBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &toCopy);
            const auto totalDirtyBytes = static_cast<std::uint64_t>(dirtySlots.size()) * sizeof(GpuNodeRecord);
            const auto staging = stage(totalDirtyBytes, fence);
            std::size_t idx = 0;
            std::uint64_t stagingCursor = 0;
            while (idx < dirtySlots.size()) {
                const auto first = dirtySlots[idx];
                std::size_t run = 1;
                while (idx + run < dirtySlots.size() && dirtySlots[idx + run] == first + run) ++run;
                const auto runBytes = static_cast<std::uint64_t>(run) * sizeof(GpuNodeRecord);
                std::memcpy(staging.data + stagingCursor, records.data() + first, runBytes);
                list->CopyBufferRegion(nodeBuffer.Get(), static_cast<std::uint64_t>(first) * sizeof(GpuNodeRecord),
                                       staging.resource, staging.offset + stagingCursor, runBytes);
                for (std::size_t k = 0; k < run; ++k) {
                    const auto s = first + k;
                    if (s < slotDirty.size()) slotDirty[s] = 0;
                }
                stagingCursor += runBytes;
                idx += run;
            }
            const auto ready = transition(nodeBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &ready);
            dirtySlots.clear();
        }

        // Diagnostic cut trace (only runs on explicit requestCutTrace() calls in tests/diagnostics).
        if (std::exchange(traceCut, false)) {
            tracedCut.clear();
            const float projY = std::abs(view.lodProjReverseZ[5]);
            const float focalLengthPx = projY * std::min(view.viewport.Height, 1080.0F) * 0.5F;
            const float effSubdivide = options.subdividePxSq * budgetInfo.errorScale;
            const auto planes = extractFrustumPlanes(storeMatrix(XMMatrixMultiply(
                loadMatrix(view.view), loadMatrix(view.lodProjReverseZ))));
            const auto evalNode = [&](std::size_t idx, std::array<float, 3>& lo, std::array<float, 3>& hi, float& errPxSq) {
                const auto& node = resident[idx];
                const float scale = static_cast<float>(1ULL << node.key.lod);
                const float rx = static_cast<float>(static_cast<double>(node.origin[0]) - view.cameraPosDouble[0]);
                const float ry = static_cast<float>(static_cast<double>(node.origin[1]) - view.cameraPosDouble[1]);
                const float rz = static_cast<float>(static_cast<double>(node.origin[2]) - view.cameraPosDouble[2]);
                lo = {rx + node.minCell[0] * scale, ry + node.minCell[1] * scale, rz + node.minCell[2] * scale};
                hi = {rx + node.maxCell[0] * scale, ry + node.maxCell[1] * scale, rz + node.maxCell[2] * scale};
                float d2 = 0.0F;
                for (unsigned a = 0; a < 3; ++a) { const float n = std::clamp(0.0F, lo[a], hi[a]); d2 += n * n; }
                const float num = scale * focalLengthPx;
                errPxSq = num * num / std::max(1.0F, d2);
                if (options.blockDetailDistance > 0.0F && !options.debugLegacyProjectedError) {
                    const bool shoreline = node.channelCounts[2] && (node.channelCounts[0] || node.channelCounts[1]);
                    const float reach = options.blockDetailDistance * (shoreline && node.key.lod <= 2 ? 1.25F : 1.0F);
                    const float e = scale * reach;
                    errPxSq = std::max(errPxSq, e * e / std::max(1.0F, d2));
                }
            };
            const auto wants = [&](std::size_t idx, float errPxSq) {
                const auto& r = records[idx];
                return resident[idx].key.lod > 0 && ((r.hierarchy[0] & 16u) || errPxSq > effSubdivide);
            };
            const auto yields = [&](std::size_t idx, float errPxSq) {
                const auto mask = records[idx].hierarchy[1] & 255u;
                return mask && wants(idx, errPxSq) && ((records[idx].hierarchy[1] >> 8) & mask) == mask;
            };
            const auto visible = [&](const std::array<float, 3>& lo, const std::array<float, 3>& hi) {
                const float x = std::abs(std::clamp(0.F, lo[0], hi[0]));
                const float z = std::abs(std::clamp(0.F, lo[2], hi[2]));
                const float radius = squareTerrainRadius ? view.terrainRadius : options.maxRadiusBlocks;
                if (radius > 0 && (squareTerrainRadius ? std::max(x, z) : std::hypot(x, z)) > radius) return false;
                return !std::ranges::any_of(planes, [&](const auto& p) {
                    return p[0]*(p[0]>=0 ? hi[0] : lo[0]) + p[1]*(p[1]>=0 ? hi[1] : lo[1]) +
                        p[2]*(p[2]>=0 ? hi[2] : lo[2]) + p[3] < 0;
                });
            };
            for (std::size_t i = 0; i < count; ++i) {
                const auto& r = records[i];
                if (!resident[i].active || resident[i].knownEmpty || !resident[i].quadCapacity) continue;
                std::array<float, 3> lo, hi;
                float errPxSq = 0.0F;
                evalNode(i, lo, hi, errPxSq);
                if (!visible(lo, hi)) continue;
                if (options.enableLodSelection && (yields(i, errPxSq) ||
                    (options.waitForFineCoverage && (r.hierarchy[1] & 255u) && wants(i, errPxSq)))) continue;
                bool covered = false;
                if (options.enableLodSelection) {
                    auto slot = r.hierarchy[2];
                    auto ownOctant = (r.hierarchy[1] >> 16U) & 255U;
                    for (unsigned hop = 0; hop < kV2MaxLod && slot < count; ++hop) {
                        const auto& ancestor = records[slot];
                        std::array<float, 3> aLo, aHi;
                        float aErr = 0.0F;
                        evalNode(slot, aLo, aHi, aErr);
                        const bool hasFaces = (ancestor.hierarchy[1] >> 24U) & ownOctant;
                        const bool yieldedOctant = wants(slot, aErr) && (ancestor.hierarchy[0] & 64u) &&
                            ((ancestor.hierarchy[1] >> 8U) & ownOctant);
                        if (hasFaces && !yieldedOctant && (ancestor.hierarchy[0] & 17u) == 1u && visible(aLo, aHi) && !yields(slot, aErr) &&
                            !(options.waitForFineCoverage && (ancestor.hierarchy[1] & 255u) && wants(slot, aErr))) {
                            covered = true;
                            break;
                        }
                        ownOctant = (ancestor.hierarchy[1] >> 16U) & 255U;
                        slot = ancestor.hierarchy[2];
                    }
                }
                if (!covered) tracedCut.push_back({resident[i].key, static_cast<std::uint8_t>(r.hierarchy[1]),
                    static_cast<std::uint8_t>(r.hierarchy[1] >> 8), errPxSq, effSubdivide});
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle(UINT index) const noexcept {
        auto h = srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(index) * srvStride;
        return h;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE staticViewHandle(StaticView view, UINT index = 0) const noexcept {
        auto h = staticCpuViews->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot(view) + index) * srvStride;
        return h;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE depthViewHandle(DepthView view, UINT index = 0) const noexcept {
        auto h = surfaces.depthViews->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot(view) + index) * srvStride;
        return h;
    }

    void initFixedStaticViews() {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kDrawBufferBytes / sizeof(UINT);
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(drawCountsBuffer.Get(), nullptr, &u, staticViewHandle(StaticView::CountsUav));

        u.Buffer.NumElements = 4;
        device->CreateUnorderedAccessView(hierCountersBuffer.Get(), nullptr, &u, staticViewHandle(StaticView::HierCountersUav));

        u = {};
        u.Format = DXGI_FORMAT_UNKNOWN;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kMaxPageMissRequests;
        u.Buffer.StructureByteStride = sizeof(GpuPageMissRequest);
        device->CreateUnorderedAccessView(pageRequestsBuffer.Get(), nullptr, &u, staticViewHandle(StaticView::Requests));

        u.Buffer.NumElements = 1;
        u.Buffer.StructureByteStride = sizeof(GpuCullStats);
        device->CreateUnorderedAccessView(cullStatsBuffer.Get(), nullptr, &u, staticViewHandle(StaticView::CullStats));
        u.Buffer.StructureByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        device->CreateUnorderedAccessView(nullptr, nullptr, &u, staticViewHandle(StaticView::NullDrawArgs));

        D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
        texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        texSrv.Texture2D.MipLevels = 1;
        texSrv.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(dummyFloatTex.Get(), &texSrv, staticViewHandle(StaticView::DummyFloat));
        device->CreateShaderResourceView(nullptr, &texSrv, staticViewHandle(StaticView::NullFloat));
        texSrv.Format = DXGI_FORMAT_R32G32_FLOAT;
        device->CreateShaderResourceView(dummyHalfTex.Get(), &texSrv, staticViewHandle(StaticView::DummyHalf));
        device->CreateShaderResourceView(nullptr, &texSrv, staticViewHandle(StaticView::NullRg));
        texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateShaderResourceView(dummyRgbaTex.Get(), &texSrv, staticViewHandle(StaticView::DummyRgba));
        texSrv.Format = DXGI_FORMAT_R8_UNORM;
        device->CreateShaderResourceView(nullptr, &texSrv, staticViewHandle(StaticView::NullR8));

        D3D12_UNORDERED_ACCESS_VIEW_DESC texUav{};
        texUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        texUav.Format = DXGI_FORMAT_R32G32_FLOAT;
        device->CreateUnorderedAccessView(nullptr, nullptr, &texUav, staticViewHandle(StaticView::NullHalfUav));
        texUav.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateUnorderedAccessView(nullptr, nullptr, &texUav, staticViewHandle(StaticView::NullFloatUav));

        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
        rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        rawSrv.Buffer.NumElements = 4;
        device->CreateShaderResourceView(zeroStatsUpload.Get(), &rawSrv, staticViewHandle(StaticView::Zero));
        device->CreateShaderResourceView(hierCountersBuffer.Get(), &rawSrv, staticViewHandle(StaticView::HierCountersSrv));
        rawSrv.Buffer.NumElements = kDrawBufferBytes / sizeof(UINT);
        device->CreateShaderResourceView(drawCountsBuffer.Get(), &rawSrv, staticViewHandle(StaticView::CountsSrv));
        device->CreateShaderResourceView(nullptr, &rawSrv, staticViewHandle(StaticView::NullRaw));
        staticFixedViewsReady = true;
    }

    void refreshStaticBufferViews() {
        // Dynamic slots: 0..3=argBuffers UAV, 7..8=hyst UAV, 9=drawMeta UAV, 10=mega SRV, 11=style SRV,
        // 12=atlas SRV, 13=drawMeta SRV, 14..15=hyst SRV, 16..17=hyst Raw UAV, 33=node SRV, 34=cluster SRV.
        if (!staticFixedViewsReady) initFixedStaticViews();
        if (cachedIndirectCap != indirectCapacity || cachedArg0Ptr != argBuffers[0].Get() || cachedDrawMetaPtr != drawMetaBuffer.Get()) {
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
                u.Format = DXGI_FORMAT_UNKNOWN;
                u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                u.Buffer.NumElements = indexedArgCapacity ? indexedArgCapacity * (ch == 0 ? 5 : 1) : 1;
                u.Buffer.StructureByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
                device->CreateUnorderedAccessView(argBuffers[ch].Get(), nullptr, &u, staticViewHandle(StaticView::ArgOpaque, static_cast<UINT>(ch)));
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC dmUav{};
            dmUav.Format = DXGI_FORMAT_UNKNOWN;
            dmUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            dmUav.Buffer.NumElements = indirectCapacity * kDrawBins;
            dmUav.Buffer.StructureByteStride = sizeof(GpuDrawMeta);
            device->CreateUnorderedAccessView(drawMetaBuffer.Get(), nullptr, &dmUav, staticViewHandle(StaticView::DrawMetaUav));

            D3D12_SHADER_RESOURCE_VIEW_DESC dmSrv{};
            dmSrv.Format = DXGI_FORMAT_UNKNOWN;
            dmSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            dmSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            dmSrv.Buffer.NumElements = indirectCapacity * kDrawBins;
            dmSrv.Buffer.StructureByteStride = sizeof(GpuDrawMeta);
            device->CreateShaderResourceView(drawMetaBuffer.Get(), &dmSrv, staticViewHandle(StaticView::DrawMeta));
            cachedIndirectCap = indirectCapacity;
            cachedArg0Ptr = argBuffers[0].Get();
            cachedDrawMetaPtr = drawMetaBuffer.Get();
        }
        if (cachedHystCap != hysteresisCapacity || cachedHyst0Ptr != hysteresisBuffers[0].Get()) {
            const UINT elems = static_cast<UINT>(hysteresisCapacity / sizeof(std::uint32_t));
            D3D12_UNORDERED_ACCESS_VIEW_DESC hUav{};
            hUav.Format = DXGI_FORMAT_UNKNOWN;
            hUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            hUav.Buffer.NumElements = elems;
            hUav.Buffer.StructureByteStride = sizeof(std::uint32_t);
            D3D12_SHADER_RESOURCE_VIEW_DESC hSrv{};
            hSrv.Format = DXGI_FORMAT_UNKNOWN;
            hSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            hSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            hSrv.Buffer.NumElements = elems;
            hSrv.Buffer.StructureByteStride = sizeof(std::uint32_t);
            for (UINT i = 0; i < 2; ++i) {
                device->CreateUnorderedAccessView(hysteresisBuffers[i].Get(), nullptr, &hUav, staticViewHandle(StaticView::HystUav0, i));
                device->CreateShaderResourceView(hysteresisBuffers[i].Get(), &hSrv, staticViewHandle(StaticView::HystSrv0, i));
                auto clear = hUav;
                clear.Format = DXGI_FORMAT_R32_TYPELESS;
                clear.Buffer.StructureByteStride = 0;
                clear.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device->CreateUnorderedAccessView(hysteresisBuffers[i].Get(), nullptr, &clear, staticViewHandle(StaticView::HystClear0, i));
            }
            cachedHystCap = hysteresisCapacity;
            cachedHyst0Ptr = hysteresisBuffers[0].Get();
        }
        if (cachedMegaCap != megaCapacityBytes || cachedMegaPtr != megaBuffer.Get()) {
            D3D12_SHADER_RESOURCE_VIEW_DESC mSrv{};
            mSrv.Format = DXGI_FORMAT_R32_TYPELESS;
            mSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            mSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            mSrv.Buffer.NumElements = static_cast<UINT>(megaCapacityBytes / 4ULL);
            mSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            device->CreateShaderResourceView(megaBuffer.Get(), &mSrv, staticViewHandle(StaticView::Mega));
            cachedMegaCap = megaCapacityBytes;
            cachedMegaPtr = megaBuffer.Get();
        }
        if (cachedStylePtr != styleBuffer.Get() || cachedStyleCount != styleCount) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sSrv{};
            sSrv.Format = DXGI_FORMAT_UNKNOWN;
            sSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sSrv.Buffer.NumElements = styleCount;
            sSrv.Buffer.StructureByteStride = sizeof(GpuQuadStyle);
            device->CreateShaderResourceView(styleBuffer.Get(), &sSrv, staticViewHandle(StaticView::Style));
            cachedStylePtr = styleBuffer.Get();
            cachedStyleCount = styleCount;
        }
        if (cachedAtlasPtr != atlasBuffer.Get() || !cachedAtlasReady) {
            auto* meta = atlasBuffer.Get();
            D3D12_SHADER_RESOURCE_VIEW_DESC aSrv{};
            aSrv.Format = DXGI_FORMAT_UNKNOWN;
            aSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            aSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            aSrv.Buffer.StructureByteStride = sizeof(UINT) * 2;
            aSrv.Buffer.NumElements = meta ? static_cast<UINT>(meta->GetDesc().Width / aSrv.Buffer.StructureByteStride) : 1u;
            device->CreateShaderResourceView(meta, &aSrv, staticViewHandle(StaticView::AtlasMeta));
            cachedAtlasPtr = meta;
            cachedAtlasReady = true;
        }
        const UINT nodeElems = static_cast<UINT>(std::max<std::size_t>(1, resident.size()));
        if (cachedNodePtr != nodeBuffer.Get() || cachedNodeCount != nodeElems) {
            D3D12_SHADER_RESOURCE_VIEW_DESC nSrv{};
            nSrv.Format = DXGI_FORMAT_UNKNOWN;
            nSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            nSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nSrv.Buffer.NumElements = nodeElems;
            nSrv.Buffer.StructureByteStride = sizeof(GpuNodeRecord);
            device->CreateShaderResourceView(nodeBuffer.Get(), &nSrv, staticViewHandle(StaticView::Nodes));
            cachedNodePtr = nodeBuffer.Get();
            cachedNodeCount = nodeElems;
        }
        if (cachedClusterPtr != clusterBuffer.Get() || cachedClusterCount != clusterRangeCount) {
            D3D12_SHADER_RESOURCE_VIEW_DESC cSrv{};
            cSrv.Format = DXGI_FORMAT_UNKNOWN;
            cSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            cSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            cSrv.Buffer.NumElements = clusterRangeCount;
            cSrv.Buffer.StructureByteStride = sizeof(rangeData[0]);
            device->CreateShaderResourceView(clusterBuffer.Get(), &cSrv, staticViewHandle(StaticView::Cluster));
            cachedClusterPtr = clusterBuffer.Get();
            cachedClusterCount = clusterRangeCount;
        }
    }

    void refreshHierarchyViews() {
        // Slots 35=childRange SRV, 36=childSlots SRV, 37..38=hierQueue[0..1] UAV, 39=candidateSlots UAV, 40=candidateSlots SRV.
        const UINT nodeElems = static_cast<UINT>(std::max<std::size_t>(1, resident.size()));
        if (childRangeBuffer && (cachedChildRangePtr != childRangeBuffer.Get() || cachedChildRangeCount != nodeElems)) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.NumElements = nodeElems;
            srv.Buffer.StructureByteStride = sizeof(treeRanges[0]);
            device->CreateShaderResourceView(childRangeBuffer.Get(), &srv, staticViewHandle(StaticView::ChildRanges));
            cachedChildRangePtr = childRangeBuffer.Get();
            cachedChildRangeCount = nodeElems;
        }
        const UINT cElems = std::max(1u, childSlotCount);
        if (childSlotsBuffer && (cachedChildSlotsPtr != childSlotsBuffer.Get() || cachedChildSlotsCount != cElems)) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.NumElements = cElems;
            srv.Buffer.StructureByteStride = sizeof(std::uint32_t);
            device->CreateShaderResourceView(childSlotsBuffer.Get(), &srv, staticViewHandle(StaticView::ChildSlots));
            cachedChildSlotsPtr = childSlotsBuffer.Get();
            cachedChildSlotsCount = cElems;
        }
        if (hierQueueBuffers[0] && (cachedHierCap != hierQueueCapacity || cachedHierQ0Ptr != hierQueueBuffers[0].Get())) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_UNKNOWN;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = hierQueueCapacity;
            uav.Buffer.StructureByteStride = sizeof(std::uint32_t);
            device->CreateUnorderedAccessView(hierQueueBuffers[0].Get(), nullptr, &uav, staticViewHandle(StaticView::Queue0));
            device->CreateUnorderedAccessView(hierQueueBuffers[1].Get(), nullptr, &uav, staticViewHandle(StaticView::Queue1));
            device->CreateUnorderedAccessView(candidateSlotsBuffer.Get(), nullptr, &uav, staticViewHandle(StaticView::CandidateUav));
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.NumElements = hierQueueCapacity;
            srv.Buffer.StructureByteStride = sizeof(std::uint32_t);
            device->CreateShaderResourceView(candidateSlotsBuffer.Get(), &srv, staticViewHandle(StaticView::CandidateSrv));
            cachedHierCap = hierQueueCapacity;
            cachedHierQ0Ptr = hierQueueBuffers[0].Get();
        }
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle(UINT index) const noexcept {
        auto h = srvHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(index) * srvStride;
        return h;
    }

    void recordPass(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                    const HostFrameAttachments& attachments, const V2PassOptions& options,
                    ID3D12CommandQueue* timestampQueue) {
        if (!list) throw std::invalid_argument("recordPass requires a valid command list");
        const UINT ringIdx = nextFrameIndex % kFrameRingCount;
        auto& frameSlot = frames[ringIdx];
        if (frameSlot.fence > completed) throw std::logic_error("V2 frame slot is still in flight");
        if (budgetMode != options.quality.vramBudgetMode) {
            budgetMode = options.quality.vramBudgetMode;
            refreshBudget(nullptr);
        }
        const UINT width = std::max(1U, static_cast<UINT>(std::lround(view.viewport.Width)));
        const UINT height = std::max(1U, static_cast<UINT>(std::lround(view.viewport.Height)));
        const float lodScale = (attachments.shaderpackTarget != nullptr || attachments.arke.has_value() || attachments.inspectLodDepth != nullptr)
            ? 1.0F : lodRenderScaleFactor(options.quality.lodRenderScale);
        const UINT lodWidth = std::max(1U, static_cast<UINT>(std::lround(width * lodScale)));
        const UINT lodHeight = std::max(1U, static_cast<UINT>(std::lround(height * lodScale)));
        const auto fence = attachments.submissionFence;
        enableMegaTiles(list, timestampQueue, fence);
        latestSubmission = std::max(latestSubmission, fence);

        if (timestampQueue && timestampFrequency == 0) {
            UINT64 freq{};
            if (SUCCEEDED(timestampQueue->GetTimestampFrequency(&freq))) {
                timestampFrequency = freq;
            }
        }

        maintainUploadRing();
        ensureSurfaces(lodWidth, lodHeight, fence, attachments.shaderpackTarget != nullptr || attachments.arke.has_value());
        uploadStylesAndAtlasIfNeeded(list, fence);

        frameSlot.epoch = worldEpoch;
        frameSlot.depthCameraQpc = view.depthCameraQpc;
        frameSlot.latestCameraQpc = view.latestCameraQpc;
        frameSlot.cameraPosition = view.cameraPosDouble;
        frameSlot.traceSelectedKeys = options.traceSelectedKeys;
        frameSlot.retainCaptureStats = options.retainCaptureStats;
        frameSlot.watchedNode = options.watchedNode;
        frameSlot.hasTimestamps = timestampsSupported && timestampFrequency > 0;
        const UINT tsBase = ringIdx * kTimestampCount;

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 0);
        }

        compactMegaBuffer(list, fence);
        shrinkMegaBuffer(list, fence);

        // 兼容合成按水平正方形裁剪；选层阶段不能先裁掉对角区域。
        const bool squareTerrainRadius = !attachments.shaderpackTarget && !attachments.arke.has_value() && options.compositeToHost &&
            attachments.rtvFormat != DXGI_FORMAT_UNKNOWN && view.terrainRadius > 0.0F;
        const bool useMeshShaders = meshShadersAvailable && !options.debugDisableMeshShaders;
        uploadNodeRecords(list, view, options, fence, squareTerrainRadius, useMeshShaders);
        frameSlot.geometryPath = useMeshShaders ? detail::GeometryPath::MeshBatched : detail::GeometryPath::Indexed;
        if (!useMeshShaders) ensureDrawIdBuffer(list, fence);

        if (megaBufferState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            const auto b = transition(megaBuffer.Get(), megaBufferState,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &b);
            megaBufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }

        const UINT descBase = ringIdx * kMaxDescriptorsPerFrame;
        UINT nextDesc = descBase;
        const auto allocDesc = [&](UINT n = 1) -> UINT {
            if (n > descBase + kMaxDescriptorsPerFrame - nextDesc)
                throw std::length_error("V2 frame descriptor heap exhausted");
            const UINT first = nextDesc;
            nextDesc += n;
            return first;
        };

        ID3D12DescriptorHeap* heaps[]{srvHeap.Get()};
        list->SetDescriptorHeaps(1, heaps);

        // Compute current camera viewProj (Reverse-Z for LOD draw).
        const XMMATRIX viewMat = loadMatrix(view.view);
        auto lodProjection = view.lodProjReverseZ;
        const bool timedVoxy = attachments.shaderpackTarget && attachments.shaderpackTranslucentTarget &&
            attachments.shaderpackTranslucentRtv.ptr && attachments.shaderpackTarget->GetDesc().Width >= 7;
        std::array<float,3> raster{1,0,0};
        if (timedVoxy && attachments.shaderpackTiming) {
            readTiming(list, attachments, frameSlot);
            raster = voxyRaster(attachments.shaderpackIdentity, width);
        }
        if (attachments.shaderpackTarget) {
            // 给光影重投影留出边缘余量；裁剪、绘制和投影帧头使用同一个矩阵。
            const auto* previous = hasPrevFrameDepth ? &prevView : nullptr;
            std::array<float,2> guardScale{1,1};
            if (timedVoxy) {
                if (!previous || voxyGuard.identity != attachments.shaderpackIdentity) {
                    voxyGuard = {};
                    voxyGuard.identity = attachments.shaderpackIdentity;
                    previous = nullptr;
                }
                voxyGuard.apply(lodProjection,view,previous);
            } else {
                guardScale = legacyShaderpackGuard(view,previous);
            }
            for (std::size_t row = 0; row < 4; ++row) {
                lodProjection[4 * row] *= guardScale[0];
                lodProjection[4 * row + 1] *= guardScale[1];
                lodProjection[4 * row] += raster[1] * lodProjection[4 * row + 3];
                lodProjection[4 * row + 1] += raster[2] * lodProjection[4 * row + 3];
            }
        }
        const auto lodProj = loadMatrix(lodProjection);
        const Matrix4 lodViewProj = storeMatrix(XMMatrixMultiply(viewMat, lodProj));
        const Matrix4 sceneViewProj = storeMatrix(XMMatrixMultiply(viewMat, loadMatrix(view.proj)));

        // Determine Hi-Z depth source & detect camera teleport / fast turn for prev-frame LOD depth safety.
        const bool hasTranslucent = maxChannelDraws[3] != 0;
        const bool exportingShaderpack = (attachments.shaderpackTarget != nullptr);
        const bool arkeExport = attachments.arke.has_value();
        // Smaller targets cannot advertise the material format in header texel (4,0).
        const bool dualExport = exportingShaderpack && attachments.shaderpackTranslucentTarget && attachments.shaderpackTranslucentRtv.ptr;
        const bool exportMaterialIds = exportingShaderpack && (dualExport || attachments.shaderpackMaterialIds) &&
                                       attachments.shaderpackTarget->GetDesc().Width >= 5;
        const auto activeMode = view.activeRenderMode.value_or(mode);
        const bool hostDepthUsable = options.enableHiZ && options.useHostDepthForHiZ &&
            activeMode != RenderMode::VanillaClassicDx12 && !exportingShaderpack &&
            attachments.sceneDepthSrv.has_value() && attachments.sceneDepthComputeReadable &&
            attachments.hostSampleCount == 1 && !attachments.hostDsv.has_value() && !view.scaledSceneDepth &&
            lodWidth == width && lodHeight == height;
        const bool canSaveDepth = options.enableHiZ && !hostDepthUsable && !view.shaderpackUncertainView &&
            (!exportingShaderpack || (dualExport && attachments.shaderpackTiming && timingIdentity == attachments.shaderpackIdentity &&
                timingPacket[3] == -8192.f && timingPacket[0] > 0 && float(exportSerial + 1) - timingPacket[0] >= 1.f &&
                float(exportSerial + 1) - timingPacket[0] <= 16.f));
        const float moved = static_cast<float>(std::hypot(view.cameraPosDouble[0] - prevCameraPos[0],
            view.cameraPosDouble[1] - prevCameraPos[1], view.cameraPosDouble[2] - prevCameraPos[2]));
        const float fDot = view.view[2]*prevView[2] + view.view[6]*prevView[6] + view.view[10]*prevView[10];
        const bool continuous = !view.hostPresent || (prevPresent && *view.hostPresent == *prevPresent + 1);
        const bool scopedView = std::abs(view.proj[5]) > kScopedProjectionScale;
        static constexpr std::array<float, 5> kPerfErrorScales{1.0F, 1.35F, 1.85F, 2.6F, 3.6F};
        const float perfErrorScale = scopedView ? 1.0F : kPerfErrorScales[std::min<std::size_t>(perfTier, kPerfErrorScales.size() - 1)];
        const float effErrorScale = std::max(budgetInfo.errorScale, perfErrorScale);
        const float effBlockDetail = (effErrorScale > 1.01F && options.blockDetailDistance > 0.0F)
            ? (options.blockDetailDistance / std::sqrt(effErrorScale)) : options.blockDetailDistance;
        const float nativeDist = std::max(view.classicFogDistance, view.shadedFogDistance);
        const float innerNativeRelaxRadius = (!scopedView && options.enableLodSelection && nativeDist >= 256.0F)
            ? std::min(nativeDist * 0.55F, nativeDist - 96.0F) : 0.0F;
        const float projY = std::abs(view.lodProjReverseZ[5]);
        const float focalLengthPx = projY * std::min(view.viewport.Height, 1080.0F) * 0.5F;
        if (!options.enableLodSelection || options.debugLegacyProjectedError) {
            retainedFocalPx = 0.0F;
        } else if (scopedView) {
            retainedFocalPx = std::max(retainedFocalPx, focalLengthPx);
        } else if (retainedFocalPx > focalLengthPx * 1.05F) {
            if (effErrorScale > 1.05F) {
                retainedFocalPx = std::max(focalLengthPx, retainedFocalPx * 0.85F);
            } else if (moved > 0.0F) {
                retainedFocalPx = std::max(focalLengthPx, retainedFocalPx * std::exp(-moved / 256.0F));
            }
            if (retainedFocalPx <= focalLengthPx * 1.05F) retainedFocalPx = 0.0F;
        } else {
            retainedFocalPx = 0.0F;
        }
        const float retainedFocalScaleSq = (!scopedView && retainedFocalPx > focalLengthPx * 1.05F && focalLengthPx > 1.0F)
            ? std::min(256.0F, (retainedFocalPx / focalLengthPx) * (retainedFocalPx / focalLengthPx))
            : 0.0F;
        const HistoryCut currentCut{view.terrainRadius, options.maxRadiusBlocks,
            options.subdividePxSq * effErrorScale, options.coarsenPxSq * effErrorScale,
            effBlockDetail, innerNativeRelaxRadius, std::round(retainedFocalScaleSq),
            options.waitForFineCoverage, options.debugLegacyProjectedError};
        const bool prevDepthUsable = canSaveDepth && hasPrevFrameDepth && reusableDepth && continuous &&
            prevMode == activeMode && previousCut == currentCut && prevGeneration == attachments.resourceGeneration &&
            prevPackIdentity == attachments.shaderpackIdentity && moved < 8.0f && fDot > 0.96f &&
            view.lodProjReverseZ[0] == prevProjection[0] && view.lodProjReverseZ[5] == prevProjection[5];
        frameSlot.usedOpaqueHistory = prevDepthUsable;
        const bool runHiZ = hostDepthUsable || prevDepthUsable;
        const bool twoPhaseHiZ = options.enableHiZ && !runHiZ && hasPrevVisible && !resident.empty() &&
            (resident.size() >= 1024 || options.debugForceTwoPhaseHiZ);
        frameSlot.usedTwoPhaseHiZ = twoPhaseHiZ;
        const bool hiZIsReverseZ = hostDepthUsable ? view.sceneDepthIsReverseZ : true;
        const auto hiZViewProj = hostDepthUsable ? sceneViewProj :
            historyProjection(prevLodViewProj, view.cameraPosDouble, prevCameraPos);
        // During translation a close occluder can move many pixels by parallax. Reject
        // depths nearer than 32 blocks and widen the tested footprint by that worst-case shift.
        const float motion = prevDepthUsable ? moved : 0.f;
        const float minAxisDepth = 32.f;
        const float clipW = std::copysign(minAxisDepth, prevProjection[11]);
        const float maxDepth = motion > 0.f ? (clipW * prevProjection[10] + prevProjection[14]) /
            (clipW * prevProjection[11] + prevProjection[15]) : 1.f;

        const auto reduceHiZTail = [&] {
            list->SetPipelineState(hiZReducePso.Get());
            for (UINT pass = 0; pass < surfaces.tailGroups.size(); ++pass) {
                const UINT groups = surfaces.tailGroups[pass];
                if (!groups) break;
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = surfaces.hiZ.Get();
                list->ResourceBarrier(1, &barrier);
                list->SetComputeRoot32BitConstant(0, pass == 0 ? 5u : 9u, 8);
                list->Dispatch(std::min(1024u, groups), (groups + 1023u) / 1024u, 1);
            }
        };

        // 1. Build Hi-Z Pyramid (if enabled and depth source is valid)
        if (runHiZ) {
            if (hostDepthUsable) {
                hiZBuiltFromOpaque = false;
                const UINT srcSrvIdx = allocDesc(2);
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx + 0), *attachments.sceneDepthSrv,
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx + 1), staticViewHandle(StaticView::DummyHalf),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                const auto uavs = allocDesc(kHiZViews + 1);
                device->CopyDescriptorsSimple(kHiZViews, cpuHandle(uavs), depthViewHandle(DepthView::HiZMip0),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(uavs + kHiZViews), staticViewHandle(StaticView::NullHalfUav),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                const auto toUav = transition(surfaces.hiZ.Get(), surfaces.hiZState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list->ResourceBarrier(1, &toUav);
                list->SetComputeRootSignature(hiZRoot.Get());
                list->SetPipelineState(hiZCopyPso.Get());
                const std::array<UINT,8> constants{width,height,surfaces.baseWidth,surfaces.baseHeight,
                    UINT(hiZIsReverseZ),UINT(view.flipHostTexturesY),surfaces.hiZMips,std::bit_cast<UINT>(maxDepth)};
                list->SetComputeRoot32BitConstants(0, 8, constants.data(), 0);
                list->SetComputeRootDescriptorTable(1, gpuHandle(srcSrvIdx));
                list->SetComputeRootDescriptorTable(2, gpuHandle(uavs));
                list->Dispatch((surfaces.baseWidth + 15) / 16, (surfaces.baseHeight + 15) / 16, 1);
                reduceHiZTail();
                surfaces.hiZState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const auto readable = transition(surfaces.hiZ.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, surfaces.hiZState);
                list->ResourceBarrier(1, &readable);
            } else if (!hiZBuiltFromOpaque || motion > 0.0F) {
                // Moving camera: filter half-res (min, max) opaque history with motion maxDepth (4x fewer reads, bit-exact).
                const UINT srcSrvIdx = allocDesc(2);
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx + 0), staticViewHandle(StaticView::DummyFloat),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const auto halfSrv = depthViewHandle(DepthView::History);
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx + 1), halfSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                const auto uavs = allocDesc(kHiZViews + 1);
                device->CopyDescriptorsSimple(kHiZViews, cpuHandle(uavs), depthViewHandle(DepthView::HiZMip0),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(uavs + kHiZViews), staticViewHandle(StaticView::NullHalfUav),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                std::array<D3D12_RESOURCE_BARRIER, 2> beginBuild{};
                UINT barriers = 0;
                if (surfaces.opaqueHistoryHalfState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                    beginBuild[barriers++] = transition(surfaces.opaqueHistoryHalf.Get(), surfaces.opaqueHistoryHalfState,
                                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    surfaces.opaqueHistoryHalfState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                }
                beginBuild[barriers++] = transition(surfaces.hiZ.Get(), surfaces.hiZState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list->ResourceBarrier(barriers, beginBuild.data());
                list->SetComputeRootSignature(hiZRoot.Get());
                list->SetPipelineState(hiZFilterPso.Get());
                const std::array<UINT,8> constants{lodWidth,lodHeight,surfaces.baseWidth,surfaces.baseHeight,
                    1u,0u,surfaces.hiZMips,std::bit_cast<UINT>(maxDepth)};
                list->SetComputeRoot32BitConstants(0, 8, constants.data(), 0);
                list->SetComputeRootDescriptorTable(1, gpuHandle(srcSrvIdx));
                list->SetComputeRootDescriptorTable(2, gpuHandle(uavs));
                list->Dispatch((surfaces.baseWidth + 15) / 16, (surfaces.baseHeight + 15) / 16, 1);
                reduceHiZTail();
                surfaces.hiZState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const auto readable = transition(surfaces.hiZ.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, surfaces.hiZState);
                list->ResourceBarrier(1, &readable);
            }
            // Else: stationary prevDepthUsable with hiZBuiltFromOpaque == true -> surfaces.hiZ is ALREADY ready (0 work!).
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 1);
        }

        const int prevHystIdx = hysteresisIndex;
        const int nextHystIdx = hysteresisIndex ^ 1;
        const bool useHierarchy = !resident.empty() && options.enableLodSelection &&
            !options.traceSelectedKeys && !options.watchedNode.has_value() &&
            (resident.size() >= 256 || options.debugForceHierarchicalTraversal);
        const bool clearNextHysteresis = !resident.empty() && (useHierarchy || twoPhaseHiZ);
        clearDirtyHysteresis(list, fence, prevHystIdx, clearNextHysteresis);
        refreshStaticBufferViews();

        // 2. Zero drawCounts, cullStats (and nextHysteresis when sparse hierarchy/two-phase runs) before Compute Select & Cull.
        {
            std::array<D3D12_RESOURCE_BARRIER, 2> bars{};
            UINT nBars = 0;
            if (drawCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
                bars[nBars++] = transition(drawCountsBuffer.Get(), drawCountsState, D3D12_RESOURCE_STATE_COPY_DEST);
                drawCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (cullStatsState != D3D12_RESOURCE_STATE_COPY_DEST) {
                bars[nBars++] = transition(cullStatsBuffer.Get(), cullStatsState, D3D12_RESOURCE_STATE_COPY_DEST);
                cullStatsState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (nBars) list->ResourceBarrier(nBars, bars.data());
            list->CopyBufferRegion(drawCountsBuffer.Get(), 0, zeroStatsUpload.Get(), 0, kDrawCountBytes);
            list->CopyBufferRegion(cullStatsBuffer.Get(), 0, zeroStatsUpload.Get(), 0, sizeof(GpuCullStats));
        }
        {
            std::array<D3D12_RESOURCE_BARRIER, 10> bars{};
            UINT nBars = 0;
            if (!useMeshShaders) for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                if (argStates[ch] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    bars[nBars++] = transition(argBuffers[ch].Get(), argStates[ch], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    argStates[ch] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
            }
            if (drawMetaState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars[nBars++] = transition(drawMetaBuffer.Get(), drawMetaState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                drawMetaState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (hysteresisStates[prevHystIdx] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                bars[nBars++] = transition(hysteresisBuffers[prevHystIdx].Get(), hysteresisStates[prevHystIdx],
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                hysteresisStates[prevHystIdx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            if (hysteresisStates[nextHystIdx] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars[nBars++] = transition(hysteresisBuffers[nextHystIdx].Get(), hysteresisStates[nextHystIdx],
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                hysteresisStates[nextHystIdx] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            bars[nBars++] = transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            drawCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            bars[nBars++] = transition(cullStatsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cullStatsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (pageRequestsState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars[nBars++] = transition(pageRequestsBuffer.Get(), pageRequestsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                pageRequestsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            list->ResourceBarrier(nBars, bars.data());
        }

        if (clearNextHysteresis) {
            const auto cpu = staticViewHandle(StaticView::HystClear0, static_cast<UINT>(nextHystIdx));
            const auto desc = allocDesc();
            auto* buffer = hysteresisBuffers[nextHystIdx].Get();
            device->CopyDescriptorsSimple(1, cpuHandle(desc), cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            constexpr UINT zero[4]{};
            list->ClearUnorderedAccessViewUint(gpuHandle(desc), cpu, buffer, zero, 0, nullptr);
            D3D12_RESOURCE_BARRIER ready{};
            ready.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ready.UAV.pResource = buffer;
            list->ResourceBarrier(1, &ready);
        }

        // Split camera position into exact integer block + fractional offset for GPU projection (zero CPU node loop!).
        std::array<std::int32_t, 4> camBlock{};
        std::array<float, 4> camFrac{};
        for (unsigned axis = 0; axis < 3; ++axis) {
            const double floored = std::floor(view.cameraPosDouble[axis]);
            camBlock[axis] = static_cast<std::int32_t>(floored);
            camFrac[axis] = static_cast<float>(view.cameraPosDouble[axis] - floored);
        }

        // Write CullConstants & DrawFrameConstants into frame ring CB upload buffer.
        CullConstants cullCb{};
        cullCb.hiZViewProj = hiZViewProj;
        if (options.debugLegacyProjectedError) {
            cullCb.legacyClipViewProj = storeMatrix(XMMatrixMultiply(loadMatrix(view.view), loadMatrix(view.lodProjReverseZ)));
        }
        cullCb.frustumPlanes = extractFrustumPlanes(lodViewProj);
        const float dw = std::abs(hiZViewProj[15] - prevLodViewProj[15]);
        const auto margin = [&](UINT axis, UINT size) {
            if (!prevDepthUsable) return 0.f;
            const float d = std::abs(hiZViewProj[12 + axis] - prevLodViewProj[12 + axis]);
            return 1.f / size + 0.5f * (d + dw) / (minAxisDepth - dw);
        };
        cullCb.hiZSize = {static_cast<float>(lodWidth), static_cast<float>(lodHeight), margin(0,lodWidth), margin(1,lodHeight)};
        const float shaderpackRadius = view.terrainRadius > 0.0F ? view.terrainRadius : options.maxRadiusBlocks;
        cullCb.lodParams = {
            options.subdividePxSq * effErrorScale,
            options.coarsenPxSq * effErrorScale,
            squareTerrainRadius ? view.terrainRadius : options.maxRadiusBlocks,
            (exportingShaderpack || arkeExport) ? shaderpackRadius : 0.0F,
        };
        cullCb.configFlags = {
            static_cast<std::uint32_t>(resident.size()),
            runHiZ ? 1U : 0U,
            hiZIsReverseZ ? 1U : 0U,
            runHiZ ? surfaces.hiZMips : 0U,
        };
        cullCb.limits = {
            indirectCapacity,
            kMaxPageMissRequests,
            static_cast<std::uint32_t>(worldEpoch & 0xFFFFFFFFLL),
            options.enableLodSelection ? 1U : 0U,
        };
        cullCb.cameraBlockAndFlags = {camBlock[0], camBlock[1], camBlock[2], options.debugLegacyProjectedError ? 1 : 0};
        cullCb.cameraFracAndFocal = {camFrac[0], camFrac[1], camFrac[2], focalLengthPx};
        cullCb.detailParams = {effBlockDetail, innerNativeRelaxRadius, retainedFocalScaleSq, 0.0F};
        const auto nodeCount = cullCb.configFlags[0];
        if (useHierarchy) {
            syncResidentTree(list, fence);
            refreshHierarchyViews();
        }
        const bool activeHierarchy = useHierarchy && rootSlotCount > 0;
        const int baseCamFlags = (options.debugLegacyProjectedError ? 1 : 0) |
                                 (activeHierarchy ? 8 : 0) |
                                 (useMeshShaders ? 16 : 0);
        cullCb.cameraBlockAndFlags[3] = baseCamFlags | (twoPhaseHiZ ? (1 << 1) : 0);
        if (twoPhaseHiZ) {
            cullCb.configFlags[1] = 0u; // Phase 1 occluder pass skips Hi-Z
        }
        cullCb.focusedRequestLimit = nodeCount > kMaxPageMissRequests && scopedView ? kFocusedPageMissRequests : 0;
        cullCb.centerRequestLimit = cullCb.focusedRequestLimit ? kCenterPageMissRequests : 0;
        if (cullCb.centerRequestLimit != 0u) {
            const float fSign = std::copysign(1.0F, view.lodProjReverseZ[11]);
            float fx = view.view[2] * fSign;
            float fy = view.view[6] * fSign;
            float fz = view.view[10] * fSign;
            const float fLen = std::hypot(fx, fy, fz);
            if (fLen > 1e-4F) { fx /= fLen; fy /= fLen; fz /= fLen; }
            const float tanCenter = 0.35F / std::max(1.0F, projY);
            const float cosCenter = 1.0F / std::sqrt(1.0F + tanCenter * tanCenter);
            cullCb.crosshairRay = {fx, fy, fz, cosCenter};
        }
        frameSlot.focusedRequestLimit = cullCb.focusedRequestLimit;
        frameSlot.centerRequestLimit = cullCb.centerRequestLimit;
        lastRequestWindowLimit = kMaxPageMissRequests - cullCb.focusedRequestLimit;
        cullCb.requestWindowSize = std::min(nodeCount, lastRequestWindowLimit);
        cullCb.waitForFineCoverage = options.waitForFineCoverage ? 1u : 0u;
        cullCb.squareTerrainRadius = squareTerrainRadius ? 1u : 0u;
        cullCb.traceSelectedKeys = options.traceSelectedKeys ? 1u : 0u;
        cullCb.nativeTerrainDistance = view.nativeTerrainDistance;
        if (nodeCount > cullCb.requestWindowSize) {
            cullCb.requestWindowStart = requestWindowCursor % nodeCount;
            requestWindowCursor = (cullCb.requestWindowStart + cullCb.requestWindowSize) % nodeCount;
        }
        std::memcpy(frameSlot.cbMapped, &cullCb, sizeof(cullCb));

        DrawFrameConstants drawCb{};
        drawCb.aoStrength = options.quality.aoStrength;
        drawCb.renderFlags = (options.quality.terrainFilter == TerrainFilterMode::Fast ? kDisableTwoTap : 0u) |
                             (options.quality.terrainFilter == TerrainFilterMode::Aniso4x ? kAniso4x : 0u) |
                             (options.quality.waterQuality == WaterQuality::Simple ? kSimpleWater : 0u) |
                             (options.quality.waterQuality == WaterQuality::Ultra ? kUltraWater : 0u) |
                             (options.quality.microDetail ? kMicroDetail : 0u) |
                             (exportMaterialIds ? kShaderpackMaterialIds : 0u) | (dualExport ? kShaderpackDualLayers : 0u) |
                             (view.useHostSkyFog && attachments.hostColorSrv ? kHostAerial : 0u) |
                             (view.deferredLighting ? kDeferredLighting : 0u) |
                             (view.terrainRadius > 0 ? kLiveFog : 0u) |
                             (attachments.arke && attachments.arke->jitter ? kArkeJitter : 0u);
        drawCb.skyLightColor = view.skyLightColor;
        drawCb.sunriseColor = view.sunriseColor;
        for (unsigned axis = 0; axis < 3; ++axis)
            drawCb.cameraPhase[axis] = static_cast<float>(std::remainder(view.cameraPosDouble[axis], 1024.0));
        drawCb.cameraBlock = camBlock;
        drawCb.cameraFrac = camFrac;
        drawCb.viewProjection = lodViewProj;
        drawCb.fogColorStart = {view.fogColor[0], view.fogColor[1], view.fogColor[2], view.fogStart};
        drawCb.fogEndPadding = {view.fogEnd, view.ambientLight,
                                view.classicFogDistance, view.rain};
        const auto& sun = view.sunDirection;
        const float length = std::hypot(sun[0], sun[1], sun[2]);
        const float invLength = length > 0.f ? 1.f / length : 0.f;
        drawCb.sunAndSkyLight = {sun[0] * invLength, sun[1] * invLength, sun[2] * invLength, view.skyLightScale};
        const auto refl = view.skyHorizonColor.value_or(view.fogColor);
        drawCb.reflectionSky = refl;
        drawCb.animationTick = view.animationTick;
        drawCb.displayBrightness = view.displayBrightness;
        drawCb.shaderpackRadius = shaderpackRadius;
        {
            const auto smoothstepF = [](float e0, float e1, float x) noexcept {
                const float t = std::clamp((x - e0) / (e1 - e0), 0.0F, 1.0F);
                return t * t * (3.0F - 2.0F * t);
            };
            const float rain = std::clamp(view.rain, 0.0F, 1.0F);
            const float sunDirY = drawCb.sunAndSkyLight[1];
            const float skyLightScale = drawCb.sunAndSkyLight[3];
            const float night = 1.0F - smoothstepF(0.05F, 0.28F, skyLightScale);
            std::array<float, 3> skyTintMul{1.0F, 1.0F, 1.0F};
            std::array<float, 3> sunTintWeight{0.33F, 0.30F, 0.25F};
            if ((drawCb.renderFlags & kDeferredLighting) != 0u &&
                (drawCb.skyLightColor[3] > 0.0F || drawCb.sunriseColor[3] > 0.0F)) {
                const float luma = std::max(drawCb.skyLightColor[0] * 0.2126F +
                                            drawCb.skyLightColor[1] * 0.7152F +
                                            drawCb.skyLightColor[2] * 0.0722F, 0.04F);
                const float skyWeight = 0.32F * drawCb.skyLightColor[3];
                for (unsigned c = 0; c < 3; ++c) {
                    const float ch = std::clamp(drawCb.skyLightColor[c] / luma, 0.60F, 1.45F);
                    skyTintMul[c] = 1.0F + (ch - 1.0F) * skyWeight;
                }
                const float twilight = (1.0F - smoothstepF(0.03F, 0.48F, std::abs(sunDirY))) * (1.0F - rain);
                const float maxWarm = std::max({drawCb.sunriseColor[0], drawCb.sunriseColor[1], drawCb.sunriseColor[2], 0.001F});
                const std::array<float, 3> baseSun{0.38F, 0.35F, 0.30F};
                const std::array<float, 3> defaultWarm{1.0F, 0.62F, 0.34F};
                const float sunWeight = twilight * 0.8F;
                for (unsigned c = 0; c < 3; ++c) {
                    const float warmC = drawCb.sunriseColor[c] / maxWarm;
                    const float blendedWarm = defaultWarm[c] + (warmC - defaultWarm[c]) * drawCb.sunriseColor[3];
                    const float sunTint = 1.0F + (blendedWarm - 1.0F) * sunWeight;
                    sunTintWeight[c] = baseSun[c] * sunTint;
                }
            }
            const float irradiance = ((drawCb.renderFlags & kDeferredLighting) != 0u && drawCb.skyLightColor[3] > 0.0F)
                ? (1.45F + (6.0F - 1.45F) * night) : 1.0F;
            drawCb.lightingTint = {skyTintMul[0], skyTintMul[1], skyTintMul[2], night};
            drawCb.lightingSunAndIrradiance = {sunTintWeight[0], sunTintWeight[1], sunTintWeight[2], irradiance};
        }
        std::memcpy(frameSlot.cbMapped + sizeof(CullConstants), &drawCb, sizeof(drawCb));

        const auto runHierarchyFilter = [&](D3D12_GPU_VIRTUAL_ADDRESS cbAddr, bool hiZBound) {
            // 1. Seed queue0 with rootSlots[] and counters = {rootSlotCount, 0, 0, 0}.
            std::array<D3D12_RESOURCE_BARRIER, 5> preCopy{};
            UINT nPre = 0;
            if (hierQueueStates[0] != D3D12_RESOURCE_STATE_COPY_DEST) {
                preCopy[nPre++] = transition(hierQueueBuffers[0].Get(), hierQueueStates[0], D3D12_RESOURCE_STATE_COPY_DEST);
                hierQueueStates[0] = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (hierCountersState != D3D12_RESOURCE_STATE_COPY_DEST) {
                preCopy[nPre++] = transition(hierCountersBuffer.Get(), hierCountersState, D3D12_RESOURCE_STATE_COPY_DEST);
                hierCountersState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (nPre) list->ResourceBarrier(nPre, preCopy.data());
            list->CopyBufferRegion(hierQueueBuffers[0].Get(), 0, rootSlotsBuffer.Get(), 0,
                                   static_cast<std::uint64_t>(rootSlotCount) * sizeof(std::uint32_t));
            const auto initCnt = stage(16, fence);
            const std::array<UINT, 4> cntVals{rootSlotCount, 0u, 0u, 0u};
            std::memcpy(initCnt.data, cntVals.data(), sizeof(cntVals));
            list->CopyBufferRegion(hierCountersBuffer.Get(), 0, initCnt.resource, initCnt.offset, sizeof(cntVals));

            std::array<D3D12_RESOURCE_BARRIER, 5 + kV2MaxLod + 1> toUav{};
            UINT nUav = 0;
            toUav[nUav++] = transition(hierQueueBuffers[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            hierQueueStates[0] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (hierQueueStates[1] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                toUav[nUav++] = transition(hierQueueBuffers[1].Get(), hierQueueStates[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                hierQueueStates[1] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (candidateSlotsState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                toUav[nUav++] = transition(candidateSlotsBuffer.Get(), candidateSlotsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                candidateSlotsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            toUav[nUav++] = transition(hierCountersBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            hierCountersState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (dispatchArgsState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                toUav[nUav++] = transition(dispatchArgsBuffer.Get(), dispatchArgsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                dispatchArgsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            for (UINT depth = 0; depth <= maxTreeDepth; ++depth) {
                const auto before = depthDispatchUsed[depth] ? D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT : D3D12_RESOURCE_STATE_COMMON;
                toUav[nUav++] = transition(depthDispatchArgs[depth].Get(), before, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            list->ResourceBarrier(nUav, toUav.data());

            const UINT hSrvIdx = allocDesc(4);
            {
                device->CopyDescriptorsSimple(1, cpuHandle(hSrvIdx + 0), staticViewHandle(StaticView::Nodes), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if (hiZBound) {
                    const auto handle = depthViewHandle(DepthView::HiZ);
                    device->CopyDescriptorsSimple(1, cpuHandle(hSrvIdx + 1), handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device->CopyDescriptorsSimple(1, cpuHandle(hSrvIdx + 1), staticViewHandle(StaticView::DummyFloat), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
                device->CopyDescriptorsSimple(2, cpuHandle(hSrvIdx + 2), staticViewHandle(StaticView::ChildRanges), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            const UINT hUavIdx = allocDesc(5);
            {
                device->CopyDescriptorsSimple(3, cpuHandle(hUavIdx + 0), staticViewHandle(StaticView::Queue0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(hUavIdx + 3), staticViewHandle(StaticView::HierCountersUav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(hUavIdx + 4), staticViewHandle(StaticView::CullStats), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }

            list->SetComputeRootSignature(hierarchyRoot.Get());
            list->SetComputeRootConstantBufferView(0, cbAddr);
            list->SetComputeRootDescriptorTable(2, gpuHandle(hSrvIdx));
            list->SetComputeRootDescriptorTable(3, gpuHandle(hUavIdx));

            auto uavBarrier = [](ID3D12Resource* r) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = r;
                return b;
            };
            for (UINT depth = 0; depth <= maxTreeDepth; ++depth) {
                const UINT srcQ = depth & 1u;
                const UINT dstQ = (depth < maxTreeDepth) ? (srcQ ^ 1u) : 2u;
                if (depth > 0) {
                    std::array<D3D12_RESOURCE_BARRIER, 4> stepBars{};
                    UINT nStepBars = 0;
                    stepBars[nStepBars++] = uavBarrier(hierCountersBuffer.Get());
                    stepBars[nStepBars++] = uavBarrier(hierQueueBuffers[srcQ].Get());
                    if (dstQ < 2u) {
                        stepBars[nStepBars++] = uavBarrier(hierQueueBuffers[dstQ].Get());
                    }
                    list->ResourceBarrier(nStepBars, stepBars.data());
                }
                auto* args = depthDispatchArgs[depth].Get();
                list->SetComputeRootUnorderedAccessView(4, args->GetGPUVirtualAddress());
                const std::array<UINT, 4> stepConsts{srcQ, dstQ, nodeCount, hierQueueCapacity};
                list->SetPipelineState(hierarchyPrepPso.Get());
                list->SetComputeRoot32BitConstants(1, 4, stepConsts.data(), 0);
                list->Dispatch(1, 1, 1);

                const std::array<D3D12_RESOURCE_BARRIER, 2> prepBars{
                    transition(args, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
                    uavBarrier(hierCountersBuffer.Get()),
                };
                depthDispatchUsed[depth] = true;
                list->ResourceBarrier(static_cast<UINT>(prepBars.size()), prepBars.data());

                list->SetPipelineState(hierarchyStepPso.Get());
                list->SetComputeRoot32BitConstants(1, 4, stepConsts.data(), 0);
                list->ExecuteIndirect(dispatchCommandSig.Get(), 1, args, 0, nullptr, 0);
            }

            // Prepare indirect dispatch args for CSSelectAndCull from candidateCount (offset 8).
            const std::array preFinal{uavBarrier(hierCountersBuffer.Get()), uavBarrier(candidateSlotsBuffer.Get())};
            list->ResourceBarrier(static_cast<UINT>(preFinal.size()), preFinal.data());

            list->SetComputeRootUnorderedAccessView(4, dispatchArgsBuffer->GetGPUVirtualAddress());
            const std::array<UINT, 4> finalConsts{2u, 3u, nodeCount, hierQueueCapacity};
            list->SetPipelineState(hierarchyPrepPso.Get());
            list->SetComputeRoot32BitConstants(1, 4, finalConsts.data(), 0);
            list->Dispatch(1, 1, 1);

            const std::array<D3D12_RESOURCE_BARRIER, 4> postFinal{
                transition(dispatchArgsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
                transition(candidateSlotsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transition(hierCountersBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                uavBarrier(cullStatsBuffer.Get()),
            };
            dispatchArgsState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            candidateSlotsState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            hierCountersState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            list->ResourceBarrier(static_cast<UINT>(postFinal.size()), postFinal.data());
        };

        const auto drawReadState = useMeshShaders ? D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const auto dispatchSelectPass = [&](D3D12_GPU_VIRTUAL_ADDRESS cbAddr, bool hiZBound, bool phase1 = false) {
            const UINT selSrvIdx = allocDesc(6);
            {
                device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 0), staticViewHandle(StaticView::Nodes), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 2), staticViewHandle(StaticView::Cluster), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 3), staticViewHandle(StaticView::HystSrv0, static_cast<UINT>(prevHystIdx)),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                if (hiZBound) {
                    const auto handle = depthViewHandle(DepthView::HiZ);
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 1), handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 1), staticViewHandle(StaticView::DummyFloat), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }

                if (activeHierarchy) {
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 4), staticViewHandle(StaticView::CandidateSrv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 5), staticViewHandle(StaticView::HierCountersSrv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 4), staticViewHandle(StaticView::HystSrv0, static_cast<UINT>(prevHystIdx)),
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 5), staticViewHandle(StaticView::Zero), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
            }

            const UINT selUavIdx = allocDesc(9);
            if (useMeshShaders) {
                for (UINT ch = 0; ch < kChannelCount; ++ch)
                    device->CopyDescriptorsSimple(1, cpuHandle(selUavIdx + ch), staticViewHandle(StaticView::NullDrawArgs), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(3, cpuHandle(selUavIdx + 4), staticViewHandle(StaticView::CountsUav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device->CopyDescriptorsSimple(7, cpuHandle(selUavIdx), staticViewHandle(StaticView::ArgOpaque), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            device->CopyDescriptorsSimple(1, cpuHandle(selUavIdx + 7), staticViewHandle(StaticView::HystUav0, static_cast<UINT>(nextHystIdx)),
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            device->CopyDescriptorsSimple(1, cpuHandle(selUavIdx + 8), staticViewHandle(StaticView::DrawMetaUav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            list->SetComputeRootSignature(selectRoot.Get());
            list->SetPipelineState(phase1 ? selectPhase1Pso.Get() : selectPso.Get());
            list->SetComputeRootConstantBufferView(0, cbAddr);
            list->SetComputeRootDescriptorTable(1, gpuHandle(selSrvIdx));
            list->SetComputeRootDescriptorTable(2, gpuHandle(selUavIdx));
            if (activeHierarchy) {
                list->ExecuteIndirect(dispatchCommandSig.Get(), 1, dispatchArgsBuffer.Get(), 0, nullptr, 0);
            } else {
                const UINT count = static_cast<UINT>(resident.size()), groups = (count + 63u) / 64u;
                list->Dispatch(groups, 1, 1);
            }
            if (useMeshShaders) {
                // 复用选择阶段的 b0/u4。两阶段 Hi-Z 的每次选择都需要重新生成派发参数。
                D3D12_RESOURCE_BARRIER ready{};
                ready.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ready.UAV.pResource = drawCountsBuffer.Get();
                list->ResourceBarrier(1, &ready);
                list->SetPipelineState(meshDispatchPso.Get());
                list->Dispatch(1, 1, 1);
            }
        };

        if (!resident.empty()) {
            if (activeHierarchy) {
                runHierarchyFilter(frameSlot.cbUpload->GetGPUVirtualAddress(), runHiZ && !twoPhaseHiZ);
            }
            dispatchSelectPass(frameSlot.cbUpload->GetGPUVirtualAddress(), runHiZ && !twoPhaseHiZ, twoPhaseHiZ);
            if (!twoPhaseHiZ) {
                hysteresisIndex = nextHystIdx;
            }
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2);
        }

        // Transition indirect argument/count buffers -> INDIRECT_ARGUMENT, drawMeta -> SRV, and readbacks -> COPY_SOURCE.
        {
            std::array<D3D12_RESOURCE_BARRIER, 11> bars{};
            UINT nBars = 0;
            if (!useMeshShaders) for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                bars[nBars++] = transition(argBuffers[ch].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                argStates[ch] = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            }
            bars[nBars++] = transition(drawMetaBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            drawMetaState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            bars[nBars++] = transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, drawReadState);
            drawCountsState = drawReadState;
            if (!twoPhaseHiZ) {
                bars[nBars++] = transition(cullStatsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
                cullStatsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bars[nBars++] = transition(pageRequestsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
                pageRequestsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            }

            if (!exportingShaderpack && !arkeExport && surfaces.lodColorState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                bars[nBars++] = transition(surfaces.lodColor.Get(), surfaces.lodColorState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                surfaces.lodColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            if (surfaces.lodDepthState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
                bars[nBars++] = transition(surfaces.lodDepth.Get(), surfaces.lodDepthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                surfaces.lodDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            }
            if (!exportingShaderpack && !arkeExport && hasTranslucent && surfaces.translucentDepthState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                bars[nBars++] = transition(surfaces.translucentDepth.Get(), surfaces.translucentDepthState,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET);
                surfaces.translucentDepthState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            list->ResourceBarrier(nBars, bars.data());
        }

        // Copy CullStats and PageRequests to readback buffers (deferred until Phase 2 when Two-Phase Hi-Z is active).
        if (!twoPhaseHiZ) {
            list->CopyBufferRegion(frameSlot.statsReadback.Get(), 0, cullStatsBuffer.Get(), 0, sizeof(GpuCullStats));
            list->CopyBufferRegion(frameSlot.requestsReadback.Get(), 0, pageRequestsBuffer.Get(), 0,
                                   sizeof(GpuPageMissRequest) * kMaxPageMissRequests);
        }

        // 3. Per-Channel ExecuteIndirect Vertex Pulling Draw Pass!
        CompositeConstants comp{};
        if (!exportingShaderpack && options.compositeToHost && attachments.rtvFormat != DXGI_FORMAT_UNKNOWN)
            setCompositeSun(comp, view, view.activeRenderMode.value_or(mode), options.quality.sunShadows);
        const bool sunMask = comp.shadowSteps != 0;
        const auto sunRtv = sunMask ? ensureSunMask() : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const auto rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        auto rtv1 = rtv0;
        rtv1.ptr += rtvStride;
        const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        constexpr std::array<float, 4> kZero{0, 0, 0, 0};
        if (exportingShaderpack) {
            list->ClearRenderTargetView(attachments.rtv, kZero.data(), 0, nullptr);
            if (dualExport) list->ClearRenderTargetView(attachments.shaderpackTranslucentRtv, kZero.data(), 0, nullptr);
        } else if (!arkeExport) {
            list->ClearRenderTargetView(rtv0, kZero.data(), 0, nullptr);
            if (hasTranslucent) list->ClearRenderTargetView(rtv1, kZero.data(), 0, nullptr);
            if (sunMask) {
                if (surfaces.sunMaskState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    const auto barrier = transition(surfaces.sunMask.Get(), surfaces.sunMaskState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    list->ResourceBarrier(1, &barrier);
                    surfaces.sunMaskState = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }
                list->ClearRenderTargetView(sunRtv, kZero.data(), 0, nullptr);
            }
        }
        const bool arkeOcclusion = arkeExport && attachments.arke->occlusion.has_value();
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0F, 0, 0, nullptr);

        const D3D12_VIEWPORT localVp{0.0F, lodHeight * (1.0F - raster[0]),
                                      lodWidth * raster[0], lodHeight * raster[0], 0.0F, 1.0F};
        const D3D12_RECT localScissor{0, 0, static_cast<LONG>(lodWidth), static_cast<LONG>(lodHeight)};
        list->RSSetViewports(1, &localVp);
        list->RSSetScissorRects(1, &localScissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        D3D12_INDEX_BUFFER_VIEW indices{};
        D3D12_VERTEX_BUFFER_VIEW drawIdVbv{};
        if (!useMeshShaders) {
            if (requiredQuads > indexCapacity) {
                constexpr UINT maxQuads = static_cast<UINT>(kMaxMegaBufferBytes / kQuadBytes);
                static_assert(UINT64(maxQuads) * 6 * sizeof(UINT) <= UINT_MAX);
                const UINT capacity = std::max(requiredQuads, std::min(maxQuads, indexCapacity * 2));
                const UINT bytes = capacity * 6u * sizeof(UINT);
                const auto upload = stage(bytes, fence);
                auto* idxPtr = reinterpret_cast<UINT*>(upload.data);
                constexpr UINT order[]{0,1,2,2,1,3};
                for (UINT q = 0; q < capacity; ++q)
                    for (UINT corner : order) *idxPtr++ = 4 * q + corner;
                auto buffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
                if (indexBuffer) deferredResources.push_back({indexBuffer, fence});
                indexBuffer = std::move(buffer);
                indexCapacity = capacity;
                list->CopyBufferRegion(indexBuffer.Get(), 0, upload.resource, upload.offset, bytes);
                const auto ready = transition(indexBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
                list->ResourceBarrier(1, &ready);
            }
            indices = {indexBuffer->GetGPUVirtualAddress(),
                       static_cast<UINT>(indexCapacity * 6u * sizeof(UINT)), DXGI_FORMAT_R32_UINT};
            list->IASetIndexBuffer(&indices);
            drawIdVbv = {drawIdBuffer->GetGPUVirtualAddress(),
                         static_cast<UINT>(drawIdCapacity * sizeof(std::uint32_t)), sizeof(std::uint32_t)};
            list->IASetVertexBuffers(0, 1, &drawIdVbv);
        }

        const UINT drawSrvIdx = allocDesc(kDrawDescriptors);
        {
            device->CopyDescriptorsSimple(1, cpuHandle(drawSrvIdx + 0), staticViewHandle(StaticView::Nodes), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            // Copy cached megaBuffer, styleBuffer, atlasBuffer, drawMetaBuffer SRVs in one memcpy call!
            device->CopyDescriptorsSimple(4, cpuHandle(drawSrvIdx + 1), staticViewHandle(StaticView::Mega),
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            auto atlasSource = atlasViews->GetCPUDescriptorHandleForHeapStart();
            if (arkeExport) atlasSource.ptr += static_cast<SIZE_T>(kAtlasPageCount) * srvStride;
            device->CopyDescriptorsSimple(kAtlasPageCount, cpuHandle(drawSrvIdx + 5), atlasSource,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const auto jitterHandle = cpuHandle(drawSrvIdx + 5 + kAtlasPageCount);
            device->CopyDescriptorsSimple(1, jitterHandle,
                (attachments.arke && attachments.arke->jitter) ? *attachments.arke->jitter : staticViewHandle(StaticView::NullRg),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const auto occlusionHandle = cpuHandle(drawSrvIdx + 6 + kAtlasPageCount);
            device->CopyDescriptorsSimple(1, occlusionHandle,
                arkeOcclusion ? *attachments.arke->occlusion : staticViewHandle(StaticView::NullFloat),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            device->CopyDescriptorsSimple(1, cpuHandle(drawSrvIdx + kDrawDescriptors - 1),
                staticViewHandle(useMeshShaders ? StaticView::CountsSrv : StaticView::NullRaw), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }

        const bool rightHanded = view.rightHanded.value_or(mode != RenderMode::StandaloneViewer);
        auto* activeDrawRoot = useMeshShaders ? meshDrawRoot.Get() : drawRoot.Get();

        list->SetGraphicsRootSignature(activeDrawRoot);
        list->SetGraphicsRootConstantBufferView(1, frameSlot.cbUpload->GetGPUVirtualAddress() + sizeof(CullConstants));
        list->SetGraphicsRootDescriptorTable(2, gpuHandle(drawSrvIdx));
        const auto drawRange = [&](UINT ch, UINT range) {
            if (maxChannelDraws[ch] == 0) return;
            const UINT counter = range == 0 ? ch : range + 3;
            const UINT metaBase = (ch == 0 ? range : (ch + 4u)) * indirectCapacity;
            const std::array<UINT, 3> chMeta{ch, metaBase, counter};
            list->SetGraphicsRoot32BitConstants(0, useMeshShaders ? 3 : 2, chMeta.data(), 0);
            if (useMeshShaders) {
                list->ExecuteIndirect(meshCommandSig.Get(), 1, drawCountsBuffer.Get(),
                                      kDrawCountBytes + counter * kDispatchStride, nullptr, 0);
            } else {
                list->ExecuteIndirect(commandSig.Get(), maxChannelDraws[ch], argBuffers[ch].Get(),
                    UINT64(range) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) * indirectCapacity,
                    drawCountsBuffer.Get(), counter * sizeof(UINT));
            }
        };
        const auto drawChannel = [&](UINT ch) {
            drawRange(ch, 0);
            if (ch == 0) for (UINT range : {2u, 3u, 4u}) drawRange(ch, range);
        };

        // Direct half-res Hi-Z capture from lodDepth right after Opaque (no full-res D32 CopyResource!).
        const bool captureOpaqueDepth = canSaveDepth && !resident.empty();
        hiZBuiltFromOpaque = false;
        const auto preserveOpaque = [&](bool forceCapture = false) {
            if (!captureOpaqueDepth && !forceCapture) return;
            // On moving frames (non-Two-Phase), skip building the 12-mip Hi-Z pyramid that the next
            // moving frame would immediately discard; capture only half-res (min, max) opaque history.
            const bool halfOnly = !forceCapture && moved > 0.0F;
            const UINT capSrvIdx = allocDesc(2);
            const auto depthSrv = depthViewHandle(DepthView::LodDepth);
            device->CopyDescriptorsSimple(1, cpuHandle(capSrvIdx + 0), depthSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            device->CopyDescriptorsSimple(1, cpuHandle(capSrvIdx + 1), staticViewHandle(StaticView::DummyHalf), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            const UINT capUavIdx = allocDesc(kHiZViews + 1);
            if (halfOnly) {
                for (UINT mip = 0; mip < kHiZViews; ++mip)
                    device->CopyDescriptorsSimple(1, cpuHandle(capUavIdx + mip), staticViewHandle(StaticView::NullFloatUav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const auto halfUav = depthViewHandle(DepthView::HistoryUav);
                device->CopyDescriptorsSimple(1, cpuHandle(capUavIdx + kHiZViews), halfUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device->CopyDescriptorsSimple(kHiZViews + 1, cpuHandle(capUavIdx),
                                              depthViewHandle(DepthView::HiZMip0),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }

            std::array<D3D12_RESOURCE_BARRIER, 3> beginCap{};
            UINT nCap = 0;
            beginCap[nCap++] = transition(surfaces.lodDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (surfaces.opaqueHistoryHalfState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                beginCap[nCap++] = transition(surfaces.opaqueHistoryHalf.Get(), surfaces.opaqueHistoryHalfState,
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                surfaces.opaqueHistoryHalfState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (!halfOnly && surfaces.hiZState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                beginCap[nCap++] = transition(surfaces.hiZ.Get(), surfaces.hiZState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                surfaces.hiZState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            list->ResourceBarrier(nCap, beginCap.data());

            list->SetComputeRootSignature(hiZRoot.Get());
            list->SetPipelineState(halfOnly ? hiZCaptureHalfPso.Get() : hiZCapturePso.Get());
            const std::array<UINT, 8> constants{lodWidth, lodHeight, surfaces.baseWidth, surfaces.baseHeight,
                1u, 0u, surfaces.hiZMips, std::bit_cast<UINT>(1.0F)};
            list->SetComputeRoot32BitConstants(0, 8, constants.data(), 0);
            list->SetComputeRootDescriptorTable(1, gpuHandle(capSrvIdx));
            list->SetComputeRootDescriptorTable(2, gpuHandle(capUavIdx));
            list->Dispatch((surfaces.baseWidth + 15) / 16, (surfaces.baseHeight + 15) / 16, 1);
            if (!halfOnly) reduceHiZTail();
            std::array<D3D12_RESOURCE_BARRIER, 3> endCap{};
            UINT nEndCap = 0;
            endCap[nEndCap++] = transition(surfaces.lodDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                           D3D12_RESOURCE_STATE_DEPTH_WRITE);
            endCap[nEndCap++] = transition(surfaces.opaqueHistoryHalf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            surfaces.opaqueHistoryHalfState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!halfOnly) {
                endCap[nEndCap++] = transition(surfaces.hiZ.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                surfaces.hiZState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            list->ResourceBarrier(nEndCap, endCap.data());
            hiZBuiltFromOpaque = !halfOnly;
        };
        reusableDepth = captureOpaqueDepth;
        prevGeneration = attachments.resourceGeneration;
        prevPackIdentity = attachments.shaderpackIdentity;
        prevMode = activeMode;
        previousCut = currentCut;
        prevPresent = view.hostPresent;
        prevProjection = view.lodProjReverseZ;
        prevLodViewProj = lodViewProj;
        if (raster[0] != 1.f) {
            // Map the scaled, bottom-aligned TAAU viewport into full texture coordinates.
            for (UINT row = 0; row < 4; ++row)
                for (UINT col = 0; col < 2; ++col)
                    prevLodViewProj[4*row+col] = raster[0]*lodViewProj[4*row+col] + (raster[0]-1.f)*lodViewProj[4*row+3];
        }
        // WO-P10B: Two-Phase Hi-Z Phase 2 helper (builds fresh Hi-Z from Phase 1 Opaque, culls newly disoccluded nodes).
        const auto runTwoPhaseStage2 = [&] {
            if (!twoPhaseHiZ) return;
            // Build fresh current-frame Hi-Z directly from Phase 1 Opaque lodDepth!
            preserveOpaque(true);

            // Reset drawCountsBuffer and re-transition indirect/meta buffers back to UAV for Phase 2.
            {
                const auto toCopy = transition(drawCountsBuffer.Get(), drawCountsState, D3D12_RESOURCE_STATE_COPY_DEST);
                drawCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
                list->ResourceBarrier(1, &toCopy);
                list->CopyBufferRegion(drawCountsBuffer.Get(), 0, zeroStatsUpload.Get(), 0, kDrawCountBytes);

                std::array<D3D12_RESOURCE_BARRIER, 7> bars{};
                UINT nBars = 0;
                if (!useMeshShaders) for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                    bars[nBars++] = transition(argBuffers[ch].Get(), argStates[ch], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    argStates[ch] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                bars[nBars++] = transition(drawMetaBuffer.Get(), drawMetaState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                drawMetaState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                bars[nBars++] = transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                drawCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                D3D12_RESOURCE_BARRIER hystUav{};
                hystUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                hystUav.UAV.pResource = hysteresisBuffers[nextHystIdx].Get();
                bars[nBars++] = hystUav;
                list->ResourceBarrier(nBars, bars.data());
            }

            // Write Phase 2 CullConstants with fresh current-frame Reverse-Z Hi-Z (zero motion margin!).
            // Use prevLodViewProj so Arke/Photon TAAU scaled viewports (raster[0] < 1) project into the exact rendered sub-rect.
            CullConstants cullCb2 = cullCb;
            cullCb2.cameraBlockAndFlags[3] = baseCamFlags | (2 << 1);
            cullCb2.configFlags[1] = 1u;
            cullCb2.configFlags[2] = 1u;
            cullCb2.configFlags[3] = surfaces.hiZMips;
            cullCb2.hiZViewProj = prevLodViewProj;
            cullCb2.hiZSize = {static_cast<float>(lodWidth), static_cast<float>(lodHeight), 0.0F, 0.0F};
            std::memcpy(frameSlot.cbMapped + kCullPhase2Offset, &cullCb2, sizeof(cullCb2));

            dispatchSelectPass(frameSlot.cbUpload->GetGPUVirtualAddress() + kCullPhase2Offset, true, false);
            hysteresisIndex = nextHystIdx;

            {
                std::array<D3D12_RESOURCE_BARRIER, 8> bars{};
                UINT nBars = 0;
                if (!useMeshShaders) for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                    bars[nBars++] = transition(argBuffers[ch].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    argStates[ch] = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                }
                bars[nBars++] = transition(drawMetaBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                drawMetaState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                bars[nBars++] = transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, drawReadState);
                drawCountsState = drawReadState;
                bars[nBars++] = transition(cullStatsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
                cullStatsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bars[nBars++] = transition(pageRequestsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
                pageRequestsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
                list->ResourceBarrier(nBars, bars.data());
            }
            list->CopyBufferRegion(frameSlot.statsReadback.Get(), 0, cullStatsBuffer.Get(), 0, sizeof(GpuCullStats));
            list->CopyBufferRegion(frameSlot.requestsReadback.Get(), 0, pageRequestsBuffer.Get(), 0,
                                   sizeof(GpuPageMissRequest) * kMaxPageMissRequests);

            // Re-bind graphics root signature & draw state after compute pass.
            list->SetGraphicsRootSignature(activeDrawRoot);
            list->SetGraphicsRootConstantBufferView(1, frameSlot.cbUpload->GetGPUVirtualAddress() + sizeof(CullConstants));
            list->SetGraphicsRootDescriptorTable(2, gpuHandle(drawSrvIdx));
            list->RSSetViewports(1, &localVp);
            list->RSSetScissorRects(1, &localScissor);
            if (!useMeshShaders) {
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                list->IASetIndexBuffer(&indices);
                list->IASetVertexBuffers(0, 1, &drawIdVbv);
            }
        };

        if (arkeExport) {
            const auto& arke = *attachments.arke;
            if (arkeOcclusion) {
                list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
                list->SetPipelineState(getArkeOcclusionPso(useMeshShaders));
                list->DrawInstanced(3, 1, 0, 0);
            }
            const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 3> opaqueTargets{arke.opaque[0], arke.opaque[1], arke.translucent[1]};
            list->OMSetRenderTargets(3, opaqueTargets.data(), FALSE, &dsv);
            if (!resident.empty()) {
                const bool splitLeaves = !captureOpaqueDepth && !twoPhaseHiZ;
                if (splitLeaves) {
                    list->SetPipelineState(getArkePso(4, rightHanded, useMeshShaders));
                    drawChannel(1U);
                }
                const auto drawArkeOpaque = [&] {
                    list->SetPipelineState(getArkePso(0, rightHanded, useMeshShaders));
                    drawChannel(0U);
                    if (maxChannelDraws[0] && cullCb.lodParams[3] > 0) {
                        list->SetPipelineState(getArkePso(2, rightHanded, useMeshShaders));
                        drawRange(0, 1);
                    }
                };
                drawArkeOpaque();
                if (twoPhaseHiZ) {
                    runTwoPhaseStage2();
                    list->OMSetRenderTargets(3, opaqueTargets.data(), FALSE, &dsv);
                    drawArkeOpaque();
                }
                preserveOpaque(false);
                list->SetPipelineState(getArkePso(splitLeaves ? 5 : 1, rightHanded, useMeshShaders));
                drawChannel(1U);
                list->OMSetRenderTargets(2, arke.translucent.data(), FALSE, &dsv);
                list->SetPipelineState(getArkePso(3, rightHanded, useMeshShaders));
                drawChannel(3U);
                drawChannel(2U);
            }
        } else if (exportingShaderpack) {
            // v1 overlays the water word on the bed. v2 switches RTVs after cutout and retains both layers.
            list->OMSetRenderTargets(1, &attachments.rtv, FALSE, &dsv);
            if (!resident.empty()) {
                const auto drawPackOpaque = [&] {
                    list->SetPipelineState(getShaderpackPso(0U, rightHanded, useMeshShaders));
                    drawChannel(0U);
                    if (maxChannelDraws[0] && cullCb.lodParams[3] > 0) {
                        list->SetPipelineState(getShaderpackPso(3, rightHanded, useMeshShaders));
                        drawRange(0, 1);
                    }
                };
                drawPackOpaque();
                if (twoPhaseHiZ) {
                    runTwoPhaseStage2();
                    list->OMSetRenderTargets(1, &attachments.rtv, FALSE, &dsv);
                    drawPackOpaque();
                }
                preserveOpaque(false);
                const std::array<std::pair<std::uint32_t, std::size_t>, 3> exportRest{{
                    {1U, 1U}, // Cutout (no backface cull)
                    {3U, 3U}, // Non-water Translucent (nearest surface per ARKE_SHADERPACK.md)
                    {2U, 2U}, // Water (BLUE-only write mask)
                }};
                for (const auto [ch, psoKind] : exportRest) {
                    if (dualExport && ch == 3)
                        list->OMSetRenderTargets(1, &attachments.shaderpackTranslucentRtv, FALSE, &dsv);
                    // Both transparent channels depth-test against the bed and each other.
                    list->SetPipelineState(getShaderpackPso(dualExport && ch == 2 ? 3 : psoKind, rightHanded, useMeshShaders));
                    drawChannel(ch);
                }
            }
            writeShaderpackHeader(list, attachments.shaderpackTarget, shaderpackRadius, lodViewProj, frameSlot, exportMaterialIds,
                                  dualExport ? attachments.shaderpackTranslucentTarget : nullptr, raster);
        }
        if (arkeExport || exportingShaderpack) {
            if (frameSlot.hasTimestamps) {
                list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 3);
                list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 4);
                list->ResolveQueryData(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase,
                                       kTimestampCount, frameSlot.timestampReadback.Get(), 0);
            }
            prevCameraPos = view.cameraPosDouble;
            prevView = view.view;
            hasPrevFrameDepth = true;
            hasPrevVisible = !resident.empty();
            if (attachments.restoreBindings) {
                attachments.restoreBindings(list, attachments.restoreContext);
            }
            frameSlot.fence = fence;
            frameSlot.hasPendingReadback = true;
            ++nextFrameIndex;
            return;
        }

        if (!resident.empty()) {
            const std::array terrainTargets{rtv0, sunRtv};
            list->OMSetRenderTargets(sunMask ? 2 : 1, terrainTargets.data(), FALSE, &dsv);
            list->SetPipelineState(getChannelPso(0, rightHanded, sunMask, useMeshShaders));
            drawChannel(0U);
            if (twoPhaseHiZ) {
                runTwoPhaseStage2();
                list->OMSetRenderTargets(sunMask ? 2 : 1, terrainTargets.data(), FALSE, &dsv);
                list->SetPipelineState(getChannelPso(0, rightHanded, sunMask, useMeshShaders));
                drawChannel(0U);
            }
            preserveOpaque(false);
            for (std::uint32_t ch = 1; ch < 3; ++ch) {
                list->SetPipelineState(getChannelPso(ch, rightHanded, sunMask, useMeshShaders));
                drawChannel(ch);
            }
            // Channel 3 (Translucent) -> 2 RTVs (lodColor + translucentDepth) + read-only depth test
            if (hasTranslucent) {
                const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs{rtv0, rtv1};
                list->OMSetRenderTargets(2, rtvs.data(), FALSE, &dsv);
                list->SetPipelineState(getChannelPso(3, rightHanded, false, useMeshShaders));
                drawChannel(3U);
            }
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 3);
        }

        // Save frame view for next-frame LOD Hi-Z reprojection when host depth is absent.
        prevCameraPos = view.cameraPosDouble;
        prevView = view.view;
        hasPrevFrameDepth = true;
        hasPrevVisible = !resident.empty();

        // 4. Composite onto Host RTV (supports Classic, Vibrant Visuals Deferred HDR, Arke, StandaloneViewer,
        //    and missing depth fallback when neither sceneDepthSrv nor hostDsv is provided).
        if (options.compositeToHost && attachments.rtvFormat != DXGI_FORMAT_UNKNOWN) {
            const bool hwDepth = attachments.hostDsv.has_value() && attachments.hostDsvFormat != DXGI_FORMAT_UNKNOWN;
            const bool hasSrvDepth = !hwDepth && attachments.sceneDepthSrv.has_value() &&
                                     (view.enableDepthCompare || view.clearDepthOnly);

            comp.depthFlags |= kCompNoWaterLayers;
            if (!hasTranslucent) comp.depthFlags |= kCompNoTransparentDepth;
            comp.lodProjection = lodProjection;
            const auto& dir = comp.sunDirInView;
            for (unsigned i = 0; i < 4; ++i)
                comp.sunDirClip[i] = dir[0] * lodProjection[i] + dir[1] * lodProjection[4+i] + dir[2] * lodProjection[8+i];
            XMVECTOR det;
            comp.inverseLodProjection = storeMatrix(XMMatrixInverse(&det, lodProj));
            const auto& inv = comp.inverseLodProjection;
            if (inv[2] || inv[3] || inv[6] || inv[7]) comp.shadowFlags |= 2u;
            comp.inverseSceneProjection = view.invProj;
            comp.sceneDepthProjection = {view.proj[10], view.proj[14], view.proj[11], view.proj[15]};
            comp.worldUpInView = {view.view[4], view.view[5], view.view[6], 0.0F};
            comp.worldXInView = {view.view[0], view.view[1], view.view[2], 0.0F};
            comp.viewport = {view.viewport.TopLeftX, view.viewport.TopLeftY, view.viewport.Width, view.viewport.Height};
            comp.lodScaleX = static_cast<float>(lodWidth) / static_cast<float>(width);
            comp.lodScaleY = static_cast<float>(lodHeight) / static_cast<float>(height);
            comp.sceneClearValue = view.sceneDepthClearValue;
            comp.viewEpsilon = view.depthEpsilon;
            comp.fogEnd = view.fogEnd;
            comp.fogColorStart = {view.fogColor[0], view.fogColor[1], view.fogColor[2], view.fogStart};
            comp.outputRadianceScale = view.outputRadianceScale;
            comp.classicFogDistance = std::max(view.classicFogDistance, view.shadedFogDistance);
            comp.skyLightScale = view.skyLightScale;
            comp.terrainRadius = view.terrainRadius;
            if (!options.quality.detailSharpen) comp.depthFlags |= kCompDisableDetailSharpen;
            if (options.quality.waterQuality == WaterQuality::Simple) comp.depthFlags |= kCompDisableWaterReflection;
            if (hasSrvDepth) comp.depthFlags |= kCompHasSceneDepth;
            if (view.sceneDepthIsReverseZ) comp.depthFlags |= kCompSceneReverseZ;
            if (view.clearDepthOnly) comp.depthFlags |= kCompClearDepthOnly;
            if (!view.blendLodAtVanillaEdge) comp.depthFlags |= kCompDisableNativeEdgeBlend;
            if (rightHanded) comp.depthFlags |= kCompRightHanded;
            if (view.outputSrgbEncode) comp.depthFlags |= kCompOutputSrgbEncode;
            if (view.outputHdr10) comp.depthFlags |= kCompOutputHdr10;
            if (view.useHostSkyFog && attachments.hostColorSrv) comp.depthFlags |= kCompUseHostSkyFog;
            if (view.hostSkySrgb) comp.depthFlags |= kCompHostSkySrgb;
            if (view.scaledSceneDepth) comp.depthFlags |= kCompScaledSceneDepth;
            if (view.shadedFogDistance > 0) comp.depthFlags |= kCompShadedFogBand;
            if (view.flipHostTexturesY) comp.depthFlags |= kCompFlipHostTexturesY;

            const bool shadowReadsSceneDepth = hasSrvDepth && attachments.sceneDepthComputeReadable;
            if (shadowReadsSceneDepth) comp.shadowFlags |= 4u;
            std::memcpy(frameSlot.cbMapped + kCompositeOffset, &comp, sizeof(comp));

            // Half-resolution screen-space sun shadow pass (4x fewer depth & sunMask taps).
            if (sunMask) {
                constexpr auto shaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                std::array<D3D12_RESOURCE_BARRIER, 5> preShadow{};
                UINT nPre = 0;
                preShadow[nPre++] = transition(surfaces.lodColor.Get(), surfaces.lodColorState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                surfaces.lodColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                preShadow[nPre++] = transition(surfaces.lodDepth.Get(), surfaces.lodDepthState, shaderRead);
                surfaces.lodDepthState = shaderRead;
                if (hasTranslucent) {
                    preShadow[nPre++] = transition(surfaces.translucentDepth.Get(), surfaces.translucentDepthState,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    surfaces.translucentDepthState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                }
                preShadow[nPre++] = transition(surfaces.sunMask.Get(), surfaces.sunMaskState, shaderRead);
                surfaces.sunMaskState = shaderRead;
                if (surfaces.sunShadowHalfState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    preShadow[nPre++] = transition(surfaces.sunShadowHalf.Get(), surfaces.sunShadowHalfState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    surfaces.sunShadowHalfState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                list->ResourceBarrier(nPre, preShadow.data());

                const UINT shSrvIdx = allocDesc(3);
                const UINT shUavIdx = allocDesc(1);
                const auto hDepth = depthViewHandle(DepthView::LodDepth);
                const auto hMask = depthViewHandle(DepthView::SunMask);
                const auto hShUav = depthViewHandle(DepthView::SunShadowUav);
                device->CopyDescriptorsSimple(1, cpuHandle(shSrvIdx + 0), hDepth, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(shSrvIdx + 1), hMask, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(shSrvIdx + 2),
                    shadowReadsSceneDepth ? *attachments.sceneDepthSrv : staticViewHandle(StaticView::DummyFloat), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(shUavIdx), hShUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                const UINT halfW = std::max(1U, (surfaces.width + 1U) / 2U);
                const UINT halfH = std::max(1U, (surfaces.height + 1U) / 2U);
                list->SetComputeRootSignature(sunShadowRoot.Get());
                list->SetPipelineState(sunShadowPso.Get());
                list->SetComputeRootConstantBufferView(0, frameSlot.cbUpload->GetGPUVirtualAddress() + kCompositeOffset);
                list->SetComputeRootDescriptorTable(1, gpuHandle(shSrvIdx));
                list->SetComputeRootDescriptorTable(2, gpuHandle(shUavIdx));
                list->Dispatch((halfW + 7U) / 8U, (halfH + 7U) / 8U, 1U);

                const auto postShadow = transition(surfaces.sunShadowHalf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(1, &postShadow);
                surfaces.sunShadowHalfState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            } else {
                const std::array<D3D12_RESOURCE_BARRIER, 3> toSrv{
                    transition(surfaces.lodColor.Get(), surfaces.lodColorState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                    transition(surfaces.lodDepth.Get(), surfaces.lodDepthState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                    transition(surfaces.translucentDepth.Get(), surfaces.translucentDepthState,
                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                };
                list->ResourceBarrier(hasTranslucent ? 3u : 2u, toSrv.data());
                surfaces.lodColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                surfaces.lodDepthState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                if (hasTranslucent) surfaces.translucentDepthState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }

            const UINT compSrvIdx = allocDesc(9);
            {
                const auto hColor = depthViewHandle(DepthView::LodColor);
                const auto hDepth = depthViewHandle(DepthView::LodDepth);
                const auto hTrans = depthViewHandle(DepthView::TranslucentDepth);
                const auto hMask = depthViewHandle(DepthView::SunMask);
                const auto hShadow = depthViewHandle(DepthView::SunShadow);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 0), hColor, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 1), hDepth, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 2),
                    hasSrvDepth ? *attachments.sceneDepthSrv : staticViewHandle(StaticView::DummyFloat), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 3),
                    attachments.hostColorSrv ? *attachments.hostColorSrv : staticViewHandle(StaticView::DummyRgba), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 4), staticViewHandle(StaticView::DummyRgba), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 5), staticViewHandle(StaticView::DummyRgba), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 6),
                    hasTranslucent ? hTrans : staticViewHandle(StaticView::NullFloat), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 7),
                    sunMask ? hMask : staticViewHandle(StaticView::NullR8), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 8),
                    sunMask ? hShadow : staticViewHandle(StaticView::NullR8), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }

            const bool blendEdge = view.blendLodAtVanillaEdge && comp.classicFogDistance > 0.0F;
            const bool firstFarOnly = hwDepth && view.clearDepthOnly && !blendEdge;
            auto* compPso = getCompositePso(attachments.rtvFormat,
                                            hwDepth ? attachments.hostDsvFormat : DXGI_FORMAT_UNKNOWN,
                                            std::max(1U, attachments.hostSampleCount), attachments.hostSampleQuality,
                                            firstFarOnly);
            list->SetGraphicsRootSignature(compositeRoot.Get());
            list->SetPipelineState(compPso);
            list->RSSetViewports(1, &view.viewport);
            const D3D12_RECT hostScissor{
                static_cast<LONG>(view.viewport.TopLeftX),
                static_cast<LONG>(view.viewport.TopLeftY),
                static_cast<LONG>(view.viewport.TopLeftX + view.viewport.Width),
                static_cast<LONG>(view.viewport.TopLeftY + view.viewport.Height),
            };
            list->RSSetScissorRects(1, &hostScissor);
            list->OMSetRenderTargets(1, &attachments.rtv, FALSE, hwDepth ? &*attachments.hostDsv : nullptr);
            list->SetGraphicsRootConstantBufferView(0, frameSlot.cbUpload->GetGPUVirtualAddress() + kCompositeOffset);
            list->SetGraphicsRootDescriptorTable(1, gpuHandle(compSrvIdx));
            list->DrawInstanced(3, 1, 0, 0);
            if (hwDepth && view.clearDepthOnly && blendEdge) {
                comp.depthFlags |= kCompClassicSkyRemainder;
                std::memcpy(frameSlot.cbMapped + kCompositeOffset + kCompositeStride, &comp, sizeof(comp));
                auto* farPso = getCompositePso(attachments.rtvFormat, attachments.hostDsvFormat,
                                               std::max(1U, attachments.hostSampleCount), attachments.hostSampleQuality,
                                               true);
                list->SetPipelineState(farPso);
                list->SetGraphicsRootConstantBufferView(0, frameSlot.cbUpload->GetGPUVirtualAddress() + kCompositeOffset + kCompositeStride);
                list->DrawInstanced(3, 1, 0, 0);
            }
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 4);
            list->ResolveQueryData(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase,
                                   kTimestampCount, frameSlot.timestampReadback.Get(), 0);
        }
        if (options.compositeToHost && attachments.rtvFormat != DXGI_FORMAT_UNKNOWN && attachments.inspectLodDepth) {
            if (surfaces.lodDepthState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
                const auto b = transition(surfaces.lodDepth.Get(), surfaces.lodDepthState,
                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(1, &b);
                surfaces.lodDepthState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
            attachments.inspectLodDepth(list, surfaces.lodDepth.Get(), hasTranslucent ? surfaces.translucentDepth.Get() : nullptr,
                                        attachments.inspectLodDepthContext);
        }
        if (attachments.restoreBindings) {
            attachments.restoreBindings(list, attachments.restoreContext);
        }
        frameSlot.fence = fence;
        frameSlot.hasPendingReadback = true;
        ++nextFrameIndex;
    }

    void appendPageMisses(const NodeKey& parent, std::uint8_t mask, float priority, bool prefetch) {
        std::uint8_t missing = 0;
        for (std::uint8_t oct = 0; oct < 8; ++oct) {
            if ((mask & (1U << oct)) == 0) continue;
            const auto key = childOf(parent, oct);
            if (const auto it = keyToSlot.find(key); it != keyToSlot.end()) {
                const auto& child = resident[it->second];
                if (child.active) {
                    if (child.knownEmpty || child.enclosedSolid ||
                        (child.quadCapacity && !child.hasUnobservedBoundary)) continue;
                    if (child.childMask && child.key.lod > 0) {
                        // The covering ancestor suppresses GPU work below it, and the
                        // streamer ignores a request for an already resident key.
                        // Request the unresolved frontier instead of that interior.
                        const auto ready = it->second < records.size()
                            ? static_cast<std::uint8_t>(records[it->second].hierarchy[1] >> 8U) : 0;
                        appendPageMisses(key, child.childMask & ~ready, priority, prefetch);
                        continue;
                    }
                }
            }
            missing |= static_cast<std::uint8_t>(1U << oct);
        }
        if (missing != 0) pendingRequests.push_back({worldEpoch, parent, missing, priority, prefetch});
    }

    void collectCompleted(std::uint64_t completedFence) {
        if (completedFence == std::numeric_limits<std::uint64_t>::max()) return;
        completed = std::max(completed, completedFence);
        collectMegaTileHeaps();

        while (!uploadRanges.empty() && uploadRanges.front().fence <= completed) {
            uploadTail = uploadRanges.front().end;
            uploadRanges.pop_front();
        }
        if (uploadRanges.empty()) uploadHead = uploadTail = 0;

        // 1. Recycle completed Mega-Buffer spans (O(log F) immediate neighbor coalesce).
        std::erase_if(retiredSpans, [&](const RetiredSpan& span) {
            if (span.fence > completed) return false;
            const auto bytes = static_cast<std::uint64_t>(span.countQuads) * kQuadBytes;
            releaseFreeSpan(span.offsetQuads, span.countQuads);
            megaStats.pendingRecycleBytes -= bytes;
            megaStats.recycledBytesTotal += bytes;
            return true;
        });

        // 2. Release deferred staging / resized buffers.
        std::erase_if(deferredResources, [&](const DeferredResource& r) { return r.fence <= completed; });
        std::erase_if(deferredAtlasHeaps, [&](const auto& retired) { return retired.second <= completed; });

        // 3. Parse completed frame readbacks (stats, page-miss requests, GPU timestamps).
        //    Readbacks run BEFORE recycling retiredNodeSlots so retired slot keys remain valid!
        for (auto& slot : frames) {
            if (!slot.hasPendingReadback || slot.fence > completed) continue;
            slot.hasPendingReadback = false;
            if (slot.timingSource) {
                if (slot.epoch == worldEpoch && slot.fence > timingFence) {
                    const bool hasCamera = slot.timingSource->GetDesc().Width == 2;
                    std::memcpy(timingPacket.data(),slot.timingMapped,sizeof(timingPacket));
                    timingCamera = {};
                    if (hasCamera) std::memcpy(timingCamera.data(),static_cast<const float*>(slot.timingMapped)+4,sizeof(timingCamera));
                    timingIdentity = slot.timingIdentity;
                    timingFence = slot.fence;
                }
                slot.timingSource.Reset();
            }

            GpuCullStats gpuStats{};
            std::memcpy(&gpuStats,slot.statsMapped,sizeof(gpuStats));

            GpuFrameStats parsed{};
            parsed.usedOpaqueHistory = slot.usedOpaqueHistory;
            parsed.usedTwoPhaseHiZ = slot.usedTwoPhaseHiZ;
            parsed.submissionFence = slot.fence;
            parsed.worldEpoch = slot.epoch;
            parsed.depthCameraQpc = slot.depthCameraQpc;
            parsed.latestCameraQpc = slot.latestCameraQpc;
            parsed.cameraPosition = slot.cameraPosition;
            parsed.candidateNodes = gpuStats.candidateNodes;
            parsed.frustumCulled = gpuStats.frustumCulled;
            parsed.lodSkipped = gpuStats.lodSkipped;
            parsed.hierarchyLodPruned = gpuStats.hierarchyLodPruned;
            parsed.hiZCulled = gpuStats.hiZCulled;
            parsed.drawnNodes = gpuStats.drawnNodes;
            const auto regularLimit = kMaxPageMissRequests - slot.focusedRequestLimit;
            const auto regularCount = std::min(gpuStats.pageMissCount, regularLimit);
            const auto centerCount = std::min(gpuStats.centerMissCount, slot.centerRequestLimit);
            const auto peripheralLimit = slot.focusedRequestLimit - slot.centerRequestLimit;
            const auto focusedCount = std::min(gpuStats.focusedMissCount, peripheralLimit);
            parsed.pageMissCount = regularCount + centerCount + focusedCount;
            parsed.indirectDraws = gpuStats.indirectDraws;
            parsed.drawnQuads = gpuStats.drawnQuads;
            parsed.selectedNodesByLod = gpuStats.selectedNodesByLod;
            if (slot.traceSelectedKeys) parsed.selectedKeyFingerprint = gpuStats.selectedKeyFingerprint;
            parsed.watchedNode = slot.watchedNode;
            parsed.watchedResident = (gpuStats.watchedFlags & 1u) != 0;
            parsed.watchedSelected = (gpuStats.watchedFlags & 2u) != 0;
            parsed.watchedSkipReason = static_cast<std::uint8_t>((gpuStats.watchedFlags >> 2u) & 63u);
            parsed.watchedChildMasks = {static_cast<std::uint8_t>(gpuStats.watchedFlags >> 8u),
                static_cast<std::uint8_t>(gpuStats.watchedFlags >> 16u),
                static_cast<std::uint8_t>(gpuStats.watchedChildren),
                static_cast<std::uint8_t>(gpuStats.watchedChildren >> 8u),
                static_cast<std::uint8_t>(gpuStats.watchedChildren >> 16u)};

            if (slot.hasTimestamps && timestampFrequency > 0) {
                std::array<std::uint64_t, kTimestampCount> ts{};
                std::memcpy(ts.data(),slot.timestampsMapped,sizeof(ts));
                const double toMs = 1000.0 / static_cast<double>(timestampFrequency);
                if (ts[1] >= ts[0]) parsed.gpuHiZMs = static_cast<double>(ts[1] - ts[0]) * toMs;
                if (ts[2] >= ts[1]) parsed.gpuSelectMs = static_cast<double>(ts[2] - ts[1]) * toMs;
                if (ts[3] >= ts[2]) parsed.gpuDrawMs = static_cast<double>(ts[3] - ts[2]) * toMs;
                if (ts[4] >= ts[3]) parsed.gpuCompositeMs = static_cast<double>(ts[4] - ts[3]) * toMs;
                if (ts[4] >= ts[0]) parsed.gpuTotalMs = static_cast<double>(ts[4] - ts[0]) * toMs;
                // Quantized hysteresis GPU frame-time feedback: relaxes distant LOD error under
                // sustained heavy GPU load without jittering HistoryCut/Hi-Z every frame.
                if (parsed.gpuTotalMs > 0.0 && parsed.drawnNodes >= 64) {
                    emaGpuMs = (emaGpuMs <= 0.0) ? parsed.gpuTotalMs : (emaGpuMs * 0.85 + parsed.gpuTotalMs * 0.15);
                    static constexpr std::array<double, 4> kUpMs{4.5, 7.5, 11.0, 15.0};
                    static constexpr std::array<double, 4> kDownMs{2.5, 4.5, 7.0, 10.0};
                    if (perfTier < 4 && emaGpuMs > kUpMs[perfTier]) {
                        perfUnderFrames = 0;
                        if (++perfOverFrames >= 15) {
                            ++perfTier;
                            perfOverFrames = 0;
                        }
                    } else if (perfTier > 0 && emaGpuMs < kDownMs[perfTier - 1]) {
                        perfOverFrames = 0;
                        if (++perfUnderFrames >= 60) {
                            --perfTier;
                            perfUnderFrames = 0;
                        }
                    } else {
                        perfOverFrames = 0;
                        perfUnderFrames = 0;
                    }
                }
            }
            if (slot.retainCaptureStats && slot.epoch == worldEpoch) captureStats = parsed;
            if (slot.fence >= latestReadbackFence) {
                latestReadbackFence = slot.fence;
                lastStats = parsed;
                if (slot.epoch == worldEpoch && slot.geometryPath != reportedPath &&
                    std::ranges::any_of(parsed.indirectDraws, [](auto n) { return n != 0; })) {
                    reportedPath = slot.geometryPath;
                    detail::completedGeometry.store({slot.epoch, slot.fence, parsed.drawnNodes, reportedPath});
                }
            }

            // Only emit page-miss requests matching the current live worldEpoch (drop stale epochs).
            if (slot.epoch == worldEpoch && parsed.pageMissCount > 0) {
                const auto* raw = static_cast<const GpuPageMissRequest*>(slot.requestsMapped);
                const bool useCleared = !slot.clearedSlotKeys.empty();
                const auto consume = [&](std::uint32_t first, std::uint32_t count) {
                    for (std::uint32_t i = first; i < first + count; ++i) {
                        const auto nodeSlot = raw[i].nodeSlot;
                        NodeKey nodeKey{};
                        if (useCleared) {
                            if (nodeSlot >= slot.clearedSlotKeys.size()) continue;
                            nodeKey = slot.clearedSlotKeys[nodeSlot];
                        } else {
                            if (nodeSlot >= resident.size()) continue;
                            nodeKey = resident[nodeSlot].key;
                        }
                        float prio{};
                        std::memcpy(&prio, &raw[i].priorityBits, sizeof(float));
                        appendPageMisses(nodeKey,
                                        static_cast<std::uint8_t>(raw[i].missingChildMask & 0xFFU), prio,
                                        (raw[i].missingChildMask & 256U) != 0);
                    }
                };
                consume(regularLimit, centerCount);
                consume(regularLimit + slot.centerRequestLimit, focusedCount);
                consume(0, regularCount);
            }
            slot.clearedSlotKeys.clear();
        }

        // 4. Recycle retired node slots only after all readbacks up to `completed` have been consumed.
        std::erase_if(retiredNodeSlots, [&](const std::pair<std::uint32_t, std::uint64_t>& entry) {
            if (entry.second > completed) return false;
            if (entry.first < resident.size()) resident[entry.first] = {};
            freeNodeSlots.push_back(entry.first);
            return true;
        });
    }

    bool releaseWorldResources(std::uint64_t completedFence) noexcept {
        if (completedFence == std::numeric_limits<std::uint64_t>::max() || completedFence < latestSubmission) {
            return false;
        }
        ComPtr<ID3D12Resource> smallMega;
        if (megaCapacityBytes > kInitialMegaBytes) {
            try {
                if (megaStats.reservedResource) {
                    if (!replaceMegaBuffer(nullptr, kInitialMegaBytes, 0, completedFence)) return false;
                } else {
                    smallMega = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, kInitialMegaBytes, D3D12_RESOURCE_STATE_COMMON,
                                           D3D12_RESOURCE_FLAG_NONE, true);
                    if (!smallMega) return false;
                }
            } catch (...) {
                return false;
            }
        }
        completed = std::max(completed, completedFence);
        resident.clear();
        records.clear();
        slotDirty.clear();
        dirtySlots.clear();
        dirtyHysteresisClearSlots.clear();
        rangeData.clear();
        freeRanges8.clear();
        freeRanges9.clear();
        freeRanges57.clear();
        dirtyRangeWrites.clear();
        fullRangeUpload = true;
        fullNodeUpload = true;
        treeDirty = true;
        hasPrevVisible = false;
        retainedFocalPx = 0.0F;
        hysteresisNeedsClear = true;
        totalChannelDrawBudget.fill(0);
        maxChannelDraws.fill(0);
        reusableDepth = false;
        hiZBuiltFromOpaque = false;
        cachedHierarchyOptions.reset();
        keyToSlot.clear();
        links.clear();
        freeNodeSlots.clear();
        retiredNodeSlots.clear();
        retiredSpans.clear();
        deferredResources.clear();
        deferredAtlasHeaps.clear();
        uploadRanges.clear();
        uploadRing.Reset();
        uploadMapped = nullptr;
        uploadHead = uploadTail = uploadCapacity = frameUploadBytes = 0;
        uploadIdleFrames = 0;
        pendingRequests.clear();
        freeByOffset.clear();
        freeBySize.clear();
        liveByOffset.clear();
        if (smallMega) {
            megaBuffer = std::move(smallMega);
            megaBufferState = D3D12_RESOURCE_STATE_COMMON;
            megaCapacityBytes = megaStats.capacityBytes = kInitialMegaBytes;
            megaStats.pageCount = static_cast<std::uint32_t>(kInitialMegaBytes / kPageBytes);
            cachedMegaPtr = nullptr;
        }
        releaseFreeSpan(0, static_cast<std::uint32_t>(megaCapacityBytes / kQuadBytes));
        megaLowWaterFrames = 0;
        drawMetaBuffer.Reset();
        cachedDrawMetaPtr = nullptr;
        indirectCapacity = kInitialIndirectPerChannel;
        argBuffers = {};
        cachedArg0Ptr = nullptr;
        cachedIndirectCap = 0;
        indexedArgCapacity = 0;
        argStates.fill(D3D12_RESOURCE_STATE_COMMON);
        indexBuffer.Reset();
        indexCapacity = 0;
        requiredQuads = 1;
        drawIdBuffer.Reset();
        drawIdCapacity = 0;
        compactScratch.Reset();
        compactScratchState = D3D12_RESOURCE_STATE_COMMON;
        megaStats.liveUsedBytes = 0;
        megaStats.pendingRecycleBytes = 0;
        megaStats.residentNodes = 0;
        megaStats.residentQuads = 0;
        surfaces = {};
        atlasBuffer.Reset();
        atlasPages = {};
        atlasViews.Reset();
        cachedAtlasPtr = nullptr;
        cachedAtlasReady = false;
        metaCapacity = 0;
        atlasDirty = bool(pendingAtlas);
        clusterBuffer.Reset();
        clusterCapacity = 0;
        cachedClusterPtr = nullptr;
        cachedClusterCount = 0;
        rootSlotsBuffer.Reset();
        childRangeBuffer.Reset();
        childSlotsBuffer.Reset();
        cachedChildRangePtr = cachedChildSlotsPtr = nullptr;
        cachedChildRangeCount = cachedChildSlotsCount = 0;
        rootSlotsCapacity = childRangeCapacity = childSlotsCapacity = 0;
        rootSlotCount = childSlotCount = maxTreeDepth = 0;
        treeDirty = true;
        hasPrevFrameDepth = false;
        hasPrevVisible = false;
        return true;
    }

    ID3D12Device* device{};
    ComPtr<ID3D12Device2> device2;
    bool meshShadersAvailable{}, wideAtlasUpload{};
    bool tileAttempted{};
    ComPtr<ID3D12CommandQueue> tileQueue;
    ComPtr<ID3D12Fence> tileFence;
    std::uint64_t tileSerial{};
    std::vector<ComPtr<ID3D12Heap>> tileHeaps;
    std::vector<std::pair<ComPtr<ID3D12Heap>, std::uint64_t>> retiredTileHeaps;
    RenderMode mode{RenderMode::StandaloneViewer};
    UINT srvStride{}, rtvStride{};
    ComPtr<ID3D12DescriptorHeap> srvHeap, staticCpuViews, rtvHeap, dsvHeap;
    bool staticFixedViewsReady{}, cachedAtlasReady{};
    UINT cachedIndirectCap{}, cachedStyleCount{};
    UINT cachedNodeCount{}, cachedClusterCount{}, cachedChildRangeCount{}, cachedChildSlotsCount{}, cachedHierCap{};
    std::uint64_t cachedHystCap{}, cachedMegaCap{};
    ID3D12Resource* cachedArg0Ptr{};
    ID3D12Resource* cachedDrawMetaPtr{};
    ID3D12Resource* cachedHyst0Ptr{};
    ID3D12Resource* cachedMegaPtr{};
    ID3D12Resource* cachedStylePtr{};
    ID3D12Resource* cachedAtlasPtr{};
    ID3D12Resource* cachedNodePtr{};
    ID3D12Resource* cachedClusterPtr{};
    ID3D12Resource* cachedChildRangePtr{};
    ID3D12Resource* cachedChildSlotsPtr{};
    ID3D12Resource* cachedHierQ0Ptr{};

    ComPtr<ID3D12RootSignature> hiZRoot, selectRoot, hierarchyRoot, drawRoot, meshDrawRoot, compositeRoot, sunShadowRoot;
    ComPtr<ID3D12CommandSignature> commandSig, meshCommandSig, dispatchCommandSig;
    ComPtr<ID3D12RootSignature> atlasUploadRoot;
    ComPtr<ID3D12PipelineState> atlasUploadPso, meshDispatchPso;
    std::vector<std::pair<ComPtr<ID3D12DescriptorHeap>, std::uint64_t>> deferredAtlasHeaps;
    ComPtr<ID3D12PipelineState> hiZCopyPso, hiZCapturePso, hiZCaptureHalfPso, hiZFilterPso, hiZReducePso, selectPso, selectPhase1Pso, hierarchyPrepPso, hierarchyStepPso, sunShadowPso;
    detail::PipelineCache pipelineCache;
    std::uint32_t graphicsPsoCompilations{};
    std::array<std::array<ComPtr<ID3D12PipelineState>, kChannelCount>, 8> channelPsos;
    std::array<ComPtr<ID3D12PipelineState>, 8> shaderpackPsos, meshShaderpackPsos; // [opaque/cutout/legacy water/edge or alpha][lh/rh]
    std::array<ComPtr<ID3D12PipelineState>, 12> arkePsos, meshArkePsos;
    ComPtr<ID3D12PipelineState> arkeOcclusionPso, meshArkeOcclusionPso;
    std::map<CompositePsoKey, ComPtr<ID3D12PipelineState>> compositePsos;

    ComPtr<ID3D12Resource> dummyFloatTex, dummyHalfTex, dummyRgbaTex, zeroStatsUpload;
    bool dummiesInitialized{};
    ComPtr<ID3D12Resource> megaBuffer, compactScratch;
    D3D12_RESOURCE_STATES megaBufferState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES compactScratchState{D3D12_RESOURCE_STATE_COMMON};
    std::uint64_t megaCapacityBytes{}, megaBytesSinceBudgetSample{};
    unsigned megaLowWaterFrames{};
    std::map<std::uint32_t, std::uint32_t> freeByOffset;
    std::multimap<std::uint32_t, std::uint32_t> freeBySize;
    std::map<std::uint32_t, std::uint32_t> liveByOffset;
    std::vector<RetiredSpan> retiredSpans;
    std::vector<DeferredResource> deferredResources;
    MegaBufferStats megaStats{};

    ComPtr<ID3D12Resource> nodeBuffer, styleBuffer, atlasBuffer;
    std::uint64_t nodeBufferCapacity{}, styleBufferCapacity{};
    std::shared_ptr<const std::vector<GpuQuadStyle>> styleCpu;
    std::vector<GpuQuadStyle> styleDelta;
    std::size_t styleDeltaOffset{};
    UINT styleCount{1}, uploadedStyleCount{};
    bool styleDirty{}, styleFullUpload{};
    std::shared_ptr<const lod::FaceTextureAtlas> pendingAtlas;
    bool atlasDirty{};
    ComPtr<ID3D12DescriptorHeap> atlasViews;
    std::array<ComPtr<ID3D12Resource>, kAtlasPageCount> atlasPages;
    std::uint64_t metaCapacity{};
    ComPtr<ID3D12Resource> indexBuffer, drawIdBuffer;
    UINT indexCapacity{}, drawIdCapacity{}, requiredQuads{1};

    UINT indirectCapacity{kInitialIndirectPerChannel}, indexedArgCapacity{};

    std::array<ComPtr<ID3D12Resource>, kChannelCount> argBuffers;
    std::array<D3D12_RESOURCE_STATES, kChannelCount> argStates{};
    ComPtr<ID3D12Resource> drawMetaBuffer;
    D3D12_RESOURCE_STATES drawMetaState{D3D12_RESOURCE_STATE_COMMON};
    std::array<ComPtr<ID3D12Resource>, 2> hysteresisBuffers;
    std::array<D3D12_RESOURCE_STATES, 2> hysteresisStates{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    std::uint64_t hysteresisCapacity{};
    int hysteresisIndex{};
    bool hysteresisNeedsClear{true};
    ComPtr<ID3D12Resource> drawCountsBuffer, pageRequestsBuffer, cullStatsBuffer;
    D3D12_RESOURCE_STATES drawCountsState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES pageRequestsState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES cullStatsState{D3D12_RESOURCE_STATE_COMMON};
    ComPtr<ID3D12Resource> rootSlotsBuffer, childRangeBuffer, childSlotsBuffer;
    std::uint64_t rootSlotsCapacity{}, childRangeCapacity{}, childSlotsCapacity{};
    UINT rootSlotCount{}, childSlotCount{}, maxTreeDepth{};
    bool treeDirty{true};
    std::vector<std::uint32_t> treeCounts, treeRoots, treeWritePos, treeChildren;
    std::vector<std::array<std::uint32_t, 4>> treeRanges;
    std::vector<UINT> treeDepths;
    std::array<std::vector<std::uint32_t>, kV2MaxLod + 1> treeByLod;
    std::array<ComPtr<ID3D12Resource>, 2> hierQueueBuffers;
    std::array<D3D12_RESOURCE_STATES, 2> hierQueueStates{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    ComPtr<ID3D12Resource> candidateSlotsBuffer, hierCountersBuffer, dispatchArgsBuffer;
    std::array<ComPtr<ID3D12Resource>, kV2MaxLod + 1> depthDispatchArgs;
    std::array<bool, kV2MaxLod + 1> depthDispatchUsed{};
    D3D12_RESOURCE_STATES candidateSlotsState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES hierCountersState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES dispatchArgsState{D3D12_RESOURCE_STATE_COMMON};
    UINT hierQueueCapacity{};
    bool hasPrevVisible{};

    std::vector<ResidentNode> resident;
    std::vector<GpuNodeRecord> records;
    std::vector<std::uint8_t> slotDirty;
    std::vector<std::uint32_t> dirtySlots;
    std::vector<std::uint32_t> dirtyHysteresisClearSlots;
    bool fullNodeUpload{true};
    std::vector<std::array<std::uint32_t, 4>> rangeData;
    std::vector<std::uint32_t> freeRanges8, freeRanges9, freeRanges57;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> dirtyRangeWrites;
    bool fullRangeUpload{true};
    ComPtr<ID3D12Resource> clusterBuffer;
    std::uint64_t clusterCapacity{};
    UINT clusterRangeCount{};
    std::array<std::uint64_t, kChannelCount> totalChannelDrawBudget{};
    std::array<UINT, kChannelCount> maxChannelDraws{};
    std::optional<std::pair<bool, bool>> cachedHierarchyOptions;
    bool cachedTraceKeys{};
    std::optional<std::array<std::int32_t, 5>> cachedWatchedNode;
    std::unordered_map<NodeKey, std::uint32_t, NodeKeyHash> keyToSlot;
    std::unordered_map<NodeKey, SpatialLink, NodeKeyHash> links;
    std::vector<std::uint32_t> freeNodeSlots;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> retiredNodeSlots;

    Surfaces surfaces;
    std::array<FrameReadbackSlot, kFrameRingCount> frames;
    UINT nextFrameIndex{};
    std::uint32_t requestWindowCursor{};
    std::uint32_t lastRequestWindowLimit{kMaxPageMissRequests};
    ComPtr<ID3D12QueryHeap> timestampHeap;
    bool timestampsSupported{};
    std::uint64_t timestampFrequency{};

    std::int64_t worldEpoch{1};
    std::uint64_t latestSubmission{}, completed{}, latestReadbackFence{};
    GpuFrameStats lastStats{};
    detail::GeometryPath reportedPath{};
    std::optional<GpuFrameStats> captureStats;
    std::vector<PageMissRequest> pendingRequests;
    bool traceCut{};
    std::vector<V2GpuRenderer::CutEntry> tracedCut;

    std::optional<std::uint64_t> simulatedBudgetBytes, simulatedLocalUsage;
    ComPtr<IDXGIAdapter3> budgetAdapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO memorySample{};
    std::chrono::steady_clock::time_point nextBudgetQuery{};
    BudgetFeedback budgetInfo{};
    VramBudgetMode budgetMode{VramBudgetMode::Auto};
    double emaGpuMs{};
    unsigned perfTier{}, perfOverFrames{}, perfUnderFrames{};

    bool hasPrevFrameDepth{};
    std::array<double, 3> prevCameraPos{};
    Matrix4 prevView{};
    Matrix4 prevLodViewProj{}, prevProjection{};
    std::optional<std::uint64_t> prevPresent;
    RenderMode prevMode{};
    HistoryCut previousCut{};
    std::uint64_t prevGeneration{}, prevPackIdentity{};
    bool reusableDepth{}, hiZBuiltFromOpaque{};
};

V2GpuRenderer::V2GpuRenderer(ID3D12Device* device, RenderMode mode, std::uint64_t initialPoolBytes)
    : impl_(std::make_unique<Impl>(device, mode, initialPoolBytes)) {}

V2GpuRenderer::~V2GpuRenderer() = default;

void V2GpuRenderer::setWorldEpoch(std::int64_t epoch) {
    if (impl_->worldEpoch != epoch) {
        impl_->worldEpoch = epoch;
        impl_->reportedPath = detail::GeometryPath::None;
        impl_->timingIdentity = 0;
        impl_->previousExportRadius = 0;
        impl_->pendingRequests.clear();
        impl_->hasPrevFrameDepth = false;
        impl_->reusableDepth = false;
        impl_->hasPrevVisible = false;
        impl_->emaGpuMs = 0.0;
        impl_->perfTier = 0;
        impl_->perfOverFrames = 0;
        impl_->perfUnderFrames = 0;
    }
}

std::int64_t V2GpuRenderer::worldEpoch() const noexcept { return impl_->worldEpoch; }

std::uint32_t V2GpuRenderer::shaderpackExportSerial() const noexcept { return impl_->exportSerial; }

VoxyCameraFeedback V2GpuRenderer::shaderpackCameraFeedback(std::uint64_t identity) const noexcept {
    const auto& [u,v,fx,fy] = impl_->timingCamera;
    const float serial = impl_->timingPacket[0];
    if (!identity || identity != impl_->timingIdentity || impl_->timingPacket[3] != -8192.0F ||
        !(serial >= 1 && serial <= 16777215 && std::floor(serial) == serial) ||
        !(std::abs(u) <= 1 && std::abs(v) <= 1 && fx > 0 && fy > 0 && std::isfinite(fx) && std::isfinite(fy))) return {};
    const float z = 1-std::abs(u)-std::abs(v);
    const float x = z < 0 ? std::copysign(1-std::abs(v),u) : u;
    const float y = z < 0 ? std::copysign(1-std::abs(u),v) : v;
    const float length = std::sqrt(x*x+y*y+z*z);
    return {static_cast<std::uint32_t>(serial),{x/length,y/length,z/length},{fx,fy}};
}

void V2GpuRenderer::setStyleTable(std::span<const GpuQuadStyle> span) {
    setStyleSnapshot(std::make_shared<const std::vector<GpuQuadStyle>>(span.begin(), span.end()));
}

std::uint64_t V2GpuRenderer::compositeSurfaceBytes() const noexcept {
    const auto& s = impl_->surfaces;
    return std::uint64_t{s.width} * s.height * ((s.lodColor ? 8u : 0u) + (s.translucentDepth ? 4u : 0u));
}

void V2GpuRenderer::setStyleSnapshot(std::shared_ptr<const std::vector<GpuQuadStyle>> styles) {
    impl_->reusableDepth = false;
    impl_->styleCount = styles && !styles->empty() ? static_cast<UINT>(styles->size()) : 1;
    impl_->styleCpu = std::move(styles);
    impl_->styleDelta.clear();
    impl_->styleFullUpload = true;
    impl_->styleDirty = true;
}

void V2GpuRenderer::appendStyleDelta(std::size_t baseOffset, std::shared_ptr<const std::vector<GpuQuadStyle>> delta) {
    if (!delta || delta->empty()) return;
    if (impl_->styleFullUpload) {
        // A full upload is already pending; extend the full table copy safely.
        auto merged = std::make_shared<std::vector<GpuQuadStyle>>();
        if (impl_->styleCpu) merged->assign(impl_->styleCpu->begin(), impl_->styleCpu->end());
        if (baseOffset == merged->size()) merged->insert(merged->end(), delta->begin(), delta->end());
        else return;
        impl_->styleCount = static_cast<UINT>(merged->size());
        impl_->styleCpu = std::move(merged);
        impl_->styleDirty = true;
        return;
    }
    const auto expected = impl_->styleDelta.empty() ? std::size_t{impl_->uploadedStyleCount}
                                                    : impl_->styleDeltaOffset + impl_->styleDelta.size();
    if (baseOffset != expected) return;
    if (impl_->styleDelta.empty()) impl_->styleDeltaOffset = baseOffset;
    impl_->styleDelta.insert(impl_->styleDelta.end(), delta->begin(), delta->end());
    impl_->styleCount = static_cast<UINT>(impl_->styleDeltaOffset + impl_->styleDelta.size());
    impl_->styleDirty = true;
}

void V2GpuRenderer::setTextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas) {
    impl_->reusableDepth = false;
    impl_->pendingAtlas = std::move(atlas);
    impl_->atlasDirty = (impl_->pendingAtlas != nullptr);
}

void V2GpuRenderer::setSimulatedBudgetBytes(std::optional<std::uint64_t> bytes,
                                           std::optional<std::uint64_t> localUsage) {
    impl_->simulatedBudgetBytes = bytes;
    impl_->simulatedLocalUsage = localUsage;
    impl_->refreshBudget(nullptr);
}

BudgetFeedback V2GpuRenderer::refreshBudget(ID3D12CommandQueue* queue) {
    return refreshBudget(queue, VramBudgetMode::Auto);
}

BudgetFeedback V2GpuRenderer::refreshBudget(ID3D12CommandQueue* queue, VramBudgetMode mode) {
    impl_->budgetMode = mode;
    return impl_->refreshBudget(queue);
}

BudgetFeedback V2GpuRenderer::budget() const noexcept { return impl_->budgetInfo; }

bool V2GpuRenderer::upsertNode(ID3D12GraphicsCommandList* list, std::int64_t epoch,
                               const NodeQuadMesh& mesh, std::uint64_t submissionFence,
                    std::span<const std::uint32_t> palette) {
    return impl_->upsertNode(list, epoch, mesh, submissionFence, palette);
}

void V2GpuRenderer::removeNode(std::int64_t epoch, const NodeKey& key, std::uint64_t submissionFence) {
    impl_->removeNode(epoch, key, submissionFence);
}

void V2GpuRenderer::clearNodes(std::uint64_t submissionFence) {
    impl_->clearNodes(submissionFence);
}

void V2GpuRenderer::recordPass(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                               const HostFrameAttachments& attachments, const V2PassOptions& options,
                               ID3D12CommandQueue* timestampQueue) {
    impl_->recordPass(list, view, attachments, options, timestampQueue);
}

void V2GpuRenderer::collectCompleted(std::uint64_t completedFence) {
    impl_->collectCompleted(completedFence);
}

V2GpuRenderer::PipelineCacheStats V2GpuRenderer::pipelineCacheStats() const noexcept {
    return {impl_->pipelineCache.hits(), impl_->graphicsPsoCompilations};
}

bool V2GpuRenderer::releaseWorldResources(std::uint64_t completedFence) noexcept {
    return impl_->releaseWorldResources(completedFence);
}

MegaBufferStats V2GpuRenderer::megaBufferStats() const noexcept {
    auto stats = impl_->megaStats;
    stats.uploadCapacityBytes = impl_->uploadCapacity;
    stats.indexedArgumentBytes = impl_->indexedArgCapacity
        ? Impl::indexedArgBytes(0, impl_->indexedArgCapacity) + 3 * Impl::indexedArgBytes(1, impl_->indexedArgCapacity)
        : kChannelCount * 256;
    return stats;
}
GpuFrameStats V2GpuRenderer::lastFrameStats() const noexcept { return impl_->lastStats; }
std::optional<GpuFrameStats> V2GpuRenderer::takeCaptureStats() noexcept {
    return std::exchange(impl_->captureStats, std::nullopt);
}

std::vector<PageMissRequest> V2GpuRenderer::takePageRequests() {
    auto out = std::move(impl_->pendingRequests);
    impl_->pendingRequests.clear();
    return out;
}

std::size_t V2GpuRenderer::residentNodeCount() const noexcept { return impl_->megaStats.residentNodes; }

void V2GpuRenderer::requestCutTrace() noexcept { impl_->traceCut = true; }

std::span<const V2GpuRenderer::CutEntry> V2GpuRenderer::cutTrace() const noexcept { return impl_->tracedCut; }

std::size_t V2GpuRenderer::pageRequestSweepFrames() const noexcept {
    const auto limit = impl_->lastRequestWindowLimit;
    return std::max<std::size_t>(1, (impl_->resident.size() + limit - 1) / limit);
}

} // namespace horizon::render::v2
