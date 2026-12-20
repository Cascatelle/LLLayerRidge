#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"

#include "composite_constants.hpp"
#include "history_projection.hpp"
#include "v2_composite_hwdepth_ps.hpp"
#include "v2_sun_opaque_ps.hpp"
#include "v2_sun_cutout_ps.hpp"
#include "v2_sun_water_ps.hpp"
#include "v2_composite_ps.hpp"
#include "lod_composite_vs.hpp"
#include "v2_hiz_copy_cs.hpp"
#include "v2_hiz_reduce_cs.hpp"
#include "v2_quad_arke_alpha_ps.hpp"
#include "v2_quad_arke_cutout_ps.hpp"
#include "v2_quad_arke_edge_ps.hpp"
#include "v2_quad_arke_opaque_ps.hpp"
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
#include "v2_quad_water_ps.hpp"
#include "v2_select_cull_cs.hpp"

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
constexpr std::uint64_t kMaxMegaBufferBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB single raw SRV cap
constexpr UINT kHiZViews = 14; // A half-size 16384px D3D12 texture has at most 14 mips.
constexpr UINT kAtlasPageCount = 32; // Full one-based 16-bit face ID range.
constexpr UINT kAtlasPageSlices = 2048;
constexpr UINT kMaxDescriptorsPerFrame = 192;
constexpr UINT kTotalSrvHeapSize = kFrameRingCount * kMaxDescriptorsPerFrame;
constexpr UINT kMaxIndirectPerChannel = 65536;
constexpr UINT kMaxPageMissRequests = 512;
constexpr UINT kFocusedPageMissRequests = 64;
constexpr float kScopedProjectionScale = 3.0F;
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
            for (float x : {-1.0F,1.0F}) for (float y : {-1.0F,1.0F}) {
                const auto ray = XMVector3TransformCoord(XMVectorSet(x,y,0.5F,1),invProj);
                for (bool reverse : {false,true}) {
                    const auto rotated = XMVector3TransformNormal(ray,reverse ? XMMatrixTranspose(relative) : relative);
                    XMFLOAT4 p;
                    XMStoreFloat4(&p,XMVector4Transform(XMVectorSetW(rotated,0),proj));
                    const float w = std::max(0.0001F,p.w);
                    const Margins sides{-p.x/w,p.x/w,-p.y/w,p.y/w};
                    for (unsigned i=0; i<4; ++i) {
                        const float gain = incoming && !reverse ? 1.15F : 1.04F;
                        current[i] = std::max(current[i],0.06F+gain*std::max(0.0F,sides[i]-1));
                    }
                }
            }
        };
        include(previous,false);
        if (view.shaderpackReferenceView) include(&*view.shaderpackReferenceView,true);
        Margins guard{};
        for (unsigned i=0; i<4; ++i)
            guard[i] = std::min(9.0F,std::max({current[i], recent[0][i], recent[1][i]*0.5F,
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
    std::array<float, 4> originRelAndScale{};
    std::array<float, 4> boundsMinAndLod{};
    std::array<float, 4> boundsMaxAndErrorPxSq{};
    std::array<std::uint32_t, 4> channelOffsets{};
    std::array<std::uint32_t, 4> channelCounts{};
    std::array<std::uint32_t, 4> hierarchy{};
    std::uint32_t clusterIndex{UINT_MAX};
    std::uint32_t stylePaletteBytes{};
};
static_assert(sizeof(GpuNodeRecord) == 104);
using ClusterRanges = std::array<std::array<std::uint32_t, kChannelCount>, 9>;
static_assert(sizeof(ClusterRanges) == 144);

struct GpuIndirectDrawArgs {
    std::uint32_t nodeSlot{};
    std::uint32_t firstQuad{};
    D3D12_DRAW_INDEXED_ARGUMENTS indexed{};
};
static_assert(sizeof(GpuIndirectDrawArgs) == 28);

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
    std::uint32_t watchedFlags{}, watchedChildren{}, focusedMissCount{};
};
static_assert(sizeof(GpuCullStats) == 116);

struct alignas(256) CullConstants {
    Matrix4 hiZViewProj{};
    std::array<std::array<float, 4>, 6> frustumPlanes{};
    std::array<float, 4> hiZSize{};
    std::array<float, 4> lodParams{};
    std::array<std::uint32_t, 4> configFlags{};
    std::array<std::uint32_t, 4> limits{};
    std::uint32_t requestWindowStart{};
    std::uint32_t requestWindowSize{};
    std::uint32_t waitForFineCoverage{};
    std::uint32_t squareTerrainRadius{};
    std::uint32_t traceSelectedKeys{}, focusedRequestLimit{};
};
static_assert(sizeof(CullConstants) == 256);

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
};
static_assert(sizeof(DrawFrameConstants) == 256);
static_assert(offsetof(DrawFrameConstants, aoStrength) == 136);
static_assert(offsetof(DrawFrameConstants, renderFlags) == 140);
static_assert(offsetof(DrawFrameConstants, skyLightColor) == 144);
static_assert(offsetof(DrawFrameConstants, sunriseColor) == 160);
static_assert(offsetof(DrawFrameConstants, cameraPhase) == 176);
static_assert(DrawFrameConstants{}.aoStrength == kStandardAoStrength);

constexpr std::size_t kPackHeaderOffset =
    (sizeof(CullConstants) + sizeof(DrawFrameConstants) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
    ~(std::size_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);

constexpr std::size_t kCompositeOffset = kPackHeaderOffset + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
constexpr std::size_t kCompositeStride = (sizeof(CompositeConstants) + 255u) & ~std::size_t{255};
static_assert(kCompositeOffset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0);

constexpr std::uint32_t kCompHasSceneDepth = 1;
constexpr std::uint32_t kCompSceneReverseZ = 2;
constexpr std::uint32_t kCompClearDepthOnly = 4;
constexpr std::uint32_t kCompRightHanded = 8;
constexpr std::uint32_t kCompOutputSrgbEncode = 16;
constexpr std::uint32_t kCompUseHostSkyFog = 32;
constexpr std::uint32_t kCompFlipHostTexturesY = 64;
constexpr std::uint32_t kCompClassicSkyRemainder = 128;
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
constexpr UINT kDrawDescriptors = 4 + kAtlasPageCount + 2;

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
    bool knownEmpty{};
    bool enclosedSolid{};
    bool airWithUnknown{};
    bool hasUnobservedBoundary{};
    std::uint8_t faceOctants{0xff};
    std::uint8_t uncertainOctants{};
    bool active{};
    std::uint32_t gpuSlot{};
    std::array<std::int8_t, 3> minCell{0, 0, 0};
    std::array<std::int8_t, 3> maxCell{32, 32, 32};
    std::uint32_t quadOffset{};
    std::uint32_t quadCapacity{};
    std::uint32_t allocationSlots{};
    std::array<std::uint32_t, kChannelCount> channelOffsets{};
    std::array<std::uint32_t, kChannelCount> channelCounts{};
    std::array<std::array<std::uint32_t, 9>, kChannelCount> octantStarts{};
    bool wasSubdivided{};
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
    float terrainRadius, maxRadius, subdivide, coarsen, detailDistance;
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
    std::vector<NodeKey> slotKeysSnapshot;
    std::uint64_t slotGeneration{};
    bool hasPendingReadback{};
    bool usedOpaqueHistory{};
    bool hasTimestamps{};
    bool traceSelectedKeys{}, retainCaptureStats{};
    std::uint32_t focusedRequestLimit{};
    std::optional<std::array<std::int32_t, 5>> watchedNode;
};

struct Surfaces {
    UINT width{};
    UINT height{};
    UINT hiZMips{};
    ComPtr<ID3D12Resource> lodColor;
    ComPtr<ID3D12Resource> lodDepth, opaqueHistory;
    ComPtr<ID3D12Resource> translucentDepth;
    ComPtr<ID3D12Resource> sunMask; // R8: zero for sky/water, positive for an opaque caster
    D3D12_RESOURCE_STATES sunMaskState{D3D12_RESOURCE_STATE_RENDER_TARGET};
    ComPtr<ID3D12Resource> hiZ;
    D3D12_RESOURCE_STATES lodColorState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES lodDepthState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES translucentDepthState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES hiZState{};
    UINT baseWidth{}, baseHeight{}, tailGroups{};
    ComPtr<ID3D12DescriptorHeap> depthViews; // mip UAVs, full pyramid SRV, previous depth SRV
};

