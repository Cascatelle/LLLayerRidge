#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "rd_bridge/live/splice_planner.hpp"

#include <DirectXMath.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace horizon::lod;
using namespace horizon::render;
using namespace horizon::rd::live;

void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

void check(HRESULT hr, const char* op) {
    if (FAILED(hr)) throw std::runtime_error(std::format("{} failed (0x{:08X})", op, static_cast<UINT>(hr)));
}

Matrix4 storeMatrix(const XMMATRIX& m) {
    XMFLOAT4X4 f;
    XMStoreFloat4x4(&f, m);
    Matrix4 out{};
    std::memcpy(out.data(), f.m, sizeof(out));
    return out;
}

Matrix4 makeRhReverseZ(const Matrix4& sceneProj, float n, float f) {
    Matrix4 out{};
    out[0] = sceneProj[0];
    out[5] = sceneProj[5];
    out[10] = n / (f - n);
    out[11] = -1.0F;
    out[14] = (f * n) / (f - n);
    return out;
}

Attachment fakeAtt(std::uintptr_t ptr, std::uint64_t id, DXGI_FORMAT fmt, DXGI_FORMAT viewFmt,
                   UINT w, UINT h, UINT samples = 1, AttachmentName name = AttachmentName::Other,
                   const void* swap = nullptr, std::optional<UINT> swapIdx = std::nullopt) {
    Attachment a;
    a.resource = reinterpret_cast<ID3D12Resource*>(ptr);
    a.identity = id;
    a.format = fmt;
    a.viewFormat = viewFmt;
    a.width = w;
    a.height = h;
    a.samples = samples;
    a.shaderReadable = true;
    a.name = name;
    a.swapChain = swap;
    a.swapChainIndex = swapIdx;
    return a;
}