struct CompositePsoKey {
    DXGI_FORMAT rtvFormat{};
    DXGI_FORMAT dsvFormat{};
    UINT sampleCount{1};
    UINT sampleQuality{};
    bool operator==(const CompositePsoKey&) const = default;
    bool operator<(const CompositePsoKey& o) const noexcept {
        return std::tie(rtvFormat, dsvFormat, sampleCount, sampleQuality) <
               std::tie(o.rtvFormat, o.dsvFormat, o.sampleCount, o.sampleQuality);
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
        rtvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3);
        dsvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);

        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&budgetAdapter));
        createPipelines();
        createStaticDummies();

        const std::uint64_t alignedPool = std::clamp<std::uint64_t>(
            ((initialPoolBytes + kPageBytes - 1) / kPageBytes) * kPageBytes,
            kPageBytes, kMaxMegaBufferBytes);
        initMegaBuffer(alignedPool);
        initGpuBuffers();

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
                                       kCompositeOffset + 2 * kCompositeStride,
                                       D3D12_RESOURCE_STATE_GENERIC_READ);
            check(slot.cbUpload->Map(0, nullptr, reinterpret_cast<void**>(&slot.cbMapped)), "Map frame CB");
        }


        refreshBudget(nullptr);
    }

    ~Impl() {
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
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
            D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kHiZViews, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = {0, 0, 8};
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

            D3D12_COMPUTE_PIPELINE_STATE_DESC redDesc{};
            redDesc.pRootSignature = hiZRoot.Get();
            redDesc.CS = {horizon_v2_hiz_reduce_cs, sizeof(horizon_v2_hiz_reduce_cs)};
            check(device->CreateComputePipelineState(&redDesc, IID_PPV_ARGS(hiZReducePso.GetAddressOf())), "HiZReducePSO");
        }

        // 2. Select & Cull Root Signature & PSO
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3u, 0, 0, 0};
            D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 7u, 0, 0, 0};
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
        }

        // 3. Quad Render Root Signature, Command Signature & Channel PSOs (LH + RH)
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kDrawDescriptors, 0, 0, 0};
            std::array<D3D12_ROOT_PARAMETER, 4> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = {0, 0, 2}; // b0: nodeSlot and firstQuad (ExecuteIndirect)
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[1].Constants = {2, 0, 1}; // b2: channelIndex
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[2].Descriptor = {1, 0}; // b1: FrameConstants
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable = {1, &srvRange}; // t0..t3
            params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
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

            std::array<D3D12_INDIRECT_ARGUMENT_DESC, 2> args{};
            args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
            args[0].Constant.RootParameterIndex = 0;
            args[0].Constant.DestOffsetIn32BitValues = 0;
            args[0].Constant.Num32BitValuesToSet = 2;
            args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
            D3D12_COMMAND_SIGNATURE_DESC csDesc{};
            csDesc.ByteStride = sizeof(GpuIndirectDrawArgs);
            csDesc.NumArgumentDescs = static_cast<UINT>(args.size());
            csDesc.pArgumentDescs = args.data();
            check(device->CreateCommandSignature(&csDesc, drawRoot.Get(), IID_PPV_ARGS(commandSig.GetAddressOf())),
                  "CreateCommandSignature");

            const auto makeChannelPso = [&](std::size_t ch, bool rightHanded, bool sunMask = false) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = drawRoot.Get();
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

                ComPtr<ID3D12PipelineState> pso;
                check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())), "CreateV2ChannelPSO");
                return pso;
            };
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                channelPsoLh[ch] = makeChannelPso(ch, false);
                channelPsoRh[ch] = makeChannelPso(ch, true);
                if (ch < 3) {
                    sunPsoLh[ch] = makeChannelPso(ch, false, true);
                    sunPsoRh[ch] = makeChannelPso(ch, true, true);
                }
            }
        }

        // 4. Composite Root Signature (matches lod_composite.hlsl)
        {
            D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 0, 0, 0};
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
    }

    ID3D12PipelineState* getCompositePso(DXGI_FORMAT rtvFormat, DXGI_FORMAT dsvFormat,
                                         UINT sampleCount, UINT sampleQuality) {
        const CompositePsoKey key{rtvFormat, dsvFormat, sampleCount, sampleQuality};
        if (const auto it = compositePsos.find(key); it != compositePsos.end()) {
            return it->second.Get();
        }
        const bool hwDepth = (dsvFormat != DXGI_FORMAT_UNKNOWN);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = compositeRoot.Get();
        desc.VS = {horizon_lod_composite_vs, sizeof(horizon_lod_composite_vs)};
        desc.PS = hwDepth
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

        ComPtr<ID3D12PipelineState> pso;
        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())), "CreateV2CompositePSO");
        auto* raw = pso.Get();
        compositePsos.emplace(key, std::move(pso));
        return raw;
    }

    ID3D12PipelineState* getArkeOcclusionPso() {
        if (arkeOcclusionPso) return arkeOcclusionPso.Get();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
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
        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(arkeOcclusionPso.GetAddressOf())),
              "CreateV2ArkeOcclusionPSO");
        return arkeOcclusionPso.Get();
    }

    ID3D12PipelineState* getArkePso(std::size_t kind, bool rightHanded) {
        const std::size_t idx = kind * 2U + (rightHanded ? 1U : 0U);
        if (arkePsos[idx]) return arkePsos[idx].Get();

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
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

        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(arkePsos[idx].GetAddressOf())),
              "CreateV2ArkePSO");
        return arkePsos[idx].Get();
    }

    ID3D12PipelineState* getShaderpackPso(std::size_t kind, bool rightHanded) {
        const std::size_t idx = kind * 2U + (rightHanded ? 1U : 0U);
        if (shaderpackPsos[idx]) return shaderpackPsos[idx].Get();

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = drawRoot.Get();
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

        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(shaderpackPsos[idx].GetAddressOf())),
              "CreateV2ShaderpackPSO");
        return shaderpackPsos[idx].Get();
    }

    std::uint32_t exportSerial{};
    float previousExportRadius{};
    // 首个真实帧的垂直投影作为"正常 FOV"基准，避免猜一个固定视角导致阈值整体偏移。
    float referenceProjY{};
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
        dummyRgbaTex = makeTexture2D(device, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST);
        zeroStatsUpload = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        check(zeroStatsUpload->Map(0, nullptr, &mapped), "Map zero upload");
        std::memset(mapped, 0, 256);
        zeroStatsUpload->Unmap(0, nullptr);
    }

    void initMegaBuffer(std::uint64_t bytes) {
        megaBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON);
        megaBufferState = D3D12_RESOURCE_STATE_COMMON;
        megaCapacityBytes = bytes;
        const auto totalQuads = static_cast<std::uint32_t>(bytes / kQuadBytes);
        freeList.clear();
        freeList.push_back({0, totalQuads});
        megaStats.capacityBytes = bytes;
        megaStats.pageCount = static_cast<std::uint32_t>((bytes + kPageBytes - 1) / kPageBytes);
    }

    void initGpuBuffers() {
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            argBuffers[ch] = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                                        sizeof(GpuIndirectDrawArgs) * kMaxIndirectPerChannel * (ch == 0 ? 5 : 1),
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            argStates[ch] = D3D12_RESOURCE_STATE_COMMON;
        }
        drawCountsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 256,
                                      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        drawCountsState = D3D12_RESOURCE_STATE_COMMON;
        pageRequestsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                                        sizeof(GpuPageMissRequest) * kMaxPageMissRequests,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        pageRequestsState = D3D12_RESOURCE_STATE_COMMON;
        cullStatsBuffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(GpuCullStats),
                                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        cullStatsState = D3D12_RESOURCE_STATE_COMMON;
    }

    void coalesceFreeList() {
        if (freeList.size() < 2) return;
        std::ranges::sort(freeList, {}, &FreeSpan::offsetQuads);
        std::size_t write = 0;
        for (std::size_t i = 0; i < freeList.size(); ++i) {
            if (write > 0 && freeList[write - 1].offsetQuads + freeList[write - 1].countQuads == freeList[i].offsetQuads) {
                freeList[write - 1].countQuads += freeList[i].countQuads;
            } else {
                freeList[write++] = freeList[i];
            }
        }
        freeList.resize(write);
    }

    std::optional<std::uint32_t> tryAllocQuads(std::uint32_t count) {
        if (count == 0) return 0U;
        for (std::size_t i = 0; i < freeList.size(); ++i) {
            if (freeList[i].countQuads >= count) {
                const auto offset = freeList[i].offsetQuads;
                freeList[i].offsetQuads += count;
                freeList[i].countQuads -= count;
                if (freeList[i].countQuads == 0) {
                    freeList.erase(freeList.begin() + static_cast<std::ptrdiff_t>(i));
                }
                return offset;
            }
        }
        return std::nullopt;
    }

    bool growMegaBuffer(ID3D12GraphicsCommandList* list, std::uint64_t requiredExtraBytes, std::uint64_t fence) {
        if (budgetInfo.poolTargetBytes <= megaCapacityBytes) return false;
        if (budgetMode == VramBudgetMode::Ultra) refreshBudget(nullptr);
        const auto targetCap = std::min<std::uint64_t>(budgetInfo.poolTargetBytes, kMaxMegaBufferBytes);
        const auto needed = megaCapacityBytes + std::max(requiredExtraBytes, kPageBytes);
        const auto grown = std::min<std::uint64_t>(
            std::max(megaCapacityBytes * 2ULL, ((needed + kPageBytes - 1) / kPageBytes) * kPageBytes),
            std::max(targetCap, kPageBytes));
        if (grown <= megaCapacityBytes) return false;

        auto nextBuf = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, grown, D3D12_RESOURCE_STATE_COPY_DEST,
                                  D3D12_RESOURCE_FLAG_NONE, true);
        if (!nextBuf) {
            budgetInfo.poolTargetBytes = megaCapacityBytes;
            return false;
        }
        // 在录制或移交前先保存额外引用；退役队列分配失败不能释放在途资源。
        deferredResources.push_back({megaBuffer, fence});
        if (megaBufferState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            const auto b = transition(megaBuffer.Get(), megaBufferState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &b);
            megaBufferState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        list->CopyBufferRegion(nextBuf.Get(), 0, megaBuffer.Get(), 0, megaCapacityBytes);
        const auto oldQuads = static_cast<std::uint32_t>(megaCapacityBytes / kQuadBytes);
        const auto newQuads = static_cast<std::uint32_t>(grown / kQuadBytes);
        megaBuffer = std::move(nextBuf);
        megaBufferState = D3D12_RESOURCE_STATE_COPY_DEST;
        megaCapacityBytes = grown;
        freeList.push_back({oldQuads, newQuads - oldQuads});
        coalesceFreeList();
        megaStats.capacityBytes = grown;
        megaStats.pageCount = static_cast<std::uint32_t>((grown + kPageBytes - 1) / kPageBytes);
        return true;
    }

    void retireQuads(const ResidentNode& node, std::uint64_t fence) {
        const auto count = node.allocationSlots;
        if (count == 0) return;
        const auto bytes = static_cast<std::uint64_t>(count) * kQuadBytes;
        retiredSpans.push_back({node.quadOffset, count, fence});
        megaStats.liveUsedBytes -= bytes;
        megaStats.residentQuads -= node.quadCapacity;
        megaStats.pendingRecycleBytes += bytes;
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

            // Upload packed quads via staging buffer; rollback the fresh span if staging fails
            // so an existing active node remains completely untouched.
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
                freeList.push_back({offset, slots});
                coalesceFreeList();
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
        // A failed replacement must leave the old draw ranges live. Retire them only
        // after recording the replacement upload successfully.
        if (node.active) retireQuads(node, submissionFence);
        if (!node.active) ++megaStats.residentNodes;
        reusableDepth = false;
        cachedHierarchyOptions.reset();
        if (!node.link) {
            node.link = &spatialLink(mesh.key);
            node.link->slot = slotIdx;
            ++slotGeneration;
        }
        node.key = mesh.key;
        node.origin = nodeOriginBlock(mesh.key);
        node.keyHash = static_cast<UINT>(NodeKeyHash{}(mesh.key));
        node.revision = mesh.revision;
        node.childMask = mesh.childMask;
        // In a partially populated octree an emitted cluster can extend into an octant
        // outside the saved child mask. Keep drawing it and ask for its own replacement.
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
            node.octantStarts[ch] = mesh.octantQuadStarts[ch];
            requiredQuads = std::max(requiredQuads, node.channelCounts[ch]);
            chCursor += node.channelCounts[ch];
        }
        return true;
    }

    void removeNode(std::int64_t epoch, const NodeKey& key, std::uint64_t submissionFence) {
        if (epoch != worldEpoch) return;
        const auto it = keyToSlot.find(key);
        if (it == keyToSlot.end()) return;
        const auto slotIdx = it->second;
        auto& node = resident[slotIdx];
        if (node.active) {
            retireQuads(node, submissionFence);
            --megaStats.residentNodes;
        }
        reusableDepth = false;
        cachedHierarchyOptions.reset();
        unlink(key,node.link);
        ++slotGeneration;
        node = {};
        freeNodeSlots.push_back(slotIdx);
        keyToSlot.erase(it);
    }

    void clearNodes(std::uint64_t submissionFence) {
        for (auto& node : resident) {
            if (node.active) {
                retireQuads(node, submissionFence);
            }
            node = {};
        }
        resident.clear();
        records.clear();
        reusableDepth = false;
        cachedHierarchyOptions.reset();
        keyToSlot.clear();
        links.clear();
        ++slotGeneration;
        freeNodeSlots.clear();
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
            info.localUsageBytes = megaStats.liveUsedBytes + megaStats.pendingRecycleBytes;
        } else {
            const auto now = std::chrono::steady_clock::now();
            if (budgetAdapter && now >= nextBudgetQuery) {
                DXGI_QUERY_VIDEO_MEMORY_INFO sample{};
                if (SUCCEEDED(budgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &sample)))
                    memorySample = sample;
                nextBudgetQuery = now + std::chrono::seconds(1);
            }
            info.localBudgetBytes = memorySample.Budget;
            info.localUsageBytes = memorySample.CurrentUsage;
            if (info.localBudgetBytes == 0) {
                info.localBudgetBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
            }
        }
        // Reserve host headroom first, then apply the selected share of the remaining budget.
        const std::uint64_t hostHeadroom = std::min<std::uint64_t>(info.localBudgetBytes / 3ULL,
                                                                   512ULL * 1024ULL * 1024ULL);
        const std::uint64_t usable = info.localBudgetBytes > hostHeadroom
            ? info.localBudgetBytes - hostHeadroom : info.localBudgetBytes / 2ULL;
        std::uint64_t target = usable / 2;
        double pressureStart = 0.75;
        if (budgetMode == VramBudgetMode::Low) {
            target = usable / 3;
            pressureStart = 0.60;
        } else if (budgetMode == VramBudgetMode::High) {
            target = usable - usable / 3;
            pressureStart = 0.85;
        } else if (budgetMode == VramBudgetMode::Ultra) {
            target = usable - usable / 5;
            pressureStart = 0.90;
            // Growth temporarily holds both buffers until a GPU fence completes.
            const auto freeBytes = info.localBudgetBytes - std::min(info.localBudgetBytes, info.localUsageBytes);
            target = std::min(target, std::max(megaCapacityBytes, freeBytes));
        }
        info.poolTargetBytes = std::clamp(target, kPageBytes, kMaxMegaBufferBytes);
        if (budgetMode == VramBudgetMode::Ultra)
            info.poolTargetBytes = std::min(info.poolTargetBytes, info.localBudgetBytes);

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
            device->CreateRenderTargetView(surfaces.sunMask.Get(), nullptr, rtv);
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
        retain(surfaces.opaqueHistory);
        retain(surfaces.hiZ);
        surfaces = {};
        surfaces.width = width;
        surfaces.height = height;
        surfaces.baseWidth = std::bit_ceil((width + 1) / 2);
        surfaces.baseHeight = std::bit_ceil((height + 1) / 2);
        surfaces.hiZMips = std::bit_width(std::max(surfaces.baseWidth, surfaces.baseHeight));
        for (UINT mip = 5; mip < surfaces.hiZMips; ++mip)
            surfaces.tailGroups += std::max(1u, surfaces.baseWidth >> mip) * std::max(1u, surfaces.baseHeight >> mip);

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
        surfaces.depthViews = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHiZViews + 3);
        auto handle = surfaces.depthViews->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        for (UINT mip = 0; mip < kHiZViews; ++mip) {
            uav.Texture2D.MipSlice = mip < surfaces.hiZMips ? mip : 0;
            device->CreateUnorderedAccessView(mip < surfaces.hiZMips ? surfaces.hiZ.Get() : nullptr, nullptr, &uav, handle);
            handle.ptr += srvStride;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = surfaces.hiZMips;
        device->CreateShaderResourceView(surfaces.hiZ.Get(), &srv, handle);
        handle.ptr += srvStride;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(surfaces.lodDepth.Get(), &srv, handle);

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(surfaces.lodDepth.Get(), &dsvDesc,
                                       dsvHeap->GetCPUDescriptorHandleForHeapStart());
        hasPrevFrameDepth = false;
    }

    struct UploadSlice {
        ID3D12Resource* resource{};
        std::uint64_t offset{};
        std::byte* data{};
    };
    struct UploadRange { std::uint64_t fence, end; };
    ComPtr<ID3D12Resource> uploadRing;
    std::byte* uploadMapped{};
    std::uint64_t uploadCapacity{}, uploadHead{}, uploadTail{};
    std::deque<UploadRange> uploadRanges;

    // Monotonic byte cursors distinguish a full ring from an empty one. Never wrap
    // a single CopyBufferRegion across the end of the physical allocation.
    UploadSlice stage(std::uint64_t bytes, std::uint64_t fence, std::uint64_t alignment = 16) {
        const auto align = [alignment](std::uint64_t value) { return (value + alignment - 1) & ~(alignment - 1); };
        // Large atlas pages are one-time transfers. Keep their staging fence-owned
        // instead of growing the permanent per-frame ring to the size of the pack.
        if (alignment == D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT && bytes > (8u << 20)) {
            auto page = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* mapped{};
            const D3D12_RANGE noRead{0,0};
            check(page->Map(0, &noRead, &mapped), "Map atlas staging");
            UploadSlice slice{page.Get(), 0, static_cast<std::byte*>(mapped)};
            deferredResources.push_back({std::move(page), fence});
            ++megaStats.stagingAllocations;
            return slice;
        }
        auto begin = align(uploadHead);
        if (uploadCapacity && begin % uploadCapacity + bytes > uploadCapacity)
            begin += uploadCapacity - begin % uploadCapacity;
        if (!uploadRing || begin + bytes - uploadTail > uploadCapacity) {
            const auto capacity = std::max({std::uint64_t{1} << 20, uploadCapacity * 2, (bytes + 511) & ~std::uint64_t{511}});
            auto next = makeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, capacity, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* data{};
            const D3D12_RANGE noRead{0, 0};
            check(next->Map(0, &noRead, &data), "Map upload ring");
            if (!uploadRanges.empty()) deferredResources.push_back({uploadRing, uploadRanges.back().fence});
            uploadRing = std::move(next);
            uploadMapped = static_cast<std::byte*>(data);
            uploadCapacity = capacity;
            uploadRanges.clear();
            begin = uploadTail = 0;
            ++megaStats.stagingAllocations;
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
            D3D12_TEXTURE_COPY_LOCATION srcFloat{}, dstFloat{}, srcRgba{}, dstRgba{};
            srcFloat.pResource = zeroStatsUpload.Get();
            srcFloat.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcFloat.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            dstFloat.pResource = dummyFloatTex.Get();
            dstFloat.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dstFloat, 0, 0, 0, &srcFloat, nullptr);

            srcRgba.pResource = zeroStatsUpload.Get();
            srcRgba.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcRgba.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            dstRgba.pResource = dummyRgbaTex.Get();
            dstRgba.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dstRgba, 0, 0, 0, &srcRgba, nullptr);

            const std::array<D3D12_RESOURCE_BARRIER, 2> ready{
                transition(dummyFloatTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transition(dummyRgbaTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            };
            list->ResourceBarrier(static_cast<UINT>(ready.size()), ready.data());
            dummiesInitialized = true;
        }
        if (styleDirty) {
            const GpuQuadStyle fallback{};
            uploadTable(list, fence, styleBuffer, styleBufferCapacity,
                        styleCpu && !styleCpu->empty() ? styleCpu->data() : &fallback,
                        static_cast<std::size_t>(styleCount) * sizeof(GpuQuadStyle),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            styleCpu.reset();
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
            for (UINT first = 0; first < count; first += kAtlasPageSlices) {
                const UINT slices = std::min(kAtlasPageSlices, count - first);
                auto& page = atlasPages[first / kAtlasPageSlices];
                page = makeTexture2D(device, 16, 16, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr, 5, slices);
                const auto desc = page->GetDesc();
                std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(5 * slices);
                UINT64 bytes{};
                device->GetCopyableFootprints(&desc, 0, 5 * slices, 0, layouts.data(), nullptr, nullptr, &bytes);
                const auto staging = stage(bytes, fence, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                for (UINT slice = 0; slice < slices; ++slice) {
                    const auto* texels = pendingAtlas->faces[first + slice].data();
                    for (UINT mip = 0; mip < 5; ++mip) {
                        const UINT sub = slice * 5 + mip, width = 16u >> mip;
                        auto layout = layouts[sub];
                        for (UINT row = 0; row < width; ++row)
                            std::memcpy(staging.data + layout.Offset + row * layout.Footprint.RowPitch,
                                        texels + row * width, width * sizeof(UINT));
                        texels += width * width;
                        layout.Offset += staging.offset;
                        D3D12_TEXTURE_COPY_LOCATION src{};
                        src.pResource = staging.resource;
                        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        src.PlacedFootprint = layout;
                        D3D12_TEXTURE_COPY_LOCATION dst{};
                        dst.pResource = page.Get();
                        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        dst.SubresourceIndex = sub;
                        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    }
                }
                const auto ready = transition(page.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(1, &ready);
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

    // Slot ownership, coverage and quad ranges only change when a resident mesh changes.
    void rebuildNodeHierarchy(ID3D12GraphicsCommandList* list, const V2PassOptions& options, std::uint64_t fence) {
        const auto count = resident.size();
        records.assign(std::max<std::size_t>(1, count), {});
        std::vector<ClusterRanges> clusters;
        maxChannelDraws.fill(0);
        // Evaluate each resident subtree once, independent of upload/slot order. A
        // meshless interior can replace the parent only if all required octants
        // have coverage; a zero-quad unknown leaf is still not coverage.
        constexpr int kUncomputed = -1;
        std::vector<int> readyMasks(options.enableLodSelection ? count : 0, kUncomputed);
        const auto readyChildren = [&](auto&& self, std::size_t slot) -> std::uint8_t {
            auto& cached = readyMasks[slot];
            if (cached != kUncomputed) return static_cast<std::uint8_t>(cached);
            const auto& node = resident[slot];
            std::uint8_t mask = 0;
            if (node.key.lod > 0) {
                for (std::uint8_t oct = 0; oct < 8; ++oct) {
                    if ((node.childMask & (1U << oct)) == 0) continue;
                    const auto* childLink = node.link->children[oct];
                    if (!childLink || childLink->slot == UINT_MAX) continue;
                    const auto& child = resident[childLink->slot];
                    // 未知不是空气；但父网格在此区没有任何面，不会因退场撤掉该区覆盖。
                    const bool noParentFaces = node.quadCapacity != 0 && !(node.faceOctants & (1u << oct));
                    // A coarse cell built from incomplete samples cannot certify the missing child surface.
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
            cached = mask;
            return mask;
        };

        for (std::size_t i = 0; i < count; ++i) {
            const auto& node = resident[i];
            if (!node.active) continue;
            const std::uint8_t readyMask = options.enableLodSelection ? readyChildren(readyChildren, i) : 0;

            std::uint32_t parentSlot = 0xFFFFFFFFU;
            std::uint32_t parentOctantMask = 0;
            // A streaming eviction may leave a leaf and its covering grandparent resident.
            // Connect them so the fallback and the leaf cannot both draw the same surface.
            for (auto* branch = node.link; branch->parent; branch = branch->parent) {
                const auto slot = branch->parent->slot;
                if (slot == UINT_MAX) continue;
                const auto& ancestor = resident[slot];
                const auto octant = 1u << branch->octant;
                if (((ancestor.childMask | (ancestor.quadCapacity ? ancestor.faceOctants : 0)) & octant) != 0) {
                    parentSlot = slot;
                    parentOctantMask = octant;
                    break;
                }
            }

            auto& r = records[i];
            r.channelOffsets = node.channelOffsets;
            r.channelCounts = node.channelCounts;
            if (node.allocationSlots > node.quadCapacity)
                r.stylePaletteBytes = static_cast<std::uint32_t>((node.quadOffset + node.quadCapacity) * kQuadBytes);
            if (node.key.lod && node.quadCapacity && std::ranges::all_of(
                    std::array<std::size_t, 4>{0, 1, 2, 3},
                    [&](auto ch) { return node.octantStarts[ch][8] == node.channelCounts[ch]; })) {
                r.clusterIndex = static_cast<std::uint32_t>(clusters.size());
                auto& ranges = clusters.emplace_back();
                for (std::size_t oct = 0; oct < ranges.size(); ++oct)
                    for (std::size_t ch = 0; ch < kChannelCount; ++ch) ranges[oct][ch] = node.octantStarts[ch][oct];
            }

            // A whole page emits one command per nonempty channel. A partial page can emit
            // one per octant, and every emitted range contains at least one quad.
            const UINT maxRanges = r.clusterIndex == UINT_MAX ? 1U : 8U;
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                maxChannelDraws[ch] = std::min(kMaxIndirectPerChannel,
                    maxChannelDraws[ch] + std::min(maxRanges, r.channelCounts[ch]));
            }

            r.hierarchy[1] = node.childMask | (static_cast<std::uint32_t>(readyMask) << 8U) |
                (parentOctantMask << 16U) | (static_cast<std::uint32_t>(node.faceOctants) << 24U);
            r.hierarchy[2] = parentSlot;
        }
        // Only clustered parents need ranges. Leaves and camera motion do not add table traffic.
        if (clusters.empty()) clusters.emplace_back();
        uploadTable(list, fence, clusterBuffer, clusterCapacity, clusters.data(),
                    clusters.size() * sizeof(ClusterRanges), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        clusterRangeCount = static_cast<UINT>(clusters.size() * std::tuple_size_v<ClusterRanges>);
    }

    void uploadNodeRecords(ID3D12GraphicsCommandList* list, const FrameViewContext& view,
                           const V2PassOptions& options, std::uint64_t fence,
                           FrameReadbackSlot& frame, bool squareTerrainRadius) {
        const std::size_t count = resident.size();
        if (frame.slotGeneration != slotGeneration) {
            frame.slotKeysSnapshot.resize(count);
            for (std::size_t i = 0; i < count; ++i) frame.slotKeysSnapshot[i] = resident[i].key;
            frame.slotGeneration = slotGeneration;
        }
        const auto hierarchyOptions = std::pair{options.enableLodSelection, options.debugLegacyReady};
        if (cachedHierarchyOptions != hierarchyOptions || records.size() != std::max<std::size_t>(1, count)) {
            lastRecordInputs.reset();
            reusableDepth = false;
            rebuildNodeHierarchy(list, options, fence);
            cachedHierarchyOptions = hierarchyOptions;
        }

        const float projX = std::abs(view.lodProjReverseZ[0]);
        const float projY = std::abs(view.lodProjReverseZ[5]);
        const float focalLengthPx = projY * view.viewport.Height * 0.5F;
        // 按视口角落的斜距/轴深比估算像素误差，不让同一地形因转头而换级。
        const float edgeX = (1.0F + std::abs(view.lodProjReverseZ[8])) / std::max(projX, 0.01F);
        const float edgeY = (1.0F + std::abs(view.lodProjReverseZ[9])) / std::max(projY, 0.01F);
        const float screenErrorScale = 1.0F + edgeX * edgeX + edgeY * edgeY;
        Matrix4 legacyClip{};
        if (options.debugLegacyProjectedError) legacyClip = storeMatrix(XMMatrixMultiply(
            loadMatrix(view.view), loadMatrix(view.lodProjReverseZ)));
        // 阈值随视场缩放：拉近（缩小 FOV）时 projY 变大 → 阈值变小 → 更细；
        // 缩回去时 projY 回到基准 → 阈值恢复 → 细节回落，省下被放大时才需要的面。
        // 基准取"本机正常视场"（首帧），而不是写死 70°：
        // 写死会让 FOV 不是 70 的玩家从一开始就被整体放大/缩小阈值，
        // 实测就是四边形从 566 万涨到 2174 万那种量级的差。
        if (referenceProjY <= 0.0F) referenceProjY = projY;
        const float fovRatio = referenceProjY / std::max(projY, 0.05F);
        const float fovScaleSq = std::clamp(fovRatio * fovRatio, 0.05F, 8.0F);
        const float effSubdivide = options.subdividePxSq * budgetInfo.errorScale * fovScaleSq;
        const float effCoarsen = options.coarsenPxSq * budgetInfo.errorScale * fovScaleSq;
        const RecordInputs inputs{view.cameraPosDouble,legacyClip,focalLengthPx,screenErrorScale,effSubdivide,
            effCoarsen,options.blockDetailDistance,options.debugLegacyProjectedError,options.traceSelectedKeys,options.watchedNode};
        if (lastRecordInputs == inputs && !traceCut) return;
        bool hysteresisChanged = false;

        for (std::size_t i = 0; i < count; ++i) {
            auto& node = resident[i];
            if (!node.active) continue;

            const auto& origin = node.origin;
            const float relX = static_cast<float>(static_cast<double>(origin[0]) - view.cameraPosDouble[0]);
            const float relY = static_cast<float>(static_cast<double>(origin[1]) - view.cameraPosDouble[1]);
            const float relZ = static_cast<float>(static_cast<double>(origin[2]) - view.cameraPosDouble[2]);
            const float scale = static_cast<float>(1ULL << node.key.lod);

            auto& r = records[i];
            r.originRelAndScale = {relX, relY, relZ, scale};
            r.boundsMinAndLod = {
                relX + static_cast<float>(node.minCell[0]) * scale,
                relY + static_cast<float>(node.minCell[1]) * scale,
                relZ + static_cast<float>(node.minCell[2]) * scale,
                static_cast<float>(node.key.lod),
            };
            r.boundsMaxAndErrorPxSq = {
                relX + static_cast<float>(node.maxCell[0]) * scale,
                relY + static_cast<float>(node.maxCell[1]) * scale,
                relZ + static_cast<float>(node.maxCell[2]) * scale,
            };
            // 用相机到包围盒的距离，避免原地转头触发细分；CPU 与 GPU 共用同一个误差值。
            float distanceSq = 0.0F;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const float nearest = std::clamp(0.0F, r.boundsMinAndLod[axis], r.boundsMaxAndErrorPxSq[axis]);
                distanceSq += nearest * nearest;
            }
            const float errorNumerator = scale * focalLengthPx; // 几何误差为 2^LOD 方块。
            float radialErrPxSq = screenErrorScale * errorNumerator * errorNumerator / std::max(1.0F, distanceSq);
            if (options.debugLegacyProjectedError) {
                float closestW = legacyClip[15];
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float w = legacyClip[axis * 4 + 3];
                    closestW += w * (w >= 0 ? r.boundsMinAndLod[axis] : r.boundsMaxAndErrorPxSq[axis]);
                }
                const float pixels = errorNumerator / std::max(1.0F, closestW);
                radialErrPxSq = pixels * pixels;
            }
            // A normal view should already resolve the cached shore before the player zooms.
            // Pages containing water and land need finer sampling where coarse cells move the bank.
            if (options.blockDetailDistance > 0.0F && !options.debugLegacyProjectedError) {
                const bool shoreline = node.channelCounts[2] && (node.channelCounts[0] || node.channelCounts[1]);
                const float reach = options.blockDetailDistance * (shoreline && node.key.lod <= 2 ? 1.25F : 1.0F);
                const float error = scale * reach;
                radialErrPxSq = std::max(radialErrPxSq, error * error / std::max(1.0F, distanceSq));
            }
            r.boundsMaxAndErrorPxSq[3] = radialErrPxSq;

            // 无可绘制的回退面不挡住已就绪的后代；缺页优先级仍使用实际误差。
            const auto readyMask = (r.hierarchy[1] >> 8U) & 255U;
            const bool noFallback = !node.knownEmpty && node.quadCapacity == 0;
            const bool coveredSubtree = node.childMask && (readyMask & node.childMask) == node.childMask;
            const bool refineIncomplete = node.hasUnobservedBoundary && coveredSubtree;
            const bool wasSubdivided = node.wasSubdivided;
            const float thresh = wasSubdivided ? effCoarsen : effSubdivide;
            // refineIncomplete 只能"跟着阈值走"，不能凌驾于阈值之上：
            // 以前它无条件强制细分，于是任何带未观测边界的页一旦细化就再也不会回落。
            const bool refineWanted = refineIncomplete && radialErrPxSq > thresh;
            node.wasSubdivided = options.enableLodSelection && node.key.lod > 0 && node.childMask != 0 &&
                (noFallback || refineWanted || radialErrPxSq > thresh) && coveredSubtree;

            hysteresisChanged |= wasSubdivided != node.wasSubdivided;
            std::uint32_t flags = 1U;
            if (node.knownEmpty) flags |= 2U;
            if (r.hierarchy[2] != 0xFFFFFFFFU) flags |= 4U;
            if (wasSubdivided) flags |= 8U;
            if (noFallback) flags |= 16U;
            if (refineIncomplete) flags |= 128U;
            if (options.watchedNode) {
                const auto& target = *options.watchedNode;
                if (target == std::array<std::int32_t, 5>{node.key.dimension, node.key.lod,
                        node.key.x, node.key.y, node.key.z}) flags |= 32U;
                if (node.key.dimension == target[0] && node.key.lod < target[1] && target[1] <= kV2MaxLod) {
                    auto branch = node.key;
                    while (branch.lod + 1 < target[1]) branch = parentOf(branch);
                    const auto parent = parentOf(branch);
                    if (parent.x == target[2] && parent.y == target[3] && parent.z == target[4]) {
                        // 按空间键归属，不依赖中间页驻留。保留直接子页与更细后代的区别。
                        const unsigned shift = branch.lod == node.key.lod ? 8u : 16u;
                        flags |= 1u << (shift + octantOf(branch.x, branch.y, branch.z));
                    }
                }
            }
            if (r.clusterIndex != UINT_MAX) flags |= 64U;
            r.hierarchy[0] = flags;
            r.hierarchy[3] = options.traceSelectedKeys ? node.keyHash : 0u;
        }

        if (std::exchange(traceCut, false)) {
            tracedCut.clear();
            const auto planes = extractFrustumPlanes(storeMatrix(XMMatrixMultiply(
                loadMatrix(view.view), loadMatrix(view.lodProjReverseZ))));
            const auto wants = [&](const GpuNodeRecord& r) {
                return r.boundsMinAndLod[3] > 0 && ((r.hierarchy[0] & (16u | 128u)) ||
                    r.boundsMaxAndErrorPxSq[3] > ((r.hierarchy[0] & 8u) ? effCoarsen : effSubdivide));
            };
            const auto yields = [&](const GpuNodeRecord& r) {
                const auto mask = r.hierarchy[1] & 255u;
                return mask && wants(r) && ((r.hierarchy[1] >> 8) & mask) == mask;
            };
            const auto visible = [&](const GpuNodeRecord& r) {
                const auto& lo = r.boundsMinAndLod;
                const auto& hi = r.boundsMaxAndErrorPxSq;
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
                if (!resident[i].active || resident[i].knownEmpty || !resident[i].quadCapacity || !visible(r)) continue;
                const auto& hi = r.boundsMaxAndErrorPxSq;
                if (options.enableLodSelection && (yields(r) ||
                    (options.waitForFineCoverage && (r.hierarchy[1] & 255u) && wants(r)))) continue;
                bool covered = false;
                if (options.enableLodSelection) {
                    auto slot = r.hierarchy[2];
                    auto ownOctant = (r.hierarchy[1] >> 16U) & 255U;
                    for (unsigned hop = 0; hop < kV2MaxLod && slot < count; ++hop) {
                        const auto& ancestor = records[slot];
                        const bool hasFaces = (ancestor.hierarchy[1] >> 24U) & ownOctant;
                        const bool yieldedOctant = wants(ancestor) && (ancestor.hierarchy[0] & 64u) &&
                            ((ancestor.hierarchy[1] >> 8U) & ownOctant);
                        if (hasFaces && !yieldedOctant && (ancestor.hierarchy[0] & 17u) == 1u && visible(ancestor) && !yields(ancestor) &&
                            !(options.waitForFineCoverage && (ancestor.hierarchy[1] & 255u) && wants(ancestor))) {
                            covered = true;
                            break;
                        }
                        ownOctant = (ancestor.hierarchy[1] >> 16U) & 255U;
                        slot = ancestor.hierarchy[2];
                    }
                }
                if (!covered) tracedCut.push_back({resident[i].key, static_cast<std::uint8_t>(r.hierarchy[1]),
                    static_cast<std::uint8_t>(r.hierarchy[1] >> 8), hi[3], (r.hierarchy[0] & 8u) ? effCoarsen : effSubdivide});
            }
        }

        if (hysteresisChanged) {
            reusableDepth = false;
            lastRecordInputs.reset(); // The next record must see the new "was subdivided" state.
        } else lastRecordInputs = inputs;
        uploadTable(list, fence, nodeBuffer, nodeBufferCapacity, records.data(),
                    records.size() * sizeof(GpuNodeRecord), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle(UINT index) const noexcept {
        auto h = srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(index) * srvStride;
        return h;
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
        if (budgetMode != options.quality.vramBudgetMode) {
            budgetMode = options.quality.vramBudgetMode;
            refreshBudget(nullptr);
        }
        const UINT width = std::max(1U, static_cast<UINT>(std::lround(view.viewport.Width)));
        const UINT height = std::max(1U, static_cast<UINT>(std::lround(view.viewport.Height)));
        const auto fence = attachments.submissionFence;
        latestSubmission = std::max(latestSubmission, fence);

        if (timestampQueue && timestampFrequency == 0) {
            UINT64 freq{};
            if (SUCCEEDED(timestampQueue->GetTimestampFrequency(&freq))) {
                timestampFrequency = freq;
            }
        }

        ensureSurfaces(width, height, fence, attachments.shaderpackTarget != nullptr || attachments.arke.has_value());
        uploadStylesAndAtlasIfNeeded(list, fence);

        const UINT ringIdx = nextFrameIndex++ % kFrameRingCount;
        auto& frameSlot = frames[ringIdx];
        frameSlot.fence = fence;
        frameSlot.epoch = worldEpoch;
        frameSlot.depthCameraQpc = view.depthCameraQpc;
        frameSlot.latestCameraQpc = view.latestCameraQpc;
        frameSlot.cameraPosition = view.cameraPosDouble;
        frameSlot.hasPendingReadback = true;
        frameSlot.traceSelectedKeys = options.traceSelectedKeys;
        frameSlot.retainCaptureStats = options.retainCaptureStats;
        frameSlot.watchedNode = options.watchedNode;
        frameSlot.hasTimestamps = timestampsSupported && timestampFrequency > 0;
        const UINT tsBase = ringIdx * kTimestampCount;

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 0);
        }

        // 兼容合成按水平正方形裁剪；选层阶段不能先裁掉对角区域。
        const bool squareTerrainRadius = !attachments.shaderpackTarget && options.compositeToHost &&
            attachments.rtvFormat != DXGI_FORMAT_UNKNOWN && view.terrainRadius > 0.0F;
        uploadNodeRecords(list, view, options, fence, frameSlot, squareTerrainRadius);

        if (megaBufferState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            const auto b = transition(megaBuffer.Get(), megaBufferState,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &b);
            megaBufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }

        const UINT descBase = ringIdx * kMaxDescriptorsPerFrame;
        UINT nextDesc = descBase;
        const auto allocDesc = [&](UINT n = 1) -> UINT {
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
            attachments.hostSampleCount == 1 && !attachments.hostDsv.has_value() && !view.scaledSceneDepth;
        const bool canSaveDepth = options.enableHiZ && !hostDepthUsable && !view.shaderpackUncertainView &&
            (!exportingShaderpack || (dualExport && attachments.shaderpackTiming && timingIdentity == attachments.shaderpackIdentity &&
                timingPacket[3] == -8192.f && timingPacket[0] > 0 && float(exportSerial + 1) - timingPacket[0] >= 1.f &&
                float(exportSerial + 1) - timingPacket[0] <= 16.f));
        const float moved = static_cast<float>(std::hypot(view.cameraPosDouble[0] - prevCameraPos[0],
            view.cameraPosDouble[1] - prevCameraPos[1], view.cameraPosDouble[2] - prevCameraPos[2]));
        const float fDot = view.view[2]*prevView[2] + view.view[6]*prevView[6] + view.view[10]*prevView[10];
        const bool continuous = !view.hostPresent || (prevPresent && *view.hostPresent == *prevPresent + 1);
        const HistoryCut currentCut{view.terrainRadius, options.maxRadiusBlocks,
            options.subdividePxSq * budgetInfo.errorScale, options.coarsenPxSq * budgetInfo.errorScale,
            options.blockDetailDistance, options.waitForFineCoverage, options.debugLegacyProjectedError};
        const bool prevDepthUsable = canSaveDepth && hasPrevFrameDepth && reusableDepth && continuous &&
            prevMode == activeMode && previousCut == currentCut && prevGeneration == attachments.resourceGeneration &&
            prevPackIdentity == attachments.shaderpackIdentity && moved < 8.0f && fDot > 0.96f &&
            view.lodProjReverseZ[0] == prevProjection[0] && view.lodProjReverseZ[5] == prevProjection[5];
        frameSlot.usedOpaqueHistory = prevDepthUsable;
        const bool runHiZ = hostDepthUsable || prevDepthUsable;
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

        // 1. Build Hi-Z Pyramid (if enabled and depth source is valid)
        if (runHiZ) {
            // Prepare mip 0 source SRV.
            const UINT srcSrvIdx = allocDesc(1);
            std::array<D3D12_RESOURCE_BARRIER,2> beginBuild{};
            UINT barriers = 0;
            if (hostDepthUsable) {
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx), *attachments.sceneDepthSrv,
                                              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                if (!savedOpaqueCopy && !(surfaces.lodDepthState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
                    beginBuild[barriers++] = transition(surfaces.lodDepth.Get(), surfaces.lodDepthState,
                                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    surfaces.lodDepthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                }
                auto handle = surfaces.depthViews->GetCPUDescriptorHandleForHeapStart();
                handle.ptr += (kHiZViews + (savedOpaqueCopy ? 2 : 1)) * srvStride;
                device->CopyDescriptorsSimple(1, cpuHandle(srcSrvIdx), handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            const auto uavs = allocDesc(kHiZViews);
            device->CopyDescriptorsSimple(kHiZViews, cpuHandle(uavs), surfaces.depthViews->GetCPUDescriptorHandleForHeapStart(),
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            beginBuild[barriers++] = transition(surfaces.hiZ.Get(), surfaces.hiZState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(barriers, beginBuild.data());
            list->SetComputeRootSignature(hiZRoot.Get());
            list->SetPipelineState(hiZCopyPso.Get());
            const std::array<UINT,8> constants{width,height,surfaces.baseWidth,surfaces.baseHeight,
                UINT(hiZIsReverseZ),UINT(hostDepthUsable && view.flipHostTexturesY),surfaces.hiZMips,std::bit_cast<UINT>(maxDepth)};
            list->SetComputeRoot32BitConstants(0, 8, constants.data(), 0);
            list->SetComputeRootDescriptorTable(1, gpuHandle(srcSrvIdx));
            list->SetComputeRootDescriptorTable(2, gpuHandle(uavs));
            list->Dispatch((surfaces.baseWidth + 15) / 16, (surfaces.baseHeight + 15) / 16, 1);
            if (surfaces.tailGroups) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = surfaces.hiZ.Get();
                list->ResourceBarrier(1, &barrier);
                list->SetPipelineState(hiZReducePso.Get());
                list->Dispatch(std::min(1024u,surfaces.tailGroups), (surfaces.tailGroups + 1023) / 1024, 1);
            }
            surfaces.hiZState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const auto readable = transition(surfaces.hiZ.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, surfaces.hiZState);
            list->ResourceBarrier(1, &readable);
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 1);
        }

        // 2. Zero drawCounts and cullStats buffers before Compute Select & Cull.
        {
            std::vector<D3D12_RESOURCE_BARRIER> bars;
            if (drawCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
                bars.push_back(transition(drawCountsBuffer.Get(), drawCountsState, D3D12_RESOURCE_STATE_COPY_DEST));
                drawCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (cullStatsState != D3D12_RESOURCE_STATE_COPY_DEST) {
                bars.push_back(transition(cullStatsBuffer.Get(), cullStatsState, D3D12_RESOURCE_STATE_COPY_DEST));
                cullStatsState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            if (!bars.empty()) list->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
            list->CopyBufferRegion(drawCountsBuffer.Get(), 0, zeroStatsUpload.Get(), 0, 8 * sizeof(UINT));
            list->CopyBufferRegion(cullStatsBuffer.Get(), 0, zeroStatsUpload.Get(), 0, sizeof(GpuCullStats));
        }

        {
            std::vector<D3D12_RESOURCE_BARRIER> bars;
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                if (argStates[ch] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    bars.push_back(transition(argBuffers[ch].Get(), argStates[ch], D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                    argStates[ch] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
            }
            bars.push_back(transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            drawCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            bars.push_back(transition(cullStatsBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            cullStatsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (pageRequestsState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars.push_back(transition(pageRequestsBuffer.Get(), pageRequestsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                pageRequestsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            list->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
        }

        // Write CullConstants & DrawFrameConstants into frame ring CB upload buffer.
        CullConstants cullCb{};
        cullCb.hiZViewProj = hiZViewProj;
        cullCb.frustumPlanes = extractFrustumPlanes(lodViewProj);
        // A sideways translation has no vertical parallax. Bound each axis
        // separately using the translation in homogeneous clip coordinates.
        const float dw = std::abs(hiZViewProj[15] - prevLodViewProj[15]);
        const auto margin = [&](UINT axis, UINT size) {
            if (!prevDepthUsable) return 0.f;
            const float d = std::abs(hiZViewProj[12 + axis] - prevLodViewProj[12 + axis]);
            return 1.f / size + 0.5f * (d + dw) / (minAxisDepth - dw);
        };
        cullCb.hiZSize = {static_cast<float>(width), static_cast<float>(height), margin(0,width), margin(1,height)};
        const float shaderpackRadius = view.terrainRadius > 0.0F ? view.terrainRadius : options.maxRadiusBlocks;
        cullCb.lodParams = {
            options.subdividePxSq * budgetInfo.errorScale,
            options.coarsenPxSq * budgetInfo.errorScale,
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
            kMaxIndirectPerChannel,
            kMaxPageMissRequests,
            static_cast<std::uint32_t>(worldEpoch & 0xFFFFFFFFLL),
            options.enableLodSelection ? 1U : 0U,
        };
        // 每帧轮转缺页配额，持续未满足的节点不能堵住其余节点。
        const auto nodeCount = cullCb.configFlags[0];
        // 保留轮转配额；窄视角可以额外跳过轮转窗口，但总回读预算不变。
        cullCb.focusedRequestLimit = nodeCount > kMaxPageMissRequests &&
            std::abs(view.proj[5]) > kScopedProjectionScale ? kFocusedPageMissRequests : 0;
        frameSlot.focusedRequestLimit = cullCb.focusedRequestLimit;
        lastRequestWindowLimit = kMaxPageMissRequests - cullCb.focusedRequestLimit;
        cullCb.requestWindowSize = std::min(nodeCount, lastRequestWindowLimit);
        cullCb.waitForFineCoverage = options.waitForFineCoverage ? 1u : 0u;
        cullCb.squareTerrainRadius = squareTerrainRadius ? 1u : 0u;
        cullCb.traceSelectedKeys = options.traceSelectedKeys ? 1u : 0u;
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
        std::memcpy(frameSlot.cbMapped + sizeof(CullConstants), &drawCb, sizeof(drawCb));

        // Bind select/cull descriptors (t0=nodes, t1=Hi-Z, t2=octant ranges, u0..u6).
        const UINT selSrvIdx = allocDesc(3);
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC nSrv{};
            nSrv.Format = DXGI_FORMAT_UNKNOWN;
            nSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            nSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nSrv.Buffer.NumElements = static_cast<UINT>(std::max<std::size_t>(1, resident.size()));
            nSrv.Buffer.StructureByteStride = sizeof(GpuNodeRecord);
            device->CreateShaderResourceView(nodeBuffer.Get(), &nSrv, cpuHandle(selSrvIdx + 0));
            nSrv.Buffer.NumElements = clusterRangeCount;
            nSrv.Buffer.StructureByteStride = sizeof(ClusterRanges::value_type);
            device->CreateShaderResourceView(clusterBuffer.Get(), &nSrv, cpuHandle(selSrvIdx + 2));

            D3D12_SHADER_RESOURCE_VIEW_DESC hSrv{};
            hSrv.Format = DXGI_FORMAT_R32_FLOAT;
            hSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            hSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            hSrv.Texture2D.MipLevels = runHiZ ? surfaces.hiZMips : 1;
            if (runHiZ) {
                auto handle = surfaces.depthViews->GetCPUDescriptorHandleForHeapStart();
                handle.ptr += kHiZViews * srvStride;
                device->CopyDescriptorsSimple(1, cpuHandle(selSrvIdx + 1), handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else device->CreateShaderResourceView(dummyFloatTex.Get(), &hSrv, cpuHandle(selSrvIdx + 1));
        }

        const UINT selUavIdx = allocDesc(7);
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = DXGI_FORMAT_UNKNOWN;
            u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            u.Buffer.NumElements = kMaxIndirectPerChannel * (ch == 0 ? 5 : 1);
            u.Buffer.StructureByteStride = sizeof(GpuIndirectDrawArgs);
            device->CreateUnorderedAccessView(argBuffers[ch].Get(), nullptr, &u, cpuHandle(selUavIdx + static_cast<UINT>(ch)));
        }
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = DXGI_FORMAT_R32_TYPELESS;
            u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            u.Buffer.NumElements = 8;
            u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device->CreateUnorderedAccessView(drawCountsBuffer.Get(), nullptr, &u, cpuHandle(selUavIdx + 4));
        }
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = DXGI_FORMAT_UNKNOWN;
            u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            u.Buffer.NumElements = kMaxPageMissRequests;
            u.Buffer.StructureByteStride = sizeof(GpuPageMissRequest);
            device->CreateUnorderedAccessView(pageRequestsBuffer.Get(), nullptr, &u, cpuHandle(selUavIdx + 5));
        }
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = DXGI_FORMAT_UNKNOWN;
            u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            u.Buffer.NumElements = 1;
            u.Buffer.StructureByteStride = sizeof(GpuCullStats);
            device->CreateUnorderedAccessView(cullStatsBuffer.Get(), nullptr, &u, cpuHandle(selUavIdx + 6));
        }

        if (!resident.empty()) {
            list->SetComputeRootSignature(selectRoot.Get());
            list->SetPipelineState(selectPso.Get());
            list->SetComputeRootConstantBufferView(0, frameSlot.cbUpload->GetGPUVirtualAddress());
            list->SetComputeRootDescriptorTable(1, gpuHandle(selSrvIdx));
            list->SetComputeRootDescriptorTable(2, gpuHandle(selUavIdx));
            const UINT count = static_cast<UINT>(resident.size()), groups = (count + 63u) / 64u;
            list->Dispatch(groups, 1, 1);
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2);
        }

        // Transition indirect argument/count buffers -> INDIRECT_ARGUMENT and readbacks -> COPY_SOURCE.
        {
            std::vector<D3D12_RESOURCE_BARRIER> bars;
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                bars.push_back(transition(argBuffers[ch].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT));
                argStates[ch] = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            }
            bars.push_back(transition(drawCountsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT));
            drawCountsState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            bars.push_back(transition(cullStatsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE));
            cullStatsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            bars.push_back(transition(pageRequestsBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE));
            pageRequestsState = D3D12_RESOURCE_STATE_COPY_SOURCE;

            if (!exportingShaderpack && !arkeExport && surfaces.lodColorState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                bars.push_back(transition(surfaces.lodColor.Get(), surfaces.lodColorState, D3D12_RESOURCE_STATE_RENDER_TARGET));
                surfaces.lodColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            if (surfaces.lodDepthState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
                bars.push_back(transition(surfaces.lodDepth.Get(), surfaces.lodDepthState, D3D12_RESOURCE_STATE_DEPTH_WRITE));
                surfaces.lodDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            }
            if (!exportingShaderpack && !arkeExport && hasTranslucent && surfaces.translucentDepthState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                bars.push_back(transition(surfaces.translucentDepth.Get(), surfaces.translucentDepthState,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET));
                surfaces.translucentDepthState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            list->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
        }

        // Copy CullStats and PageRequests to readback buffers.
        list->CopyBufferRegion(frameSlot.statsReadback.Get(), 0, cullStatsBuffer.Get(), 0, sizeof(GpuCullStats));
        list->CopyBufferRegion(frameSlot.requestsReadback.Get(), 0, pageRequestsBuffer.Get(), 0,
                               sizeof(GpuPageMissRequest) * kMaxPageMissRequests);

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

        const D3D12_VIEWPORT localVp{0.0F, height * (1.0F - raster[0]),
                                      width * raster[0], height * raster[0], 0.0F, 1.0F};
        const D3D12_RECT localScissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        list->RSSetViewports(1, &localVp);
        list->RSSetScissorRects(1, &localScissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        if (requiredQuads > indexCapacity) {
            constexpr UINT maxQuads = static_cast<UINT>(kMaxMegaBufferBytes / kQuadBytes);
            static_assert(UINT64(maxQuads) * 6 * sizeof(UINT) <= UINT_MAX);
            const UINT capacity = std::max(requiredQuads, std::min(maxQuads, indexCapacity * 2));
            const UINT bytes = capacity * 6u * sizeof(UINT);
            const auto upload = stage(bytes, fence);
            auto* indices = reinterpret_cast<UINT*>(upload.data);
            constexpr UINT order[]{0,1,2,2,1,3};
            for (UINT q = 0; q < capacity; ++q)
                for (UINT corner : order) *indices++ = 4 * q + corner;
            auto buffer = makeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
            if (indexBuffer) deferredResources.push_back({indexBuffer, fence});
            indexBuffer = std::move(buffer);
            indexCapacity = capacity;
            list->CopyBufferRegion(indexBuffer.Get(), 0, upload.resource, upload.offset, bytes);
            const auto ready = transition(indexBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
            list->ResourceBarrier(1, &ready);
        }
        const D3D12_INDEX_BUFFER_VIEW indices{indexBuffer->GetGPUVirtualAddress(),
            static_cast<UINT>(indexCapacity * 6u * sizeof(UINT)), DXGI_FORMAT_R32_UINT};
        list->IASetIndexBuffer(&indices);

        const UINT drawSrvIdx = allocDesc(kDrawDescriptors);
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC nSrv{};
            nSrv.Format = DXGI_FORMAT_UNKNOWN;
            nSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            nSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nSrv.Buffer.NumElements = static_cast<UINT>(std::max<std::size_t>(1, resident.size()));
            nSrv.Buffer.StructureByteStride = sizeof(GpuNodeRecord);
            device->CreateShaderResourceView(nodeBuffer.Get(), &nSrv, cpuHandle(drawSrvIdx + 0));

            D3D12_SHADER_RESOURCE_VIEW_DESC mSrv{};
            mSrv.Format = DXGI_FORMAT_R32_TYPELESS;
            mSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            mSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            mSrv.Buffer.NumElements = static_cast<UINT>(megaCapacityBytes / 4ULL);
            mSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            device->CreateShaderResourceView(megaBuffer.Get(), &mSrv, cpuHandle(drawSrvIdx + 1));

            D3D12_SHADER_RESOURCE_VIEW_DESC sSrv{};
            sSrv.Format = DXGI_FORMAT_UNKNOWN;
            sSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sSrv.Buffer.NumElements = styleCount;
            sSrv.Buffer.StructureByteStride = sizeof(GpuQuadStyle);
            device->CreateShaderResourceView(styleBuffer.Get(), &sSrv, cpuHandle(drawSrvIdx + 2));

            auto* meta = atlasBuffer.Get();
            sSrv.Buffer.StructureByteStride = sizeof(UINT) * 2;
            sSrv.Buffer.NumElements = meta ? static_cast<UINT>(meta->GetDesc().Width / sSrv.Buffer.StructureByteStride) : 1u;
            device->CreateShaderResourceView(meta, &sSrv, cpuHandle(drawSrvIdx + 3));
            auto atlasSource = atlasViews->GetCPUDescriptorHandleForHeapStart();
            if (arkeExport) atlasSource.ptr += static_cast<SIZE_T>(kAtlasPageCount) * srvStride;
            device->CopyDescriptorsSimple(kAtlasPageCount, cpuHandle(drawSrvIdx + 4), atlasSource,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const auto jitterHandle = cpuHandle(drawSrvIdx + 4 + kAtlasPageCount);
            if (attachments.arke && attachments.arke->jitter) {
                device->CopyDescriptorsSimple(1, jitterHandle, *attachments.arke->jitter, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC jitterSrv{};
                jitterSrv.Format = DXGI_FORMAT_R32G32_FLOAT;
                jitterSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                jitterSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                jitterSrv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(nullptr, &jitterSrv, jitterHandle);
            }
            const auto occlusionHandle = cpuHandle(drawSrvIdx + 5 + kAtlasPageCount);
            if (arkeOcclusion) {
                device->CopyDescriptorsSimple(1, occlusionHandle, *attachments.arke->occlusion, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC occlusionSrv{};
                occlusionSrv.Format = DXGI_FORMAT_R32_FLOAT;
                occlusionSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                occlusionSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                occlusionSrv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(nullptr, &occlusionSrv, occlusionHandle);
            }
        }

        const bool rightHanded = view.rightHanded.value_or(mode != RenderMode::StandaloneViewer);
        const auto& psos = rightHanded ? channelPsoRh : channelPsoLh;

        list->SetGraphicsRootSignature(drawRoot.Get());
        list->SetGraphicsRootConstantBufferView(2, frameSlot.cbUpload->GetGPUVirtualAddress() + sizeof(CullConstants));
        list->SetGraphicsRootDescriptorTable(3, gpuHandle(drawSrvIdx));
        const auto drawChannel = [&](UINT ch) {
            if (maxChannelDraws[ch] == 0) return;
            list->SetGraphicsRoot32BitConstant(1, ch, 0);
            constexpr UINT ranges[]{0,2,3,4};
            for (UINT bucket = 0; bucket < (ch == 0 ? 4u : 1u); ++bucket) {
                const UINT range = ranges[bucket];
                const UINT counter = range == 0 ? ch : range + 3;
                list->ExecuteIndirect(commandSig.Get(), maxChannelDraws[ch], argBuffers[ch].Get(),
                    UINT64(range) * sizeof(GpuIndirectDrawArgs) * kMaxIndirectPerChannel,
                    drawCountsBuffer.Get(), counter * sizeof(UINT));
            }
        };

        // Water and alpha-tested geometry cannot certify coverage in the next frame.
        // Preserve just opaque depth when a later channel will write the same DSV.
        savedOpaqueCopy = canSaveDepth && !resident.empty() &&
            (maxChannelDraws[1] || maxChannelDraws[2] || ((exportingShaderpack || arkeExport) && maxChannelDraws[3]));
        const auto preserveOpaque = [&] {
            if (!savedOpaqueCopy) return;
            if (!surfaces.opaqueHistory) {
                surfaces.opaqueHistory = makeTexture2D(device,width,height,DXGI_FORMAT_R32_TYPELESS,D3D12_RESOURCE_FLAG_NONE,
                                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = DXGI_FORMAT_R32_FLOAT;
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Texture2D.MipLevels = 1;
                auto handle = surfaces.depthViews->GetCPUDescriptorHandleForHeapStart();
                handle.ptr += (kHiZViews + 2) * srvStride;
                device->CreateShaderResourceView(surfaces.opaqueHistory.Get(), &srv, handle);
            }
            D3D12_RESOURCE_BARRIER barriers[]{
                transition(surfaces.lodDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition(surfaces.opaqueHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
            list->ResourceBarrier(2, barriers);
            list->CopyResource(surfaces.opaqueHistory.Get(),surfaces.lodDepth.Get());
            for (auto& b : barriers) std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
            list->ResourceBarrier(2, barriers);
        };
        reusableDepth = canSaveDepth;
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
        if (arkeExport) {
            const auto& arke = *attachments.arke;
            if (arkeOcclusion) {
                list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
                list->SetPipelineState(getArkeOcclusionPso());
                list->DrawInstanced(3, 1, 0, 0);
            }
            const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 3> opaqueTargets{arke.opaque[0], arke.opaque[1], arke.translucent[1]};
            list->OMSetRenderTargets(3, opaqueTargets.data(), FALSE, &dsv);
            if (!resident.empty()) {
                const bool splitLeaves = !savedOpaqueCopy;
                if (splitLeaves) {
                    list->SetPipelineState(getArkePso(4, rightHanded));
                    drawChannel(1U);
                }
                list->SetPipelineState(getArkePso(0, rightHanded));
                drawChannel(0U);
                if (maxChannelDraws[0] && cullCb.lodParams[3] > 0) {
                    list->SetPipelineState(getArkePso(2, rightHanded));
                    list->ExecuteIndirect(commandSig.Get(), maxChannelDraws[0], argBuffers[0].Get(),
                        sizeof(GpuIndirectDrawArgs) * kMaxIndirectPerChannel, drawCountsBuffer.Get(), 4 * sizeof(UINT));
                }
                preserveOpaque();
                list->SetPipelineState(getArkePso(splitLeaves ? 5 : 1, rightHanded));
                drawChannel(1U);
                list->OMSetRenderTargets(2, arke.translucent.data(), FALSE, &dsv);
                list->SetPipelineState(getArkePso(3, rightHanded));
                drawChannel(3U);
                drawChannel(2U);
            }
        } else if (exportingShaderpack) {
            // v1 overlays the water word on the bed. v2 switches RTVs after cutout and retains both layers.
            list->OMSetRenderTargets(1, &attachments.rtv, FALSE, &dsv);
            if (!resident.empty()) {
                const std::array<std::pair<std::uint32_t, std::size_t>, 4> exportOrder{{
                    {0U, 0U}, // Opaque
                    {1U, 1U}, // Cutout (no backface cull)
                    {3U, 3U}, // Non-water Translucent (nearest surface per ARKE_SHADERPACK.md)
                    {2U, 2U}, // Water (BLUE-only write mask)
                }};
                for (const auto [ch, psoKind] : exportOrder) {
                    if (dualExport && ch == 3)
                        list->OMSetRenderTargets(1, &attachments.shaderpackTranslucentRtv, FALSE, &dsv);
                    // Both transparent channels depth-test against the bed and each other.
                    list->SetPipelineState(getShaderpackPso(dualExport && ch == 2 ? 3 : psoKind, rightHanded));
                    drawChannel(ch);
                    if (ch == 0 && maxChannelDraws[0] && cullCb.lodParams[3] > 0) {
                        list->SetPipelineState(getShaderpackPso(3, rightHanded));
                        list->ExecuteIndirect(commandSig.Get(), maxChannelDraws[0], argBuffers[0].Get(),
                            sizeof(GpuIndirectDrawArgs) * kMaxIndirectPerChannel, drawCountsBuffer.Get(), 4 * sizeof(UINT));
                    }
                    if (ch == 0) preserveOpaque();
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
            if (attachments.restoreBindings) {
                attachments.restoreBindings(list, attachments.restoreContext);
            }
            return;
        }

        if (!resident.empty()) {
            const std::array terrainTargets{rtv0, sunRtv};
            list->OMSetRenderTargets(sunMask ? 2 : 1, terrainTargets.data(), FALSE, &dsv);
            const auto& sunPsos = rightHanded ? sunPsoRh : sunPsoLh;
            for (std::uint32_t ch = 0; ch < 3; ++ch) {
                list->SetPipelineState(sunMask ? sunPsos[ch].Get() : psos[ch].Get());
                drawChannel(ch);
                if (ch == 0) preserveOpaque();
            }
            // Channel 3 (Translucent) -> 2 RTVs (lodColor + translucentDepth) + read-only depth test
            if (hasTranslucent) {
                const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs{rtv0, rtv1};
                list->OMSetRenderTargets(2, rtvs.data(), FALSE, &dsv);
                list->SetPipelineState(psos[3].Get());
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

        // 4. Composite onto Host RTV (supports Classic, Vibrant Visuals Deferred HDR, Arke, StandaloneViewer,
        //    and missing depth fallback when neither sceneDepthSrv nor hostDsv is provided).
        if (options.compositeToHost && attachments.rtvFormat != DXGI_FORMAT_UNKNOWN) {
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

            const bool hwDepth = attachments.hostDsv.has_value() && attachments.hostDsvFormat != DXGI_FORMAT_UNKNOWN;
            const bool hasSrvDepth = !hwDepth && attachments.sceneDepthSrv.has_value() &&
                                     (view.enableDepthCompare || view.clearDepthOnly);
            if (sunMask) {
                const auto barrier = transition(surfaces.sunMask.Get(), surfaces.sunMaskState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(1, &barrier);
                surfaces.sunMaskState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
            const UINT compSrvIdx = allocDesc(8);
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC cSrv{};
                cSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                cSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                cSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                cSrv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(surfaces.lodColor.Get(), &cSrv, cpuHandle(compSrvIdx + 0));

                D3D12_SHADER_RESOURCE_VIEW_DESC dSrv{};
                dSrv.Format = DXGI_FORMAT_R32_FLOAT;
                dSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                dSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                dSrv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(surfaces.lodDepth.Get(), &dSrv, cpuHandle(compSrvIdx + 1));

                if (hasSrvDepth) {
                    device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 2), *attachments.sceneDepthSrv,
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device->CreateShaderResourceView(dummyFloatTex.Get(), &dSrv, cpuHandle(compSrvIdx + 2));
                }

                D3D12_SHADER_RESOURCE_VIEW_DESC rgbaSrv{};
                rgbaSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                rgbaSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                rgbaSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                rgbaSrv.Texture2D.MipLevels = 1;
                if (attachments.hostColorSrv) {
                    device->CopyDescriptorsSimple(1, cpuHandle(compSrvIdx + 3), *attachments.hostColorSrv,
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device->CreateShaderResourceView(dummyRgbaTex.Get(), &rgbaSrv, cpuHandle(compSrvIdx + 3));
                }
                device->CreateShaderResourceView(dummyRgbaTex.Get(), &rgbaSrv, cpuHandle(compSrvIdx + 4));
                device->CreateShaderResourceView(dummyRgbaTex.Get(), &rgbaSrv, cpuHandle(compSrvIdx + 5));
                device->CreateShaderResourceView(hasTranslucent ? surfaces.translucentDepth.Get() : nullptr, &dSrv, cpuHandle(compSrvIdx + 6));
                dSrv.Format = DXGI_FORMAT_R8_UNORM;
                device->CreateShaderResourceView(sunMask ? surfaces.sunMask.Get() : nullptr, &dSrv, cpuHandle(compSrvIdx + 7));
            }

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
            if (rightHanded) comp.depthFlags |= kCompRightHanded;
            if (view.outputSrgbEncode) comp.depthFlags |= kCompOutputSrgbEncode;
            if (view.outputHdr10) comp.depthFlags |= kCompOutputHdr10;
            if (view.useHostSkyFog && attachments.hostColorSrv) comp.depthFlags |= kCompUseHostSkyFog;
            if (view.hostSkySrgb) comp.depthFlags |= kCompHostSkySrgb;
            if (view.scaledSceneDepth) comp.depthFlags |= kCompScaledSceneDepth;
            if (view.shadedFogDistance > 0) comp.depthFlags |= kCompShadedFogBand;
            if (view.flipHostTexturesY) comp.depthFlags |= kCompFlipHostTexturesY;

            auto* compPso = getCompositePso(attachments.rtvFormat,
                                            hwDepth ? attachments.hostDsvFormat : DXGI_FORMAT_UNKNOWN,
                                            std::max(1U, attachments.hostSampleCount), attachments.hostSampleQuality);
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
            const auto bindComposite = [&](std::size_t offset) {
                std::memcpy(frameSlot.cbMapped + offset, &comp, sizeof(comp));
                list->SetGraphicsRootConstantBufferView(0, frameSlot.cbUpload->GetGPUVirtualAddress() + offset);
            };
            bindComposite(kCompositeOffset);
            list->SetGraphicsRootDescriptorTable(1, gpuHandle(compSrvIdx));
            list->DrawInstanced(3, 1, 0, 0);
            // Classic 2x MSAA HW-DSV two-pass composite: fill clear-sky remainder for samples
            // inside [0, 0.97 * classicFogDistance] where Pass 1 applied partial or zero coverage.
            if (hwDepth && view.clearDepthOnly && view.classicFogDistance > 0.0F) {
                comp.depthFlags |= kCompClassicSkyRemainder;
                bindComposite(kCompositeOffset + kCompositeStride);
                list->DrawInstanced(3, 1, 0, 0);
            }
        }

        if (frameSlot.hasTimestamps) {
            list->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 4);
            list->ResolveQueryData(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase,
                                   kTimestampCount, frameSlot.timestampReadback.Get(), 0);
        }
        if (options.compositeToHost && attachments.rtvFormat != DXGI_FORMAT_UNKNOWN && attachments.inspectLodDepth) {
            attachments.inspectLodDepth(list, surfaces.lodDepth.Get(), hasTranslucent ? surfaces.translucentDepth.Get() : nullptr,
                                        attachments.inspectLodDepthContext);
        }
        if (attachments.restoreBindings) {
            attachments.restoreBindings(list, attachments.restoreContext);
        }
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

        while (!uploadRanges.empty() && uploadRanges.front().fence <= completed) {
            uploadTail = uploadRanges.front().end;
            uploadRanges.pop_front();
        }
        if (uploadRanges.empty()) uploadHead = uploadTail = 0;

        // 1. Recycle completed Mega-Buffer spans.
        const auto recycled = std::erase_if(retiredSpans, [&](const RetiredSpan& span) {
            if (span.fence > completed) return false;
            const auto bytes = static_cast<std::uint64_t>(span.countQuads) * kQuadBytes;
            freeList.push_back({span.offsetQuads, span.countQuads});
            megaStats.pendingRecycleBytes -= bytes;
            megaStats.recycledBytesTotal += bytes;
            return true;
        });
        if (recycled) coalesceFreeList();

        // 2. Release deferred staging / resized buffers.
        std::erase_if(deferredResources, [&](const DeferredResource& r) { return r.fence <= completed; });

        // 3. Parse completed frame readbacks (stats, page-miss requests, GPU timestamps).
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
            parsed.submissionFence = slot.fence;
            parsed.worldEpoch = slot.epoch;
            parsed.depthCameraQpc = slot.depthCameraQpc;
            parsed.latestCameraQpc = slot.latestCameraQpc;
            parsed.cameraPosition = slot.cameraPosition;
            parsed.candidateNodes = gpuStats.candidateNodes;
            parsed.frustumCulled = gpuStats.frustumCulled;
            parsed.lodSkipped = gpuStats.lodSkipped;
            parsed.hiZCulled = gpuStats.hiZCulled;
            parsed.drawnNodes = gpuStats.drawnNodes;
            const auto regularLimit = kMaxPageMissRequests - slot.focusedRequestLimit;
            const auto regularCount = std::min(gpuStats.pageMissCount, regularLimit);
            const auto focusedCount = std::min(gpuStats.focusedMissCount, slot.focusedRequestLimit);
            parsed.pageMissCount = regularCount + focusedCount;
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
            }
            if (slot.retainCaptureStats && slot.epoch == worldEpoch) captureStats = parsed;
            if (slot.fence >= latestReadbackFence) {
                latestReadbackFence = slot.fence;
                lastStats = parsed;
            }

            // Only emit page-miss requests matching the current live worldEpoch (drop stale epochs).
            if (slot.epoch == worldEpoch && parsed.pageMissCount > 0) {
                const auto* raw = static_cast<const GpuPageMissRequest*>(slot.requestsMapped);
                const auto consume = [&](std::uint32_t first, std::uint32_t count) {
                    for (std::uint32_t i = first; i < first + count; ++i) {
                        if (raw[i].nodeSlot >= slot.slotKeysSnapshot.size()) continue;
                        float prio{};
                        std::memcpy(&prio, &raw[i].priorityBits, sizeof(float));
                        appendPageMisses(slot.slotKeysSnapshot[raw[i].nodeSlot],
                                        static_cast<std::uint8_t>(raw[i].missingChildMask & 0xFFU), prio,
                                        (raw[i].missingChildMask & 256U) != 0);
                    }
                };
                consume(regularLimit, focusedCount);
                consume(0, regularCount);
            }
        }
    }

    bool releaseWorldResources(std::uint64_t completedFence) noexcept {
        if (completedFence == std::numeric_limits<std::uint64_t>::max() || completedFence < latestSubmission) {
            return false;
        }
        completed = std::max(completed, completedFence);
        resident.clear();
        records.clear();
        reusableDepth = false;
        cachedHierarchyOptions.reset();
        keyToSlot.clear();
        links.clear();
        ++slotGeneration;
        freeNodeSlots.clear();
        retiredSpans.clear();
        deferredResources.clear();
        uploadRanges.clear();
        uploadRing.Reset();
        uploadMapped = nullptr;
        uploadHead = uploadTail = uploadCapacity = 0;
        pendingRequests.clear();
        freeList.clear();
        if (megaCapacityBytes > 0) {
            freeList.push_back({0, static_cast<std::uint32_t>(megaCapacityBytes / kQuadBytes)});
        }
        megaStats.liveUsedBytes = 0;
        megaStats.pendingRecycleBytes = 0;
        megaStats.residentNodes = 0;
        megaStats.residentQuads = 0;
        surfaces = {};
        atlasBuffer.Reset();
        atlasPages = {};
        atlasViews.Reset();
        metaCapacity = 0;
        atlasDirty = bool(pendingAtlas);
        clusterBuffer.Reset();
        clusterCapacity = 0;
        hasPrevFrameDepth = false;
        return true;
    }

    ID3D12Device* device{};
    RenderMode mode{RenderMode::StandaloneViewer};
    UINT srvStride{}, rtvStride{};
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap, dsvHeap;

    ComPtr<ID3D12RootSignature> hiZRoot, selectRoot, drawRoot, compositeRoot;
    ComPtr<ID3D12CommandSignature> commandSig;
    ComPtr<ID3D12PipelineState> hiZCopyPso, hiZReducePso, selectPso;
    std::array<ComPtr<ID3D12PipelineState>, kChannelCount> channelPsoLh, channelPsoRh;
    std::array<ComPtr<ID3D12PipelineState>, 8> shaderpackPsos; // [opaque/cutout/legacy water/edge or alpha][lh/rh]
    std::array<ComPtr<ID3D12PipelineState>, 12> arkePsos;
    ComPtr<ID3D12PipelineState> arkeOcclusionPso;
    std::map<CompositePsoKey, ComPtr<ID3D12PipelineState>> compositePsos;

    ComPtr<ID3D12Resource> dummyFloatTex, dummyRgbaTex, zeroStatsUpload;
    bool dummiesInitialized{};
    ComPtr<ID3D12Resource> megaBuffer;
    D3D12_RESOURCE_STATES megaBufferState{D3D12_RESOURCE_STATE_COMMON};
    std::uint64_t megaCapacityBytes{};
    std::vector<FreeSpan> freeList;
    std::vector<RetiredSpan> retiredSpans;
    std::vector<DeferredResource> deferredResources;
    MegaBufferStats megaStats{};

    ComPtr<ID3D12Resource> nodeBuffer, styleBuffer, atlasBuffer;
    std::uint64_t nodeBufferCapacity{}, styleBufferCapacity{};
    std::shared_ptr<const std::vector<GpuQuadStyle>> styleCpu;
    UINT styleCount{1};
    bool styleDirty{};
    std::shared_ptr<const lod::FaceTextureAtlas> pendingAtlas;
    bool atlasDirty{};
    ComPtr<ID3D12DescriptorHeap> atlasViews;
    std::array<ComPtr<ID3D12Resource>, kAtlasPageCount> atlasPages;
    std::uint64_t metaCapacity{};
    ComPtr<ID3D12Resource> indexBuffer;
    UINT indexCapacity{}, requiredQuads{1};

    std::array<ComPtr<ID3D12Resource>, kChannelCount> argBuffers;
    std::array<D3D12_RESOURCE_STATES, kChannelCount> argStates{};
    ComPtr<ID3D12Resource> drawCountsBuffer, pageRequestsBuffer, cullStatsBuffer;
    D3D12_RESOURCE_STATES drawCountsState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES pageRequestsState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES cullStatsState{D3D12_RESOURCE_STATE_COMMON};

    std::vector<ResidentNode> resident;
    std::vector<GpuNodeRecord> records;
    ComPtr<ID3D12Resource> clusterBuffer;
    std::uint64_t clusterCapacity{};
    UINT clusterRangeCount{};
    std::array<UINT, kChannelCount> maxChannelDraws{};
    std::optional<std::pair<bool, bool>> cachedHierarchyOptions;
    std::optional<RecordInputs> lastRecordInputs;
    std::unordered_map<NodeKey, std::uint32_t, NodeKeyHash> keyToSlot;
    std::unordered_map<NodeKey, SpatialLink, NodeKeyHash> links;
    std::uint64_t slotGeneration{1};
    std::vector<std::uint32_t> freeNodeSlots;

    std::array<ComPtr<ID3D12PipelineState>, 3> sunPsoLh, sunPsoRh;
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
    std::optional<GpuFrameStats> captureStats;
    std::vector<PageMissRequest> pendingRequests;
    bool traceCut{};
    std::vector<V2GpuRenderer::CutEntry> tracedCut;

    std::optional<std::uint64_t> simulatedBudgetBytes;
    ComPtr<IDXGIAdapter3> budgetAdapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO memorySample{};
    std::chrono::steady_clock::time_point nextBudgetQuery{};
    BudgetFeedback budgetInfo{};
    VramBudgetMode budgetMode{VramBudgetMode::Auto};

    bool hasPrevFrameDepth{};
    std::array<double, 3> prevCameraPos{};
    Matrix4 prevView{};
    Matrix4 prevLodViewProj{}, prevProjection{};
    std::optional<std::uint64_t> prevPresent;
    RenderMode prevMode{};
    HistoryCut previousCut{};
    std::uint64_t prevGeneration{}, prevPackIdentity{};
    bool reusableDepth{}, savedOpaqueCopy{};
};

V2GpuRenderer::V2GpuRenderer(ID3D12Device* device, RenderMode mode, std::uint64_t initialPoolBytes)
    : impl_(std::make_unique<Impl>(device, mode, initialPoolBytes)) {}

V2GpuRenderer::~V2GpuRenderer() = default;

void V2GpuRenderer::setWorldEpoch(std::int64_t epoch) {
    if (impl_->worldEpoch != epoch) {
        impl_->worldEpoch = epoch;
        impl_->timingIdentity = 0;
        impl_->previousExportRadius = 0;
        impl_->pendingRequests.clear();
        impl_->hasPrevFrameDepth = false;
        impl_->reusableDepth = false;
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
    impl_->styleDirty = true;
}

void V2GpuRenderer::setTextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas) {
    impl_->reusableDepth = false;
    impl_->pendingAtlas = std::move(atlas);
    impl_->atlasDirty = (impl_->pendingAtlas != nullptr);
}

void V2GpuRenderer::setSimulatedBudgetBytes(std::optional<std::uint64_t> bytes) {
    impl_->simulatedBudgetBytes = bytes;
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

bool V2GpuRenderer::releaseWorldResources(std::uint64_t completedFence) noexcept {
    return impl_->releaseWorldResources(completedFence);
}

MegaBufferStats V2GpuRenderer::megaBufferStats() const noexcept { return impl_->megaStats; }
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