void testSplicePlannerAllModes() {
    constexpr UINT W = 2560, H = 1382;
    const void* swap = reinterpret_cast<const void*>(0x1000);
    const auto sc0 = fakeAtt(0x2000, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, AttachmentName::Other, swap, 0);

    std::array<CommandListSummary, 3> arkeFrame;
    // 1. Arke + Photon 1.4 topology (CL[6] Arke Iris -> CL[7..9] Bedrock HUD)
    {
        const auto depth0 = fakeAtt(0x3000, 2, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, W, H, 1, AttachmentName::Depthtex0);
        const auto arkeFinal = fakeAtt(0x3010, 3, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, AttachmentName::ArkeFinal);
        CommandListSummary clPrep{}, clArke{}, clHud{};
        clPrep.endStates[sc0.identity] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        PassSummary pTerrain{};
        pTerrain.depth = depth0; pTerrain.hasDepthBinding = true; pTerrain.draws = 62;
        PassSummary pFinal{};
        pFinal.colors[0] = arkeFinal; pFinal.colorCount = 1; pFinal.draws = 1;
        PassSummary pBlit{};
        pBlit.colors[0] = sc0; pBlit.colorCount = 1; pBlit.draws = 1;
        clArke.passes = {pTerrain, pFinal, pBlit};
        clArke.endStates[depth0.identity] = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        clArke.endStates[arkeFinal.identity] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        PassSummary pHud{};
        pHud.colors[0] = sc0; pHud.colorCount = 1; pHud.draws = 1;
        clHud.passes = {pHud};
        arkeFrame = {clPrep, clArke, clHud};
        std::array<const CommandListSummary*, 3> lists{&clPrep, &clArke, &clHud};
        const auto plan = planSplice({lists, swap, 0}, W, H);
        require(plan.has_value(), "Arke splice plan must match");
        require(plan->mode == RenderMode::ArkeL1Composite, "Mode must be ArkeL1Composite");
        require(plan->insertBeforeIndex == 2, "Arke splice must insert immediately after Arke CL and before HUD CL");
        require(plan->colorTarget.identity == sc0.identity && plan->depthTarget.identity == depth0.identity, "Arke targets match");
        require(plan->optionalHostColor.has_value() && plan->optionalHostColor->identity == arkeFinal.identity, "Arke final color SRV detected");
        require(plan->outputSrgbEncode && !plan->useHardwareDepthTest, "Arke uses SRV depth compare and sRGB encode");
    }

    // 2. Vanilla Vibrant Visuals / Deferred topology (GBuffer -> HDR + depth -> HDR sky DSV=none -> Clouds)
    {
        const auto gb0 = fakeAtt(0x4000, 10, DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT, W, H);
        const auto gb1 = fakeAtt(0x4010, 11, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W, H);
        const auto hdr = fakeAtt(0x4020, 12, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, W, H);
        const auto dsv = fakeAtt(0x4030, 13, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, W, H);
        CommandListSummary clGb{}, clLit{}, clSky{}, clClouds{};
        PassSummary pGb{};
        pGb.colors[0] = gb0; pGb.colors[1] = gb1; pGb.colorCount = 2; pGb.depth = dsv; pGb.hasDepthBinding = true; pGb.draws = 300;
        clGb.passes = {pGb};
        clGb.endStates[dsv.identity] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        PassSummary pLit{};
        pLit.colors[0] = hdr; pLit.colorCount = 1; pLit.depth = dsv; pLit.hasDepthBinding = true; pLit.draws = 1;
        clLit.passes = {pLit};
        clLit.endStates[hdr.identity] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        PassSummary pSky{};
        pSky.colors[0] = hdr; pSky.colorCount = 1; pSky.hasDepthBinding = false; pSky.draws = 1;
        clSky.passes = {pSky};
        PassSummary pCloud{};
        pCloud.colors[0] = hdr; pCloud.colorCount = 1; pCloud.depth = dsv; pCloud.hasDepthBinding = true; pCloud.draws = 1;
        clClouds.passes = {pCloud};
        std::array<const CommandListSummary*, 4> lists{&clGb, &clLit, &clSky, &clClouds};
        const auto plan = planSplice({lists, swap, 0}, W, H);
        require(plan.has_value(), "Deferred splice plan must match");
        require(plan->mode == RenderMode::VanillaDeferredHdr, "Mode must be VanillaDeferredHdr");
        require(plan->insertBeforeIndex == 3, "Deferred splice must insert right after Sky and before Clouds");
        require(plan->colorTarget.identity == hdr.identity && plan->depthTarget.identity == dsv.identity, "Deferred targets match");
        require(!plan->outputSrgbEncode && !plan->useHardwareDepthTest, "Deferred outputs linear HDR with SRV depth");
    }

    // 3. Vanilla Classic MSAA 2x topology (terrain draws -> mid-frame ClearDepth(1.0) before Hand/UI)
    {
        const auto msColor = fakeAtt(0x5000, 20, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 2);
        const auto msDepth = fakeAtt(0x5010, 21, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, W, H, 2);
        CommandListSummary clTerrain{}, clClear{}, clHand{};
        PassSummary pTer{};
        pTer.colors[0] = msColor; pTer.colorCount = 1; pTer.depth = msDepth; pTer.hasDepthBinding = true; pTer.draws = 120;
        clTerrain.passes = {pTer};
        PassSummary pClr{};
        pClr.depth = msDepth; pClr.hasDepthBinding = true; pClr.clearDepth = 1.0F;
        clClear.passes = {pClr};
        PassSummary pHand{};
        pHand.colors[0] = msColor; pHand.colorCount = 1; pHand.depth = msDepth; pHand.hasDepthBinding = true; pHand.draws = 1;
        clHand.passes = {pHand};
        std::array<const CommandListSummary*, 3> lists{&clTerrain, &clClear, &clHand};
        const auto plan = planSplice({lists, swap, 0}, W, H);
        require(plan.has_value(), "Classic MSAA splice plan must match");
        require(plan->mode == RenderMode::VanillaClassicDx12, "Mode must be VanillaClassicDx12");
        require(plan->insertBeforeIndex == 1, "Classic splice must insert immediately before mid-frame depth clear");
        require(plan->useHardwareDepthTest && plan->outputSrgbEncode, "Classic MSAA must select HW depth test + sRGB encode");
    }
    const std::array<const CommandListSummary*,3> resumed{&arkeFrame[0],&arkeFrame[1],&arkeFrame[2]};
    const auto plan = planSplice({resumed,swap,0},W,H);
    require(plan && plan->mode == RenderMode::ArkeL1Composite && plan->optionalHostColor,
        "Re-enabled Arke did not reacquire host sky and scene depth");
    std::cout << "PASS splice_planner (Arke ON -> VanillaDeferredHdr -> VanillaClassicMSAA -> Arke ON)\n";
}

struct GpuHarness {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    std::uint64_t nextFence{};

    GpuHarness() {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIAdapter1> ad;
            if (factory->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            ComPtr<ID3D12Device> cand;
            if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&cand)))) {
                D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_0};
                if (SUCCEEDED(cand->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                    sm.HighestShaderModel >= D3D_SHADER_MODEL_6_0) {
                    device = cand;
                    break;
                }
            }
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp;
            check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
            check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "WARP device");
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
        check(list->Close(), "Close");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "CreateEventW");
    }
    ~GpuHarness() { if (event) CloseHandle(event); }

    std::uint64_t runAndWait() {
        check(list->Close(), "Close");
        ID3D12CommandList* l[]{list.Get()};
        queue->ExecuteCommandLists(1, l);
        const auto v = ++nextFence;
        check(queue->Signal(fence.Get(), v), "Signal");
        if (fence->GetCompletedValue() < v) {
            check(fence->SetEventOnCompletion(v, event), "SetEventOnCompletion");
            require(WaitForSingleObject(event, 15000) == WAIT_OBJECT_0, "Fence timeout");
        }
        check(device->GetDeviceRemovedReason(), "DeviceRemovedReason");
        return v;
    }

    void checkDebugClean() const {
        ComPtr<ID3D12InfoQueue> iq;
        if (FAILED(device.As(&iq))) return;
        const auto n = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
        bool bad = false;
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T sz{};
            iq->GetMessage(i, nullptr, &sz);
            std::vector<std::byte> buf(sz);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &sz);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING &&
                m->ID != D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE) {
                std::cerr << "D3D12 Debug: " << m->pDescription << '\n';
                bad = true;
            }
        }
        require(!bad, "D3D12 Debug Layer reported warnings or errors");
    }
};

TileMesh makeMonolithTile(const TileKey& key, int x0, int x1, int y0, int y1, int z0, int z1, const ColorLut& colors) {
    LodTile tile;
    tile.key = key;
    tile.materialPalette.push_back("minecraft:sand");
    for (int z = 0; z < static_cast<int>(kTileCols); ++z) {
        for (int x = 0; x < static_cast<int>(kTileCols); ++x) {
            tile.columnSpanOffset[static_cast<std::size_t>(z) * kTileCols + x] = static_cast<std::uint32_t>(tile.spans.size());
            if (x >= x0 && x < x1 && z >= z0 && z < z1) {
                tile.spans.push_back({static_cast<std::int16_t>(y0), static_cast<std::int16_t>(y1),
                                      1, 0, 15, 0, static_cast<std::uint8_t>(SpanFlags::Opaque)});
            }
        }
    }
    tile.columnSpanOffset[kTileColumnCount] = static_cast<std::uint32_t>(tile.spans.size());
    return buildTileMesh(tile, colors);
}

ComPtr<ID3D12Resource> makeTex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT ms,
                               D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clr) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, {ms, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> res;
    check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, clr, IID_PPV_ARGS(&res)), "CreateTexture");
    return res;
}

std::vector<std::uint8_t> readbackRgba(GpuHarness& gpu, ID3D12Resource* tex, UINT w, UINT h, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC desc = tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 bytes{};
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rb;
    check(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "CreateReadback");
    check(gpu.alloc->Reset(), "Reset");
    check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset");
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    gpu.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
    D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    gpu.runAndWait();
    void* ptr{};
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    check(rb->Map(0, &range, &ptr), "Map");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * w * 4,
                    static_cast<const std::uint8_t*>(ptr) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    w * 4);
    }
    D3D12_RANGE none{0, 0};
    rb->Unmap(0, &none);
    return out;
}

void testGpuRhWindingAndOcclusion() {
    GpuHarness gpu;
    constexpr UINT W = 128, H = 128;
    const ColorLut colors;

    // Camera at (0, 64, 0) looking straight along -Z (RH identity view!)
    // Put a huge monolith tile spanning X=[-32, 32], Y=[0, 128], Z=[-224, -192] (LOD2: 128m tile, or LOD1: 64m tile)
    // With LOD1 (tileBlockSize=64): tileX=-1 -> X=[-64..0], tileX=0 -> X=[0..64], tileZ=-4 -> Z=[-256..-192]
    const TileKey kLeft{1, 0, 1, -1, -4};
    const TileKey kRight{1, 0, 1, 0, -4};
    const auto meshLeft = makeMonolithTile(kLeft, 0, 32, 0, 128, 8, 24, colors);
    const auto meshRight = makeMonolithTile(kRight, 0, 32, 0, 128, 8, 24, colors);

    // Bedrock-style RH Standard-Z [0, 1] projection (near=0.05, far=2512.0, fov~66 deg, aspect=1.0)
    const auto sceneProjMat = XMMatrixPerspectiveFovRH(XMConvertToRadians(66.0F), 1.0F, 0.05F, 2512.0F);
    FrameViewContext view{};
    view.view = storeMatrix(XMMatrixIdentity());
    view.proj = storeMatrix(sceneProjMat);
    view.invProj = storeMatrix(XMMatrixInverse(nullptr, sceneProjMat));
    view.lodProjReverseZ = makeRhReverseZ(view.proj, 1.0F, 8192.0F);
    view.cameraPosDouble = {0.0, 64.0, 0.0};
    view.viewport = {0.0F, 0.0F, static_cast<float>(W), static_cast<float>(H), 0.0F, 1.0F};
    view.fogColor = {0.1F, 0.2F, 0.4F};
    view.fogStart = 500.0F;
    view.fogEnd = 2000.0F;
    view.sceneDepthClearValue = 1.0F;
    view.sceneDepthIsReverseZ = false;
    view.enableDepthCompare = true;
    view.depthEpsilon = 1.25F;
    view.rightHanded = true;
    view.outputSrgbEncode = true;

    // --- Test A: SRV Standard-Z occlusion (ArkeL1Composite) ---
    {
        LodRendererD3D12 renderer(gpu.device.Get(), RenderMode::ArkeL1Composite);
        D3D12_CLEAR_VALUE clrColor{};
        clrColor.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        clrColor.Color[0] = 0.05F; clrColor.Color[1] = 0.10F; clrColor.Color[2] = 0.20F; clrColor.Color[3] = 1.0F;
        D3D12_CLEAR_VALUE clrDepth{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
        clrDepth.DepthStencil = {1.0F, 0};
        auto colorTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clrColor);
        auto depthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrDepth);

        D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC srvHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> rtvH, dsvH, srvH;
        check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "rtvH");
        check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "dsvH");
        check(gpu.device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvH)), "srvH");
        gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{}; dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        gpu.device->CreateDepthStencilView(depthTex.Get(), &dsvd, dsvH->GetCPUDescriptorHandleForHeapStart());
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{}; srvd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
        gpu.device->CreateShaderResourceView(depthTex.Get(), &srvd, srvH->GetCPUDescriptorHandleForHeapStart());

        check(gpu.alloc->Reset(), "Reset");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset");
        const auto fenceVal = gpu.nextFence + 1;
        renderer.uploadTile(gpu.list.Get(), kLeft, meshLeft, fenceVal);
        renderer.uploadTile(gpu.list.Get(), kRight, meshRight, fenceVal);
        // Clear entire color to dark blue; clear entire depth to 1.0, then clear left half to near depth 0.5 (occluder!)
        gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrColor.Color, 0, nullptr);
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
        const D3D12_RECT leftHalf{0, 0, static_cast<LONG>(W / 2), static_cast<LONG>(H)};
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.5F, 0, 1, &leftHalf);
        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition = {depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        gpu.list->ResourceBarrier(1, &toSrv);

        HostFrameAttachments att{};
        att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        att.sceneDepthSrv = srvH->GetCPUDescriptorHandleForHeapStart();
        att.submissionFence = fenceVal;
        renderer.recordLodPass(gpu.list.Get(), view, att);
        gpu.runAndWait();
        renderer.collectCompleted(fenceVal);

        const auto pixels = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const auto at = [&](UINT x, UINT y) { return std::array{pixels[(y * W + x) * 4], pixels[(y * W + x) * 4 + 1], pixels[(y * W + x) * 4 + 2]}; };
        const auto leftPx = at(3 * W / 8, H / 2);
        const auto rightPx = at(5 * W / 8, H / 2);
        std::cout << "  SRV sample left=(" << (int)leftPx[0] << "," << (int)leftPx[1] << "," << (int)leftPx[2]
                  << ") right=(" << (int)rightPx[0] << "," << (int)rightPx[1] << "," << (int)rightPx[2] << ")\n";
        require(leftPx[0] < 30 && leftPx[2] > leftPx[0], "SRV test: left half (depth=0.5) must be 100% occluded");
        require(rightPx[0] > 120 && rightPx[1] > 90, "SRV test: right half (sky=1.0) must show RH gold LOD monolith");
        std::cout << "PASS GPU RH winding + SRV Standard-Z occlusion (left=" << (int)leftPx[0] << "," << (int)leftPx[1] << "," << (int)leftPx[2]
                  << " right=" << (int)rightPx[0] << "," << (int)rightPx[1] << "," << (int)rightPx[2] << ")\n";

        check(gpu.alloc->Reset(), "Reset");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset");
        D3D12_RESOURCE_BARRIER toRender{};
        toRender.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRender.Transition = {colorTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
        gpu.list->ResourceBarrier(1, &toRender);
        gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
        auto night = view;
        night.sunDirection = {0, -1, 0};
        night.skyLightScale = 0.12F;
        night.ambientLight = 0.09F;
        att.submissionFence = gpu.nextFence + 1;
        renderer.recordLodPass(gpu.list.Get(), night, att);
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        const auto nightPixels = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const auto nightRed = nightPixels[((H / 2) * W + 5 * W / 8) * 4];
        require(nightRed > 30 && nightRed + 30 < rightPx[0], "Night lighting did not dim the visible terrain");
        std::cout << "PASS GPU dynamic sky light (red day=" << static_cast<int>(rightPx[0])
                  << " night=" << static_cast<int>(nightRed) << ")\n";
    }

    // --- Test B: Hardware-DSV 2x MSAA SV_Depth occlusion (VanillaClassicDx12 ms=2) ---
    {
        LodRendererD3D12 renderer(gpu.device.Get(), RenderMode::VanillaClassicDx12);
        D3D12_CLEAR_VALUE clrColor{};
        clrColor.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        clrColor.Color[0] = 0.05F; clrColor.Color[1] = 0.10F; clrColor.Color[2] = 0.20F; clrColor.Color[3] = 1.0F;
        D3D12_CLEAR_VALUE clrDepth{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
        clrDepth.DepthStencil = {1.0F, 0};
        auto msColor = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 2, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clrColor);
        auto msDepth = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_D24_UNORM_S8_UINT, 2, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrDepth);
        auto resolved = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> rtvH, dsvH;
        check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "ms rtvH");
        check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "ms dsvH");
        D3D12_RENDER_TARGET_VIEW_DESC rtvd{}; rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        gpu.device->CreateRenderTargetView(msColor.Get(), &rtvd, rtvH->GetCPUDescriptorHandleForHeapStart());
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{}; dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        gpu.device->CreateDepthStencilView(msDepth.Get(), &dsvd, dsvH->GetCPUDescriptorHandleForHeapStart());

        check(gpu.alloc->Reset(), "Reset");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset");
        const auto fenceVal = gpu.nextFence + 1;
        renderer.uploadTile(gpu.list.Get(), kLeft, meshLeft, fenceVal);
        renderer.uploadTile(gpu.list.Get(), kRight, meshRight, fenceVal);
        gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrColor.Color, 0, nullptr);
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
        const D3D12_RECT leftHalf{0, 0, static_cast<LONG>(W / 2), static_cast<LONG>(H)};
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.5F, 0, 1, &leftHalf);

        HostFrameAttachments att{};
        att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        att.hostDsv = dsvH->GetCPUDescriptorHandleForHeapStart();
        att.hostDsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        att.hostSampleCount = 2;
        att.submissionFence = fenceVal;
        renderer.recordLodPass(gpu.list.Get(), view, att);

        D3D12_RESOURCE_BARRIER toRes{};
        toRes.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRes.Transition = {msColor.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
        gpu.list->ResourceBarrier(1, &toRes);
        gpu.list->ResolveSubresource(resolved.Get(), 0, msColor.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
        gpu.runAndWait();
        renderer.collectCompleted(fenceVal);

        const auto pixels = readbackRgba(gpu, resolved.Get(), W, H, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        const auto at = [&](UINT x, UINT y) { return std::array{pixels[(y * W + x) * 4], pixels[(y * W + x) * 4 + 1], pixels[(y * W + x) * 4 + 2]}; };
        const auto leftPx = at(3 * W / 8, H / 2);
        const auto rightPx = at(5 * W / 8, H / 2);
        require(leftPx[0] < 30 && leftPx[2] > leftPx[0], "MSAA HW-depth test: left half (depth=0.5) must be 100% occluded");
        require(rightPx[0] > 120 && rightPx[1] > 90, "MSAA HW-depth test: right half (sky=1.0) must show RH gold LOD monolith");
        std::cout << "PASS GPU 2x MSAA HW-DSV SV_Depth occlusion (left=" << (int)leftPx[0] << "," << (int)leftPx[1] << "," << (int)leftPx[2]
                  << " right=" << (int)rightPx[0] << "," << (int)rightPx[1] << "," << (int)rightPx[2] << ")\n";
    }
    gpu.checkDebugClean();
    std::cout << "PASS D3D12 Debug Layer clean (0 warnings/errors)\n";
}

} // namespace

int main() {
    try {
        testSplicePlannerAllModes();
        testGpuRhWindingAndOcclusion();
        std::cout << "rd_bridge_live_tests: all suites passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
