#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"
#include "rd_bridge/live/splice_planner.hpp"
#include "rd_bridge/live/metadata_budget.hpp"
#include "rd_bridge/probe/hook_activity.hpp"
#include <thread>
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/live/v2_transfer_queue.hpp"

#include <DirectXMath.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <optional>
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

        auto input = fakeAtt(0x3020, 4, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                             W, H, 1, AttachmentName::Colortex15Main);
        clArke.shaderpackInput = input;
        auto planned = [&] { return planSplice({lists, swap, 0}, W, H); };
        const auto producer = planned();
        require(producer && producer->mode == RenderMode::ArkeShaderpack && producer->insertBeforeIndex == 1 &&
            producer->colorTarget.identity == input.identity && !producer->optionalHostColor,
            "Pack terrain must be prepared before the consuming Arke command list");
        clArke.shaderpackInput->width /= 2;
        require(planned()->mode == RenderMode::ArkeL1Composite, "Reject scaled pack input");
        clArke.shaderpackInput = input;
        clArke.shaderpackInput->viewFormat = DXGI_FORMAT_R32_FLOAT;
        require(planned()->mode == RenderMode::ArkeL1Composite, "Reject incompatible pack input");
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
        const auto scaled = planSplice({lists,swap,0},W*4/3,H*4/3);
        require(scaled && scaled->colorTarget.width == W && scaled->depthTarget.height == H,
            "Upscaled deferred rendering must use the internal scene extent");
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
        for (const auto format : {DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                  DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,DXGI_FORMAT_R10G10B10A2_UNORM,
                                  DXGI_FORMAT_R16G16B16A16_FLOAT}) {
            auto& target = clTerrain.passes.front().colors[0];
            target.format = target.viewFormat = format;
            const auto wide = planSplice({lists,swap,0},W,H);
            require(wide && wide->colorTarget.viewFormat == format, "Wide-color Classic target was dropped");
            require(wide->outputSrgbEncode == (format==DXGI_FORMAT_B8G8R8A8_UNORM || format==DXGI_FORMAT_R10G10B10A2_UNORM),
                "Wrong shader encode for host render-target format");
        }
        clTerrain.passes.front().colors[0] = msColor;
        clTerrain.passes.front().draws = 1;
        require(!planSplice({lists,swap,0},W,H), "One unbracketed draw cannot identify the world pass");
        const std::array<const CommandListSummary*,4> airborne{&clClear,&clTerrain,&clClear,&clHand};
        const auto sky = planSplice({airborne,swap,0},W,H);
        require(sky && sky->insertBeforeIndex == 2, "Sparse high-altitude scene lost the LOD pass");
        for (auto* list : {&clTerrain,&clClear,&clHand}) {
            auto& pass = list->passes.front();
            pass.colors[0].samples = 1;
            pass.depth.samples = 1;
            pass.depth.format = DXGI_FORMAT_R24G8_TYPELESS;
            pass.depth.shaderReadable = false;
        }
        const auto dsvOnly = planSplice({airborne,swap,0},W,H);
        require(dsvOnly && dsvOnly->useHardwareDepthTest, "Classic 1x depth without SRV requires a DSV");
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

    explicit GpuHarness(UINT& nextAdapter) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        while (nextAdapter != UINT_MAX) {
            ComPtr<IDXGIAdapter1> ad;
            const auto hr = factory->EnumAdapters1(nextAdapter++, &ad);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "EnumAdapters1");
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            ComPtr<ID3D12Device> cand;
            if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&cand)))) {
                D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_0};
                if (SUCCEEDED(cand->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                    sm.HighestShaderModel >= D3D_SHADER_MODEL_6_0) {
                    char adapterName[256]{};
                    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, adapterName, sizeof(adapterName), nullptr, nullptr);
                    std::cout << "Testing adapter: " << adapterName << '\n';
                    device = cand;
                    break;
                }
            }
        }
        if (!device) {
            nextAdapter = UINT_MAX;
            std::cout << "Testing adapter: WARP\n";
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

    // Draw the near half of the synthetic scene. A second rectangle clear with a
    // different depth would itself violate the resource's optimized clear value.
    auto drawOccluder(D3D12_CPU_DESCRIPTOR_HANDLE dsv, UINT w, UINT h, UINT samples,
                      std::optional<float> recessedDepth = {}) {
        constexpr char shader[] = R"(float4 main(uint i : SV_VertexID) : SV_Position {
            float2 uv = float2((i << 1) & 2, i & 2);
            return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
        })";
        ComPtr<ID3DBlob> vs, serialized;
        check(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr),
            "Compile test occluder");
        D3D12_ROOT_SIGNATURE_DESC signature{};
        check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr), "Serialize occluder root");
        ComPtr<ID3D12RootSignature> root;
        check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(&root)), "Create occluder root");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc.Count = samples;
        ComPtr<ID3D12PipelineState> pso;
        check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "Create occluder pipeline");
        const D3D12_RECT leftHalf{0, 0, static_cast<LONG>(w / 2), static_cast<LONG>(h)};
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        list->SetGraphicsRootSignature(root.Get());
        list->SetPipelineState(pso.Get());
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &leftHalf);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        if (recessedDepth) {
            auto recess = leftHalf;
            recess.top = static_cast<LONG>(h * 3 / 5);
            auto farViewport = viewport;
            farViewport.MinDepth = farViewport.MaxDepth = *recessedDepth;
            list->RSSetViewports(1, &farViewport);
            list->RSSetScissorRects(1, &recess);
            list->DrawInstanced(3, 1, 0, 0);
        }
        return std::pair{root, pso}; // Retain until the command list finishes.
    }

    void checkDebugClean() const {
        ComPtr<ID3D12InfoQueue> iq;
        check(device.As(&iq), "D3D12 debug info queue required for acceptance");
        const auto n = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
        bool bad = false;
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T sz{};
            iq->GetMessage(i, nullptr, &sz);
            std::vector<std::byte> buf(sz);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &sz);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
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

std::vector<std::uint8_t> readbackRgba(GpuHarness& gpu, ID3D12Resource* tex, UINT w, UINT h, D3D12_RESOURCE_STATES state, UINT bytesPerPixel=4) {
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
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &b);
    gpu.runAndWait();
    void* ptr{};
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    check(rb->Map(0, &range, &ptr), "Map");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * bytesPerPixel);
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * w * bytesPerPixel,
                    static_cast<const std::uint8_t*>(ptr) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    w * bytesPerPixel);
    }
    D3D12_RANGE none{0, 0};
    rb->Unmap(0, &none);
    return out;
}

void testGpuRhWindingAndOcclusion(UINT& nextAdapter) {
    GpuHarness gpu(nextAdapter);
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

    {
        for (int shift : {-100000, 0, 100000}) {
            LodRendererD3D12 renderer(gpu.device.Get());
            auto camera = view;
            camera.cameraPosDouble = {double(shift),64.0,double(shift)};
            camera.lodProjReverseZ = makeRhReverseZ(view.proj, 49, 400);
            const auto fence = gpu.nextFence+1;
            HostFrameAttachments offscreen{};
            offscreen.submissionFence = fence;
            check(gpu.alloc->Reset(),"reset cull allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"reset cull list");
            const auto base = static_cast<int>(std::floor(shift / 32.0));
            struct Case { int x,z,y; bool visible; };
            unsigned expected{};
            for (const auto item : {Case{0,-5,60,true},Case{0,4,60,false},Case{10,-3,60,false},
                 Case{0,-1,60,false},Case{0,-2,60,true},Case{0,-18,60,false},Case{0,-6,560,false}}) {
                const TileKey key{1,0,0,base+item.x,base+item.z};
                renderer.uploadTile(gpu.list.Get(),key,makeMonolithTile(key,0,32,item.y,item.y+8,0,32,colors),fence);
                renderer.recordLodPass(gpu.list.Get(),camera,offscreen);
                expected += item.visible;
                require(renderer.lastVisibleTileCount()==expected,"Reverse-Z frustum classification failed");
            }
            gpu.runAndWait();
            renderer.collectCompleted(fence);
        }
        std::cout << "PASS Reverse-Z front/back/side/near/far/height, camera +/-100000\n";
    }
    {
        LodRendererD3D12 renderer(gpu.device.Get());
        D3D12_CLEAR_VALUE clear{DXGI_FORMAT_R8G8B8A8_UNORM, {}};
        auto target = makeTex(gpu.device.Get(),W,H,clear.Format,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_RENDER_TARGET,&clear);
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
        ComPtr<ID3D12DescriptorHeap> heap;
        check(gpu.device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)),"region test RTV");
        HostFrameAttachments attachments{};
        attachments.rtv = heap->GetCPUDescriptorHandleForHeapStart();
        attachments.rtvFormat = clear.Format;
        gpu.device->CreateRenderTargetView(target.Get(),nullptr,attachments.rtv);
        auto camera=view;
        camera.enableDepthCompare=false;
        check(gpu.alloc->Reset(),"region upload allocator");
        check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"region upload list");
        for (int z=-18;z<=-3;++z) for (int x=-4;x<=3;++x) {
            const TileKey key{1,0,0,x,z};
            const int top=z==-3 && x<0 ? 132 : (x>0 && z<-10 ? 104 : 36);
            renderer.uploadTile(gpu.list.Get(),key,makeMonolithTile(key,0,32,-16,top,0,32,colors),gpu.nextFence+1);
        }
        gpu.runAndWait();
        auto renderFrame=[&](bool query) {
            check(gpu.alloc->Reset(),"region draw allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"region draw list");
            gpu.list->ClearRenderTargetView(attachments.rtv,clear.Color,0,nullptr);
            attachments.submissionFence=gpu.nextFence+1;
            camera.enableTerrainOcclusion=query;
            renderer.recordLodPass(gpu.list.Get(),camera,attachments);
            gpu.runAndWait();
            renderer.collectCompleted(attachments.submissionFence);
            return readbackRgba(gpu,target.Get(),W,H,D3D12_RESOURCE_STATE_RENDER_TARGET);
        };
        std::vector<std::uint8_t> previous;
        for (double x : {-12.,54.}) {
            camera.cameraPosDouble[0]=x;
            auto reference=renderFrame(false);
            require(reference==renderFrame(true),"GPU region predicates removed visible geometry");
            const auto result=renderer.completedOcclusion();
            require(result.tested && result.hidden<result.tested && (x>0 || result.hidden>0),"The wall must occlude at least one region from the first camera");
            require(previous!=reference,"Moving the camera must reveal a different image");
            previous=std::move(reference);
            std::cout<<"PASS GPU region occlusion full RGBA equivalence, tested="<<result.tested<<" hidden="<<result.hidden<<" cameraX="<<x<<'\n';
        }
        renderer.clearTiles();
        camera = view;
        camera.enableDepthCompare = false;
        auto layers = [&](std::initializer_list<unsigned> order) {
            TileMesh mesh;
            mesh.lod = meshRight.lod;
            mesh.originBlockX = meshRight.originBlockX;
            mesh.originBlockZ = meshRight.originBlockZ;
            for (auto layer : order) {
                const auto first = static_cast<unsigned>(mesh.waterVertices.size());
                for (auto v : meshRight.opaqueVertices) {
                    v.z -= static_cast<short>(layer*4);
                    v.faceTexture = 0;
                    v.rgba = layer ? std::array<std::uint8_t,4>{10,20,255,120} : std::array<std::uint8_t,4>{255,20,10,120};
                    mesh.waterVertices.push_back(v);
                }
                for (auto i : meshRight.opaqueIndices) mesh.waterIndices.push_back(first+i);
            }
            check(gpu.alloc->Reset(),"transparent upload allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"transparent upload list");
            renderer.uploadTile(gpu.list.Get(),kRight,mesh,gpu.nextFence+1);
            gpu.runAndWait();
            auto pixels=renderFrame(false);
            auto at=(H/2*W+W*9/16)*4;
            return std::array{int(pixels[at]),int(pixels[at+1]),int(pixels[at+2])};
        };
        const auto nearOnly=layers({0}), farOnly=layers({1}), both=layers({0,1}), reversed=layers({1,0});
        require(nearOnly[0]>nearOnly[2] && farOnly[2]>farOnly[0] &&
                both[0]>farOnly[0]+15 && both[2]>nearOnly[2]+15, "A transparent layer disappeared");
        for (unsigned c=0;c<3;++c) require(std::abs(both[c]-reversed[c])<=2, "Transparent result depends on mesh order");
        camera.terrainRadius=64;
        require(layers({0,1})==std::array{0,0,0}, "A fragment beyond the configured radius must fade to host sky");
        std::cout << "PASS overlapping near/far transparent layers, reverse order and outer radius fade\n";
    }
    {
        LodRendererD3D12 renderer(gpu.device.Get(), RenderMode::VanillaClassicDx12);
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        ComPtr<ID3D12DescriptorHeap> heap;
        check(gpu.device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&heap)),"host format RTV");
        check(gpu.alloc->Reset(),"format test upload allocator");
        check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"format test upload list");
        renderer.uploadTile(gpu.list.Get(),kRight,meshRight,gpu.nextFence+1);
        gpu.runAndWait();
        auto renderFormat = [&](DXGI_FORMAT format, bool encode, bool hdr10) {
            D3D12_CLEAR_VALUE optimized{};
            optimized.Format=format;
            auto target=makeTex(gpu.device.Get(),W,H,format,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_RENDER_TARGET,&optimized);
            HostFrameAttachments att{};
            att.rtv=heap->GetCPUDescriptorHandleForHeapStart();
            att.rtvFormat=format;
            att.submissionFence=gpu.nextFence+1;
            gpu.device->CreateRenderTargetView(target.Get(),nullptr,att.rtv);
            check(gpu.alloc->Reset(),"format test allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"format test list");
            const float clear[4]{};
            gpu.list->ClearRenderTargetView(att.rtv,clear,0,nullptr);
            auto camera=view;
            camera.enableDepthCompare=false;
            camera.outputSrgbEncode=encode;
            camera.outputHdr10=hdr10;
            renderer.recordLodPass(gpu.list.Get(),camera,att);
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            const UINT bytes=format==DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
            auto image=readbackRgba(gpu,target.Get(),W,H,D3D12_RESOURCE_STATE_RENDER_TARGET,bytes);
            std::uint64_t pixel{};
            std::memcpy(&pixel,image.data()+(H/2*W+W*9/16)*bytes,bytes);
            return pixel;
        };
        const auto rgb=renderFormat(DXGI_FORMAT_R8G8B8A8_UNORM,true,false);
        const auto bgra=renderFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,false,false);
        require((rgb&255)>80 && std::abs(int(rgb&255)-int((bgra>>16)&255))<=2 &&
                std::abs(int((rgb>>16)&255)-int(bgra&255))<=2, "sRGB RTV channel order/transfer mismatch");
        const auto sdr10=renderFormat(DXGI_FORMAT_R10G10B10A2_UNORM,true,false);
        require(std::abs(int(sdr10&1023)-int(rgb&255)*4)<=5,"10-bit SDR transfer mismatch");
        const auto linear=renderFormat(DXGI_FORMAT_R16G16B16A16_FLOAT,false,false);
        const auto pq=renderFormat(DXGI_FORMAT_R10G10B10A2_UNORM,false,true);
        // Normalized FP16 fixture; decode the three positive, normal half floats.
        auto sc=[&](unsigned i){unsigned h=(linear>>(16*i))&65535;
            return std::ldexp(1.0+(h&1023)/1024.0,int(h>>10)-15);};
        double r2020=.627404*sc(0)+.329283*sc(1)+.043313*sc(2);
        double power=std::pow(.008*r2020,2610./16384.);
        double expected=1023.*std::pow((3424./4096.+2413./128.*power)/(1.+2392./128.*power),2523./32.);
        require(expected>50 && std::abs(expected-double(pq&1023))<3.0, "HDR10 Rec.2020/PQ differs from scRGB reference");
        std::cout<<"PASS GPU BGRA/sRGB, 10-bit SDR, FP16 scRGB and HDR10 PQ reference\n";
    }
    {
        LodRendererD3D12 renderer(gpu.device.Get(), RenderMode::ArkeShaderpack);
        D3D12_CLEAR_VALUE clear{DXGI_FORMAT_R32G32B32A32_FLOAT, {}};
        auto target = makeTex(gpu.device.Get(), W, H, clear.Format, 1,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear);
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        ComPtr<ID3D12DescriptorHeap> rtv;
        check(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtv)), "Create pack input RTV");
        const auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
        gpu.device->CreateRenderTargetView(target.Get(), nullptr, handle);
        check(gpu.alloc->Reset(), "Reset pack allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset pack list");
        HostFrameAttachments output{};
        output.rtv = handle;
        output.rtvFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
        output.submissionFence = gpu.nextFence + 1;
        renderer.uploadTile(gpu.list.Get(), kLeft, meshLeft, output.submissionFence);
        auto submerged = meshRight;
        submerged.waterVertices = meshRight.opaqueVertices;
        submerged.waterIndices = meshRight.opaqueIndices;
        for (auto& vertex : submerged.waterVertices) {
            vertex.z += 4; // Top layer eight world blocks closer in this LOD1 fixture.
            vertex.packedLight |= 256;
            vertex.rgba = {32, 96, 180, 160};
        }
        renderer.uploadTile(gpu.list.Get(), kRight, submerged, output.submissionFence);
        auto packView = view;
        output.shaderpackTarget = target.Get();
        packView.terrainRadius = 2048;
        renderer.recordLodPass(gpu.list.Get(), packView, output);
        gpu.runAndWait();
        const auto bytes = readbackRgba(gpu, target.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
        std::array<float,4> pixel;
        std::memcpy(pixel.data(), bytes.data(), 16);
        require(pixel[0] == 2048 && pixel[3] == 0, "Missing shaderpack radius header");
        std::memcpy(pixel.data(), bytes.data() + ((H/2)*W+W/2)*16, 16);
        require(pixel[3] >= 190 && pixel[3] <= 256 && pixel[0] > 0 && pixel[1] > 0,
            "Shaderpack expects albedo and light with linear view depth in blocks");
        std::memcpy(pixel.data(), bytes.data() + ((H/2)*W+W*9/16)*16, 16);
        require(pixel[2] < 0 && pixel[3] > 0 && pixel[0] > 0,
            "Water must preserve the solid bed's depth and albedo");
        const auto waterDepth = (static_cast<unsigned>(-pixel[2]) >> 10) * 0.5F;
        require(std::abs(pixel[3] - waterDepth - 8.0F) < 0.51F,
            "Water surface and bed must have distinct axial distances");
        std::memcpy(pixel.data(), bytes.data() + 16, 16);
        require(pixel[3] == 0, "Sky must carry empty shaderpack depth");
    }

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
        D3D12_DESCRIPTOR_HEAP_DESC srvHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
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
        // Draw a half-screen foreground occluder against the clear sky depth.
        gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrColor.Color, 0, nullptr);
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
        // Model a recessed facade at 320 m behind the monolith. Right half stays clear.
        const float recessedDepth = XMVectorGetZ(XMVector3TransformCoord(XMVectorSet(0, 0, -320, 1), sceneProjMat));
        const auto occluder = gpu.drawOccluder(dsvH->GetCPUDescriptorHandleForHeapStart(), W, H, 1, recessedDepth);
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

        check(gpu.alloc->Reset(), "Reset clear-depth-only allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset clear-depth-only list");
        gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
        auto liveView = view;
        liveView.clearDepthOnly = true;
        att.submissionFence = gpu.nextFence + 1;
        renderer.recordLodPass(gpu.list.Get(), liveView, att);
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        const auto livePixels = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const auto* hostRgba = pixels.data(); // Upper-left pixel behind the near occluder.
        unsigned protectedPixels = 0, skyLodPixels = 0;
        for (UINT y = 0; y < H; ++y) {
            for (UINT x = 0; x < W; ++x) {
                const auto i = (y * W + x) * 4;
                const bool hadLod = std::memcmp(pixels.data() + i, hostRgba, 4) != 0;
                if (x < W / 2) {
                    require(std::memcmp(livePixels.data() + i, hostRgba, 4) == 0, "LOD covered a non-clear host pixel");
                    if (y >= H * 3 / 5 && hadLod) ++protectedPixels;
                } else {
                    require(std::memcmp(livePixels.data() + i, pixels.data() + i, 4) == 0, "Clear sky composite changed");
                    if (hadLod) ++skyLodPixels;
                }
            }
        }
        require(protectedPixels && skyLodPixels, "Fixture must show LOD over recessed geometry and sky in the control");
        std::cout << "PASS GPU clearDepthOnly: " << protectedPixels << " recessed facade pixels protected, "
                  << skyLodPixels << " sky LOD pixels preserved\n";

        for (float nativeRange : {800.0F,235.0F,100.0F}) {
            check(gpu.alloc->Reset(), "Reset Classic SRV allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Classic SRV list");
            gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
            liveView.classicFogDistance = nativeRange;
            att.submissionFence = gpu.nextFence + 1;
            renderer.recordLodPass(gpu.list.Get(), liveView, att);
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            const auto frame = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
            const auto red = [&](UINT x, UINT y) { return frame[4 * (y * W + x)]; };
            const auto occluderRed = red(3*W/8,H/2);
            const auto edge = red(3*W/8,5*H/8), sky = red(5*W/8,H/2);
            require(occluderRed == hostRgba[0] && sky > 120, "Classic SRV must retain near geometry and draw distant terrain");
            if (nativeRange == 800) require(edge == occluderRed, "Classic SRV covered a near facade");
            if (nativeRange == 235) require(edge > occluderRed && edge < sky, "Classic SRV did not blend in the fog band");
            if (nativeRange == 100) require(edge > 120, "Classic SRV left a fogged facade uncovered");
        }

        check(gpu.alloc->Reset(), "Reset");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset");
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
        auto classicNight = night;
        classicNight.classicFogDistance = 100.0F;
        classicNight.skyLightScale = 0.042F;
        std::uint8_t previousMoonlight{};
        for (const float brightness : {0.0F,0.5F,1.0F}) {
            classicNight.displayBrightness = brightness;
            check(gpu.alloc->Reset(), "Reset Classic brightness allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr), "Reset Classic brightness list");
            gpu.list->ClearRenderTargetView(att.rtv,clrColor.Color,0,nullptr);
            att.submissionFence = gpu.nextFence + 1;
            renderer.recordLodPass(gpu.list.Get(),classicNight,att);
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            const auto rgba = readbackRgba(gpu,colorTex.Get(),W,H,D3D12_RESOURCE_STATE_RENDER_TARGET);
            const auto moonlight = rgba[((H / 2) * W + 5 * W / 8) * 4];
            require(moonlight > previousMoonlight + 3, "Classic moonlight must track the game brightness slider");
            previousMoonlight = moonlight;
        }
        std::cout << "PASS GPU dynamic sky light (red day=" << static_cast<int>(rightPx[0])
                  << " night=" << static_cast<int>(nightRed) << ")\n";
        int lastRed = rightPx[0];
        for (float rain : {0.06F, 0.5F, 1.0F}) {
            check(gpu.alloc->Reset(), "Reset weather allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset weather list");
            gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
            auto weatherView = view;
            weatherView.rain = rain;
            att.submissionFence = gpu.nextFence + 1;
            renderer.recordLodPass(gpu.list.Get(), weatherView, att);
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            const auto frame = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
            const int red = frame[((H / 2) * W + 5 * W / 8) * 4];
            require(red < lastRed, "Terrain should dim continuously as rain increases");
            require(frame[((H / 2) * W + 3 * W / 8) * 4] == leftPx[0], "Weather shading must preserve foreground depth");
            lastRed = red;
        }
        std::cout << "PASS GPU terrain rain levels 0, 0.06, 0.5 and 1, red " << int(rightPx[0]) << " -> " << lastRed << '\n';
        D3D12_CLEAR_VALUE redSky{};
        redSky.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        redSky.Color[0] = redSky.Color[3] = 1;
        auto sky = makeTex(gpu.device.Get(),W,H,redSky.Format,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_RENDER_TARGET,&redSky);
        ComPtr<ID3D12DescriptorHeap> skyRtv;
        check(gpu.device->CreateDescriptorHeap(&rtvHd,IID_PPV_ARGS(&skyRtv)),"sky RTV");
        gpu.device->CreateRenderTargetView(sky.Get(),nullptr,skyRtv->GetCPUDescriptorHandleForHeapStart());
        auto skySrv = srvH->GetCPUDescriptorHandleForHeapStart();
        skySrv.ptr += gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        gpu.device->CreateShaderResourceView(sky.Get(),nullptr,skySrv);
        check(gpu.alloc->Reset(),"reset sky allocator");
        check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"reset sky list");
        gpu.list->ClearRenderTargetView(skyRtv->GetCPUDescriptorHandleForHeapStart(),redSky.Color,0,nullptr);
        auto barrier = toSrv;
        barrier.Transition.pResource = sky.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        gpu.list->ResourceBarrier(1,&barrier);
        gpu.runAndWait();
        auto waterView = view;
        waterView.skyHorizonColor = std::array{0.0F, 0.0F, 1.0F};
        waterView.ambientLight = 1;
        const auto sample = [&](bool water,bool grazing,bool host) {
            auto mesh = meshRight;
            mesh.waterVertices.swap(mesh.opaqueVertices);
            mesh.waterIndices.swap(mesh.opaqueIndices);
            for (auto& vertex : mesh.waterVertices) {
                vertex.packedLight = water ? 256 : 0;
                vertex.normal = {0,static_cast<std::int8_t>(grazing ? 127 : 0),static_cast<std::int8_t>(grazing ? 0 : 127),static_cast<std::int8_t>(water ? 9 : 0)};
                vertex.rgba = {6,6,6,166};
            }
            waterView.useHostSkyFog = host;
            att.hostColorSrv = skySrv;
            att.submissionFence = gpu.nextFence+1;
            check(gpu.alloc->Reset(),"reset water allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"reset water list");
            gpu.list->ClearRenderTargetView(att.rtv,clrColor.Color,0,nullptr);
            renderer.uploadTile(gpu.list.Get(),kRight,mesh,att.submissionFence);
            renderer.recordLodPass(gpu.list.Get(),waterView,att);
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            const auto px = readbackRgba(gpu,colorTex.Get(),W,H,D3D12_RESOURCE_STATE_RENDER_TARGET);
            const auto i = ((H/2)*W+5*W/8)*4;
            return std::array{px[i],px[i+1],px[i+2]};
        };
        const auto normal = sample(true,false,false), grazing = sample(true,true,false);
        const auto reflected = sample(true,true,true), glass = sample(false,true,true);
        require(grazing[2]>normal[2]+20 && reflected[0]>grazing[0]+20 && reflected[0]>glass[0]+20,
            "Water Fresnel, host sky or glass exclusion failed");
        std::cout << "PASS GPU Fresnel blue normal/grazing=" << int(normal[2]) << "/" << int(grazing[2])
                  << " host red water/glass=" << int(reflected[0]) << "/" << int(glass[0]) << "\n";
    }

    // --- Test B: Hardware-DSV 2x MSAA SV_Depth occlusion (VanillaClassicDx12 ms=2) ---
    for (const float nativeRange : {-1.0F, 0.0F, 800.0F, 320.0F, 235.0F, 100.0F}) {
        const bool live = nativeRange >= 0;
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
        const auto occluder = gpu.drawOccluder(dsvH->GetCPUDescriptorHandleForHeapStart(), W, H, 2, 0.99999F);

        HostFrameAttachments att{};
        att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        att.hostDsv = dsvH->GetCPUDescriptorHandleForHeapStart();
        att.hostDsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        att.hostSampleCount = 2;
        att.submissionFence = fenceVal;
        view.clearDepthOnly = live;
        view.classicFogDistance = std::max(0.0F, nativeRange);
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
        require(leftPx[0] < 30 && leftPx[2] > leftPx[0], "MSAA host terrain must retain its color");
        const auto recessedPixel = at(3 * W / 8, 5 * H / 8);
        if (nativeRange == 235.0F)
            require(recessedPixel[0] > leftPx[0] && recessedPixel[0] < rightPx[0],
                    "The native fog band must blend the two surfaces");
        else if (live && nativeRange != 100.0F)
            require(recessedPixel == leftPx,"Live MSAA must preserve the recessed native facade inside its range");
        else
            require(recessedPixel[0] > 120,"Preview or distant native fog must show the depth-tested LOD surface");
        require(rightPx[0] > 120 && rightPx[1] > 90, "MSAA HW-depth test: right half (sky=1.0) must show RH gold LOD monolith");
        require(!renderer.releaseWorldResources(fenceVal - 1) && renderer.tileCount() > 0 &&
                renderer.releaseWorldResources(fenceVal) && renderer.tileCount() == 0,
                "World resources must be retained until their last submitted frame completes");
        std::cout << "PASS GPU 2x MSAA HW-DSV live=" << live << " (left=" << (int)leftPx[0] << "," << (int)leftPx[1] << "," << (int)leftPx[2]
                  << " right=" << (int)rightPx[0] << "," << (int)rightPx[1] << "," << (int)rightPx[2] << ")\n";
    }
    gpu.checkDebugClean();
    std::cout << "PASS D3D12 Debug Layer clean (0 warnings/errors)\n";
}

} // namespace

void testTrackerLifetime() {
    using horizon::rd::live::makeMetadataRoom;
    struct Item { unsigned lastUse; bool protectedAttachment; };
    std::unordered_map<unsigned,Item> views;
    for (unsigned i=0; i<64; ++i) views.emplace(i,Item{i,i<3});
    views.at(9).lastUse=700;
    const auto evictable=[](const Item& v){return !v.protectedAttachment;};
    require(makeMetadataRoom(views,64,evictable,[](unsigned){}), "Couldn't admit a temporary descriptor");
    require(views.size()==56 && views.contains(0) && views.contains(1) && views.contains(2) &&
            views.contains(9) && !views.contains(3) && !views.contains(11),
            "Cache pressure evicted a protected attachment or a hot binding");
    for (auto& [key,item] : views) item.protectedAttachment=true;
    require(!makeMetadataRoom(views,56,evictable,[](unsigned){}), "A full protected table was displaced");
    using horizon::rd::probe::HookActivity;
    std::atomic_bool started{},leave{};
    std::jthread presenting([&] {
        HookActivity outer,inner;
        started.store(true); started.notify_one();
        leave.wait(false);
    });
    started.wait(false);
    require(HookActivity::active==1,"A nested callback blocked inside the host lost its in-flight guard");
    leave.store(true); leave.notify_one(); presenting.join();
    require(HookActivity::active==0,"A returned native callback kept its guard");
    std::cout << "PASS protected metadata eviction and nested in-flight host callback\n";
}

void testV2B1B2B3() {
    using namespace horizon::lod;
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;

    const ColorLut colors;

    // --- B1-1: CompactQuad 64-bit round-trip & 6-face outward winding ---
    {
        constexpr UnpackedQuad abiProbe{.blockLight = 10, .styleId = 0xC321, .cornerAo = {0, 3, 2, 1}, .aux = 13};
        static_assert(packQuad(abiProbe).hi == 0xD6CC321AU);
        static_assert(unpackQuad(CompactQuad{packQuad(abiProbe).lo, 0xD6CC321AU}) == abiProbe);
        GpuQuadStyle fullStyle{};
        for (std::uint8_t f = 0; f < 6; ++f) {
            UnpackedQuad uq{};
            uq.x = static_cast<std::uint8_t>((f * 5U) & 31U);
            uq.y = static_cast<std::uint8_t>((f * 7U + 3U) & 31U);
            uq.z = static_cast<std::uint8_t>((f * 9U + 1U) & 31U);
            uq.width = static_cast<std::uint8_t>(1U + ((f * 6U) & 31U));
            uq.height = static_cast<std::uint8_t>(32U - (f * 4U));
            uq.face = static_cast<FaceDir>(f);
            uq.skyLight = static_cast<std::uint8_t>((f * 3U) & 15U);
            uq.blockLight = static_cast<std::uint8_t>((15U - f * 2U) & 15U);
            uq.styleId = static_cast<std::uint16_t>(100U + f * 317U);
            uq.cornerAo = {0, 3, 2, 1}; // triggers AO diagonal flip (0+1 < 3+2)
            uq.aux = static_cast<std::uint8_t>(f + 2U);
            const auto packed = packQuad(uq);
            require(unpackQuad(packed) == uq, "CompactQuad bit-layout round-trip mismatch");

            const auto verts = expandQuadVerticesCpu(packed, fullStyle, 2.0F);
            const auto cross = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
                return std::array<float, 3>{
                    a[1] * b[2] - a[2] * b[1],
                    a[2] * b[0] - a[0] * b[2],
                    a[0] * b[1] - a[1] * b[0]};
            };
            const auto sub = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
                return std::array<float, 3>{a[0] - b[0], a[1] - b[1], a[2] - b[2]};
            };
            for (std::size_t t = 0; t < 2; ++t) {
                const auto e1 = sub(verts[t * 3 + 1].localPos, verts[t * 3 + 0].localPos);
                const auto e2 = sub(verts[t * 3 + 2].localPos, verts[t * 3 + 0].localPos);
                const auto c = cross(e1, e2);
                const auto& n = verts[t * 3].normal;
                const float dotN = c[0] * n[0] + c[1] * n[1] + c[2] * n[2];
                require(dotN > 0.0F, "Expanded quad triangle winding must face outward +N on all 6 faces");
            }
        }
    }

    {
        OwnedVoxelNode house{};
        house.materialPalette = {"minecraft:air","minecraft:oak_stairs","minecraft:oak_fence","minecraft:glass_pane"};
        house.voxels.resize(kNodeVoxelCount);
        auto block = [&](int x, int z, unsigned id, unsigned shape) {
            auto& voxel = house.voxels[voxelIndex(x, 4, z)];
            voxel.materialId = id;
            voxel.shape = shape;
        };
        for (unsigned s = 0; s < 8; ++s) block(2 + 3*s, 2, 1, 0x80 + s);
        block(4, 12, 2, connectedFenceShape(2)); block(5, 12, 2, connectedFenceShape(1));
        block(4, 16, 3, 0xd0); block(5, 16, 3, 0xd0);
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(house.view(), colors, styles);
        std::array<unsigned,8> stairFaces{}, seen{};
        unsigned rails{}, windows{}, shadedTreads{};
        for (const auto& channel : mesh.channels) for (const auto packed : channel) {
            const auto q = unpackQuad(packed);
            const auto& style = styles.entries()[q.styleId];
            if (q.z == 2) {
                const auto s = (q.x - 2)/3;
                ++stairFaces[s]; seen[s] |= 1u << q.aux;
                if (q.face == FaceDir::PosY && std::ranges::max(q.cornerAo)>0) ++shadedTreads;
                const auto verts = expandQuadVerticesCpu(packed,style,1);
                for (const auto& v : verts) for (auto x : v.localPos)
                    require(x*2 == std::floor(x*2), "Roof must have half-block steps");
            } else if (q.z == 12 && q.x == 4 && q.face == FaceDir::PosY &&
                style.boxMinMax != packBoxSixteenths(6,0,6,10,16,10)) ++rails;
            else if (q.z == 16 && q.x == 4 && style.boxMinMax == packBoxSixteenths(9,0,7,16,16,9)) ++windows;
        }
        constexpr std::array<unsigned,4> tread{10,5,12,3};
        for (unsigned s = 0; s < 8; ++s)
            require(stairFaces[s] == 22 && seen[s] == (s&4 ? 240u|tread[s&3] : 15u|(tread[s&3]<<4)),
                    "Straight and inverted stairs must expose the correct tread and no internal faces");
        require(shadedTreads > 0, "An isolated stair riser must shade the adjacent tread");
        require(rails == 2 && windows == 4, "Porch rails and pane arms must span the gap between posts");
    }

    {
        OwnedVoxelNode meadow{};
        meadow.materialPalette = {"minecraft:air", "minecraft:tall_grass", "minecraft:sunflower", "minecraft:water"};
        meadow.voxels.resize(kNodeVoxelCount);
        ColorLut plantColors;
        auto grass = colors.lookup("minecraft:tall_grass");
        grass.faces = {91,91,21,32,91,91}; // Sides use the pack's sunflower head texture.
        plantColors.replaceOverrides({{"minecraft:tall_grass", grass}, {"minecraft:sunflower", grass}});
        for (unsigned y = 1; y <= 2; ++y) {
            auto& stem = meadow.voxels[voxelIndex(2,y,3)];
            stem.materialId = 1;
            stem.shape = static_cast<std::uint8_t>(0xbf + y);
            meadow.voxels[voxelIndex(6,y,3)].materialId = 2; // Existing cache without an upper bit.
        }
        for (unsigned y=1; y<=6; ++y) meadow.voxels[voxelIndex(8,y,3)].materialId = 3;
        meadow.voxels[voxelIndex(9,6,3)].materialId = 3;
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(meadow.view(), plantColors, styles);
        const auto& plants = mesh.channels[static_cast<unsigned>(MaterialChannel::Cutout)];
        require(plants.size() == 9, "Four crossed plants and one sunflower head");
        for (const auto packed : plants) {
            const auto q = unpackQuad(packed);
            const auto& style = styles.entries()[q.styleId];
            if (q.face == FaceDir::PosX) {
                require(q.x == 6 && q.y == 2 && style.faceTextures[1] == 91, "Head belongs only to upper sunflower");
                continue;
            }
            require(style.faceTextures[static_cast<unsigned>(q.face)] == (q.y == 2 ? 32u : 21u),
                    "Plant blades use the correct top or bottom texture");
            const auto verts = expandQuadVerticesCpu(packed,style,1.0F);
            for (const auto& vertex : verts) {
                const auto x = vertex.localPos[0] - q.x;
                const auto z = vertex.localPos[2] - q.z;
                require(z == (q.face == FaceDir::PosZ ? x : 1.0F-x), "Blade cuts diagonally through the cell");
            }
        }
        unsigned tops = 0;
        for (const auto packed : mesh.channels[static_cast<unsigned>(MaterialChannel::Water)]) {
            const auto q = unpackQuad(packed);
            if (q.face != FaceDir::PosY) continue;
            ++tops;
            require(((packed.hi >> 20u) & 255u) == (q.x == 8 ? 6u : 1u), "Shallow and deep water keep separate optical depths");
        }
        require(tops == 2, "Unequal water columns cannot share a flat-opacity quad");
        for (const auto packed : mesh.channels[static_cast<unsigned>(MaterialChannel::Water)]) {
            const auto q = unpackQuad(packed);
            if (q.face != FaceDir::PosY) continue;
            for (float scale : {1.0F, 2.0F, 8.0F}) {
                const auto verts = expandQuadVerticesCpu(packed, styles.entries()[q.styleId], scale);
                require(verts[0].localPos[1] == (q.y + 1) * scale - q.aux / 16.0F,
                        "Water depression in world blocks is independent of node scale");
            }
        }
        meadow.key.lod = 1;
        const auto coarse = buildNodeQuadMesh(meadow.view(), plantColors, styles);
        const auto& coarsePlants = coarse.channels[static_cast<unsigned>(MaterialChannel::Cutout)];
        require(coarsePlants.size() == plants.size(), "LOD1 retains representative meadow plants");
        const auto blade = unpackQuad(coarsePlants.front());
        const auto verts = expandQuadVerticesCpu(coarsePlants.front(), styles.entries()[blade.styleId], 2.0F);
        for (const auto& v : verts)
            require(v.localPos[0] >= 2 * blade.x + 0.5F && v.localPos[0] <= 2 * blade.x + 1.5F &&
                    v.localPos[1] <= 2 * blade.y + 1.0F, "LOD1 grass stays one block high and wide");
        OwnedVoxelNode swamp{}, river{};
        for (auto* node : {&swamp, &river}) {
            node->voxels.resize(kNodeVoxelCount);
            node->materialPalette.emplace_back("minecraft:water");
            for (unsigned x = 0; x < 32; ++x) node->voxels[voxelIndex(x,4,12)].materialId = 1;
        }
        swamp.biomePalette[0] = "minecraft:swamp";
        swamp.neighborState[1] = river.neighborState[0] = BoundaryState::Occupied;
        const auto left = swamp.view(), right = river.view();
        std::array<const VoxelNodeView*,6> leftHalo{}, rightHalo{};
        leftHalo[1] = &right;
        rightHalo[0] = &left;
        const auto edgeTint = [&](const VoxelNodeView& node, unsigned x, unsigned cornerSlot) {
            auto mesh = buildNodeQuadMesh(node, plantColors, styles);
            for (auto packed : mesh.channels[2]) {
                auto q = unpackQuad(packed);
                if (q.face != FaceDir::PosY || q.x != x) continue;
                auto style = styles.entries()[q.styleId];
                require(((style.channelAndFlags >> 8) & kStyleFlagWaterCorners) != 0, "Biome transition requires corner tints");
                return style.faceTextures[cornerSlot];
            }
            throw std::runtime_error("Missing cross-node water surface");
        };
        require(edgeTint(swamp.view(leftHalo),31,2) == edgeTint(river.view(rightHalo),0,0),
                "Two biomes on opposite sides of a node boundary must share the same water tint");
        std::cout << "PASS grass halves, crossed flowers, sunflower head, shallow/deep water columns\n";
    }

    // --- B1-2: 4 Boundary states & A1 VoxelNode direct integration ---
    {
        SubChunkSnapshot sec{};
        sec.chunkX = 0;
        sec.chunkZ = 0;
        sec.sectionY = -1; // Negative Y section [-16, -1]
        sec.materialPalette = {"minecraft:air", "minecraft:stone", "minecraft:oak_leaves", "minecraft:water", "minecraft:oak_fence"};
        sec.materialShapes = {0, 0, 0, 0, fenceShape("minecraft:oak_fence")};
        sec.biomePalette = {"minecraft:plains"};
        sec.mainLayer.fill(0);
        sec.skyLight.fill(15);
        sec.blockLight.fill(0);
        // Solid stone cube at (15, 0..3, 0..3) flush to +X boundary of subchunk (x=15)
        for (int y = 0; y < 4; ++y)
            for (int z = 0; z < 4; ++z)
                sec.mainLayer[SubChunkSnapshot::blockIndex(0, y, z)] = 1;
        // Leaf block + waterlogged fence
        sec.mainLayer[SubChunkSnapshot::blockIndex(4, 4, 4)] = 2;
        sec.extraLayer.emplace();
        sec.extraLayer->fill(0);
        sec.mainLayer[SubChunkSnapshot::blockIndex(6, 2, 6)] = 4;
        (*sec.extraLayer)[SubChunkSnapshot::blockIndex(6, 2, 6)] = 3;

        const NodeKey nk = leafKey(77, 0, sec);
        require(nk.y == -1, "Negative Y section must map to negative NodeKey.y");
        const std::array<const SubChunkSnapshot*, 1> ptrs{&sec};
        const VoxelNode a1Node = ingestSections(nk, ptrs, 1);

        QuadStyleTable st;
        NodeNeighbors nb{};
        // Unsampled neighbor on -X suppresses boundary face; KnownAir empty neighbor emits it.
        const auto mUnsampled = buildNodeQuadMesh(a1Node, nb, colors, st);
        VoxelNode emptyNeighbor{};
        emptyNeighbor.key = {77, 0, 0, nk.x - 1, nk.y, nk.z};
        emptyNeighbor.knownEmpty = true;
        nb.faces[0] = &emptyNeighbor;
        const auto mKnownAir = buildNodeQuadMesh(a1Node, nb, colors, st);
        require(mKnownAir.channels[0].size() > mUnsampled.channels[0].size(),
                "KnownAir boundary must emit face while Unsampled suppresses it");
        require(!mKnownAir.channels[1].empty() && !mKnownAir.channels[2].empty(),
                "A1 VoxelNode direct mesher must emit Cutout leaves and Waterlogged water channels");

        // Downsample A1 node to LOD 1 and mesh it.
        std::array<const VoxelNode*, 8> kids{};
        kids[octant(nk.x, nk.y, nk.z)] = &a1Node;
        const VoxelNode lod1 = downsample(parentKey(nk), kids, 2);
        const auto mLod1 = buildNodeQuadMesh(lod1, NodeNeighbors{}, colors, st);
        require(mLod1.hasGeometry(), "Downsampled A1 LOD1 VoxelNode must produce valid quad mesh");
        std::cout << "PASS B1 CompactQuad bit-layout, 6-face winding, 4 boundary states & A1 VoxelNode integration\n";
    }

    // --- B2 & B3: Run on primary hardware GPU AND forced WARP software fallback ---
    for (UINT requestedAdapter : {0U, UINT_MAX}) {
    UINT adapterIdx = requestedAdapter;
    GpuHarness gpu(adapterIdx);
    constexpr UINT W = 256, H = 256;
    {
        V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
        renderer.setWorldEpoch(10);

        const auto fixture = makeJointV2FixtureScene(colors, 0xBEEFULL);
        renderer.setStyleTable(fixture.styles);

        // 1) Upload 2,048 resident geometry nodes (> 1,536 requirement!)
        constexpr std::uint32_t kStressNodes = 2048;
        check(gpu.alloc->Reset(), "Reset B2 stress alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset B2 stress list");
        const auto f1 = gpu.nextFence + 1;
        for (std::uint32_t i = 0; i < kStressNodes; ++i) {
            NodeQuadMesh copy = fixture.meshes[1];
            copy.key = {0xBEEFULL, 0, 0, static_cast<std::int32_t>(i % 64U), 0, static_cast<std::int32_t>(i / 64U)};
            copy.revision = 1;
            require(renderer.upsertNode(gpu.list.Get(), 10, copy, f1), "Mega-Buffer failed to admit >1536 nodes");
        }
        gpu.runAndWait();
        renderer.collectCompleted(f1);
        const auto statsFull = renderer.megaBufferStats();
        require(statsFull.residentNodes == kStressNodes, "Expected 2048 simultaneously resident geometry nodes");
        require(statsFull.liveUsedBytes > 0 && statsFull.uploadedBytesTotal == statsFull.liveUsedBytes,
                "Mega-Buffer upload accounting mismatch");

        // 2) Fence-gated recycling: remove 512 nodes at f2, confirm pending before fence, recycled after fence.
        const auto f2 = gpu.nextFence + 1;
        for (std::uint32_t i = 0; i < 512; ++i) {
            renderer.removeNode(10, {0xBEEFULL, 0, 0, static_cast<std::int32_t>(i % 64U), 0,
                                     static_cast<std::int32_t>(i / 64U)}, f2);
        }
        const auto statsBeforeFence = renderer.megaBufferStats();
        require(statsBeforeFence.residentNodes == kStressNodes - 512 &&
                statsBeforeFence.pendingRecycleBytes > 0 && statsBeforeFence.recycledBytesTotal == 0,
                "Removed Mega-Buffer spans must wait for GPU fence before recycling");
        const auto expectedRecycled = statsBeforeFence.pendingRecycleBytes;
        renderer.collectCompleted(f2);
        const auto statsAfterFence = renderer.megaBufferStats();
        require(statsAfterFence.pendingRecycleBytes == 0 && statsAfterFence.recycledBytesTotal == expectedRecycled,
                "Completed fence must recycle retired Mega-Buffer spans");

        // Re-upload 512 nodes -> must reuse recycled free-list without growing capacity!
        const auto capBeforeReupload = statsAfterFence.capacityBytes;
        check(gpu.alloc->Reset(), "Reset reupload alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset reupload list");
        const auto f3 = gpu.nextFence + 1;
        for (std::uint32_t i = 0; i < 512; ++i) {
            NodeQuadMesh copy = fixture.meshes[1];
            copy.key = {0xBEEFULL, 0, 0, static_cast<std::int32_t>(i % 64U), 0, static_cast<std::int32_t>(i / 64U)};
            copy.revision = 2;
            require(renderer.upsertNode(gpu.list.Get(), 10, copy, f3), "Re-upload into recycled Mega-Buffer failed");
        }
        gpu.runAndWait();
        renderer.collectCompleted(f3);
        require(renderer.megaBufferStats().capacityBytes == capBeforeReupload,
                "Recycled Mega-Buffer spans should be reused without unnecessary growth");

        // 3) Budget shrink & recovery verification.
        renderer.setSimulatedBudgetBytes(4ULL * 1024ULL * 1024ULL);
        const auto shrunk = renderer.budget();
        require(shrunk.simulated && shrunk.underPressure && shrunk.errorScale > 1.0F,
                "Simulated VRAM shrink must trigger pressure and relax distant errorScale");
        renderer.setSimulatedBudgetBytes(12ULL * 1024ULL * 1024ULL * 1024ULL);
        const auto recovered = renderer.budget();
        require(!recovered.underPressure && recovered.errorScale == 1.0F,
                "Budget recovery must restore errorScale to 1.0");
        std::cout << "PASS B2 Mega-Buffer (" << statsFull.residentNodes << " nodes, "
                  << statsFull.liveUsedBytes << " B live, " << expectedRecycled
                  << " B fence-recycled, budget shrink/recover ok)\n";

        // 4) Parent/Child LOD switching + Page-Miss Request + Epoch filtering + Hi-Z Occlusion!
        renderer.clearNodes(gpu.nextFence + 1);
        renderer.collectCompleted(gpu.nextFence + 1);
        renderer.setWorldEpoch(20);

        // Create parent LOD 1 node at (0,0,0) covering [0,64)^3 with childMask = 0xFF, plus 4 of 8 LOD0 children.
        NodeQuadMesh parentMesh = fixture.meshes[1];
        parentMesh.key = {0xCAFEULL, 0, 1, 0, 0, 0};
        parentMesh.childMask = 0xFFU;
        check(gpu.alloc->Reset(), "Reset lod alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset lod list");
        const auto fLod1 = gpu.nextFence + 1;
        require(renderer.upsertNode(gpu.list.Get(), 20, parentMesh, fLod1), "Upload LOD1 parent");
        for (std::uint8_t oct = 0; oct < 4; ++oct) {
            NodeQuadMesh kid = fixture.meshes[1];
            kid.key = childOf(parentMesh.key, oct);
            kid.childMask = 0;
            require(renderer.upsertNode(gpu.list.Get(), 20, kid, fLod1), "Upload partial LOD0 child");
        }

        D3D12_CLEAR_VALUE clr{};
        clr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        clr.Color[0] = 0.1F; clr.Color[1] = 0.2F; clr.Color[2] = 0.35F; clr.Color[3] = 1.0F;
        auto colorTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clr);
        D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> rtvH;
        check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "v2 rtvH");
        gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());

        auto makeV2Cam = [&](double cx, double cy, double cz, float yaw = 0.0F) {
            const float aspect = float(W) / float(H);
            const XMMATRIX proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(65.0F), aspect, 0.1F, 4096.0F);
            const XMMATRIX revProj = XMMatrixPerspectiveFovLH(XMConvertToRadians(65.0F), aspect, 4096.0F, 0.1F);
            const XMVECTOR dir = XMVectorSet(std::sin(yaw), -0.15F, std::cos(yaw), 0.0F);
            const XMMATRIX viewM = XMMatrixLookToLH(XMVectorZero(), dir, XMVectorSet(0, 1, 0, 0));
            FrameViewContext v{};
            XMFLOAT4X4 tmp;
            XMStoreFloat4x4(&tmp, viewM); std::memcpy(v.view.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, proj); std::memcpy(v.proj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, XMMatrixInverse(nullptr, proj)); std::memcpy(v.invProj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, revProj); std::memcpy(v.lodProjReverseZ.data(), tmp.m, 64);
            v.cameraPosDouble = {cx, cy, cz};
            v.viewport = {0, 0, float(W), float(H), 0, 1};
            v.fogColor = {0.1F, 0.2F, 0.35F};
            v.fogStart = 400.0F;
            v.fogEnd = 2000.0F;
            v.rightHanded = false;
            v.outputSrgbEncode = true;
            v.enableDepthCompare = false;
            return v;
        };

        auto vClose = makeV2Cam(32.0, 24.0, -30.0);
        HostFrameAttachments att{};
        att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        att.submissionFence = fLod1;
        V2PassOptions opts{};
        opts.enableHiZ = false;
        opts.enableLodSelection = true;
        opts.subdividePxSq = 4.0F;
        opts.coarsenPxSq = 2.0F;
        gpu.list->ClearRenderTargetView(att.rtv, clr.Color, 0, nullptr);
        renderer.recordPass(gpu.list.Get(), vClose, att, opts, gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(fLod1);

        const auto stPartial = renderer.lastFrameStats();
        const auto reqs = renderer.takePageRequests();
        require(stPartial.drawnNodes == 1 && stPartial.lodSkipped == 4,
                "When children are incomplete, parent must draw as fallback and children must be skipped (no double-draw)");
        require(!reqs.empty() && reqs[0].worldEpoch == 20 && reqs[0].missingChildMask == 0xF0U,
                "GPU must emit PageMissRequest with exact missing octant mask (0xF0) and epoch");

        // Now upload remaining 4 children (octants 4..7) -> parent yields cleanly to children!
        check(gpu.alloc->Reset(), "Reset lod2 alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset lod2 list");
        const auto fLod2 = gpu.nextFence + 1;
        for (std::uint8_t oct = 4; oct < 8; ++oct) {
            NodeQuadMesh kid = fixture.meshes[1];
            kid.key = childOf(parentMesh.key, oct);
            kid.childMask = 0;
            require(renderer.upsertNode(gpu.list.Get(), 20, kid, fLod2), "Upload remaining LOD0 child");
        }
        att.submissionFence = fLod2;
        gpu.list->ClearRenderTargetView(att.rtv, clr.Color, 0, nullptr);
        renderer.recordPass(gpu.list.Get(), vClose, att, opts, gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(fLod2);
        const auto stComplete = renderer.lastFrameStats();
        require(stComplete.lodSkipped == 1 && stComplete.drawnNodes == 8 && renderer.takePageRequests().empty(),
                "Once all 8 children are resident, parent must yield atomically with zero page-miss requests");

        // Verify Hi-Z occlusion culling with a full-screen foreground host depth occluder!
        D3D12_CLEAR_VALUE clrD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
        clrD.DepthStencil = {0.05F, 0};
        auto depthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 1,
                                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrD);
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC srvHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> dsvH, srvH;
        check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "v2 dsvH");
        check(gpu.device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvH)), "v2 srvH");
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{}; dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        gpu.device->CreateDepthStencilView(depthTex.Get(), &dsvd, dsvH->GetCPUDescriptorHandleForHeapStart());
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{}; srvd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
        gpu.device->CreateShaderResourceView(depthTex.Get(), &srvd, srvH->GetCPUDescriptorHandleForHeapStart());

        check(gpu.alloc->Reset(), "Reset hiz alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset hiz list");
        const auto fHiZ = gpu.nextFence + 1;
        // Fill entire depth buffer with very close Standard-Z depth (0.05) -> Hi-Z must cull all 8 distant nodes!
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.05F, 0, 0, nullptr);
        D3D12_RESOURCE_BARRIER dToSrv{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
        dToSrv.Transition = {depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        gpu.list->ResourceBarrier(1, &dToSrv);
        att.sceneDepthSrv = srvH->GetCPUDescriptorHandleForHeapStart();
        att.sceneDepthComputeReadable = true;
        att.submissionFence = fHiZ;
        auto vHiZ = vClose;
        vHiZ.enableDepthCompare = true;
        opts.enableHiZ = true;
        opts.useHostDepthForHiZ = true;
        renderer.recordPass(gpu.list.Get(), vHiZ, att, opts, gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(fHiZ);
        const auto stHiZ = renderer.lastFrameStats();
        require(stHiZ.hiZCulled == 8 && stHiZ.drawnNodes == 0,
                "Conservative Hi-Z must cull all nodes strictly behind a close foreground occluder");
        check(gpu.alloc->Reset(), "Reset ancestor-gap allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset ancestor-gap list");
        const auto fGap = gpu.nextFence + 1;
        renderer.removeNode(20, parentMesh.key, fGap);
        auto grandparent = parentMesh;
        grandparent.key = parentOf(parentMesh.key);
        grandparent.childMask = 1;
        require(renderer.upsertNode(gpu.list.Get(), 20, grandparent, fGap), "Upload covering grandparent");
        opts.enableHiZ = false;
        att.submissionFence = fGap;
        renderer.recordPass(gpu.list.Get(), vClose, att, opts, gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(fGap);
        const auto gap = renderer.lastFrameStats();
        require(gap.drawnNodes == 1 && gap.lodSkipped == 8 && gap.pageMissCount == 1,
                "A missing middle level must request the child and draw only the covering grandparent");
        std::cout << "PASS B2 Parent/Child LOD swap, PageMissRequest (0xF0), Hi-Z occlusion (8/8 culled, gpuMs="
                  << stHiZ.gpuTotalMs << ")\n";
    }

    // --- B3: 3-Mode Host Splice/Composite Acceptance (Classic 1x/2x MSAA/No-Depth, Deferred HDR, Arke) ---
    {
        const auto fixture = makeJointV2FixtureScene(colors, 0x1234ULL);
        const auto runMode = [&](RenderMode mode, DXGI_FORMAT rtvFmt, UINT samples, bool hasSrvDepth,
                                 bool hwDsv, bool flipY, bool srgbOut, float radScale, const char* label) {
            V2GpuRenderer renderer(gpu.device.Get(), mode, 4ULL * 1024ULL * 1024ULL);
            renderer.setWorldEpoch(1);
            renderer.setStyleTable(fixture.styles);

            D3D12_CLEAR_VALUE clrC{};
            clrC.Format = rtvFmt;
            clrC.Color[0] = 0.04F; clrC.Color[1] = 0.08F; clrC.Color[2] = 0.16F; clrC.Color[3] = 1.0F;
            auto colorTex = makeTex(gpu.device.Get(), W, H, rtvFmt, samples,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clrC);
            auto resolved = (samples > 1)
                ? makeTex(gpu.device.Get(), W, H, rtvFmt, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr)
                : nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            ComPtr<ID3D12DescriptorHeap> rtvH;
            check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "mode rtvH");
            gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());

            ComPtr<ID3D12Resource> depthTex, hostColTex;
            ComPtr<ID3D12DescriptorHeap> dsvH, srvH;
            D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{}, depthSrvHandle{}, hostColSrvHandle{};

            if (hasSrvDepth || hwDsv) {
                D3D12_CLEAR_VALUE clrD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
                clrD.DepthStencil = {1.0F, 0};
                depthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, samples,
                                   D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrD);
                D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "mode dsvH");
                dsvHandle = dsvH->GetCPUDescriptorHandleForHeapStart();
                D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
                dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                dsvd.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
                gpu.device->CreateDepthStencilView(depthTex.Get(), &dsvd, dsvHandle);
            }
            if (hasSrvDepth) {
                D3D12_DESCRIPTOR_HEAP_DESC srvHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                check(gpu.device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvH)), "mode srvH");
                depthSrvHandle = srvH->GetCPUDescriptorHandleForHeapStart();
                D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
                srvd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srvd.Texture2D.MipLevels = 1;
                gpu.device->CreateShaderResourceView(depthTex.Get(), &srvd, depthSrvHandle);

                if (mode == RenderMode::ArkeL1Composite) {
                    hostColTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr);
                    hostColSrvHandle = depthSrvHandle;
                    hostColSrvHandle.ptr += gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    D3D12_SHADER_RESOURCE_VIEW_DESC csrv{};
                    csrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    csrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    csrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    csrv.Texture2D.MipLevels = 1;
                    gpu.device->CreateShaderResourceView(hostColTex.Get(), &csrv, hostColSrvHandle);
                }
            }

            check(gpu.alloc->Reset(), "Reset mode alloc");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset mode list");
            const auto f = gpu.nextFence + 1;
            for (const auto& m : fixture.meshes) {
                require(renderer.upsertNode(gpu.list.Get(), 1, m, f), "Mode node upload failed");
            }
            gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrC.Color, 0, nullptr);
            if (hasSrvDepth || hwDsv) {
                gpu.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
            }
            if (hasSrvDepth) {
                D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
                b.Transition = {depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                gpu.list->ResourceBarrier(1, &b);
            }

            const float aspect = float(W) / float(H);
            const XMMATRIX proj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 0.1F, 4096.0F);
            const XMMATRIX revProj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 4096.0F, 0.1F);
            const XMMATRIX viewM = XMMatrixLookToRH(XMVectorZero(), XMVectorSet(0.08F, -0.26F, 1.0F, 0.0F), XMVectorSet(0, 1, 0, 0));
            FrameViewContext v{};
            XMFLOAT4X4 tmp;
            XMStoreFloat4x4(&tmp, viewM); std::memcpy(v.view.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, proj); std::memcpy(v.proj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, XMMatrixInverse(nullptr, proj)); std::memcpy(v.invProj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, revProj); std::memcpy(v.lodProjReverseZ.data(), tmp.m, 64);
            v.cameraPosDouble = {16.0, 10.0, -24.0};
            v.viewport = {0, 0, float(W), float(H), 0, 1};
            v.fogColor = {0.04F, 0.08F, 0.16F};
            v.fogStart = 200.0F;
            v.fogEnd = 2000.0F;
            v.rightHanded = true;
            v.enableDepthCompare = hasSrvDepth || hwDsv;
            v.sceneDepthIsReverseZ = false;
            v.outputSrgbEncode = srgbOut;
            v.outputRadianceScale = radScale;
            v.flipHostTexturesY = flipY;
            v.useHostSkyFog = (hostColTex != nullptr);

            bool restored = false;
            HostFrameAttachments att{};
            att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
            att.rtvFormat = rtvFmt;
            att.submissionFence = f;
            att.hostSampleCount = samples;
            att.restoreContext = &restored;
            att.restoreBindings = [](ID3D12GraphicsCommandList*, void* ctx) noexcept {
                *static_cast<bool*>(ctx) = true;
            };
            if (hasSrvDepth) { att.sceneDepthSrv = depthSrvHandle; att.sceneDepthComputeReadable = true; }
            if (hwDsv) { att.hostDsv = dsvHandle; att.hostDsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT; }
            if (hostColTex) att.hostColorSrv = hostColSrvHandle;

            renderer.recordPass(gpu.list.Get(), v, att, V2PassOptions{}, gpu.queue.Get());
            if (samples > 1) {
                D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
                b.Transition = {colorTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
                gpu.list->ResourceBarrier(1, &b);
                gpu.list->ResolveSubresource(resolved.Get(), 0, colorTex.Get(), 0, rtvFmt);
            }
            gpu.runAndWait();
            renderer.collectCompleted(f);
            require(restored, "Host restoreBindings callback was not invoked");

            const auto bytes = readbackRgba(gpu, samples > 1 ? resolved.Get() : colorTex.Get(), W, H,
                                            samples > 1 ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_RENDER_TARGET, 4);
            std::size_t nonClear = 0;
            const std::array<std::uint8_t, 4> refBg{bytes[0], bytes[1], bytes[2], bytes[3]};
            for (std::size_t i = 0; i < W * H; ++i) {
                if (bytes[i * 4] != refBg[0] || bytes[i * 4 + 1] != refBg[1] || bytes[i * 4 + 2] != refBg[2]) {
                    ++nonClear;
                }
            }
            const auto st = renderer.lastFrameStats();
            require(st.drawnNodes == 3 && nonClear > 2000, "Mode failed to draw visible v2 terrain");
            std::cout << "PASS B3 " << label << " (drawnNodes=" << st.drawnNodes
                      << ", drawnPx=" << nonClear << ", restore=ok)\n";
        };

        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, false, true, 1.0F,
                "Classic 1x SRV Standard-Z");
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 2, false, true, false, true, 1.0F,
                "Classic 2x MSAA HW-DSV");

        // Classic 2x MSAA HW-DSV two-pass (clearDepthOnly + classicFogDistance):
        // All fixture geometry is within 0.72 * classicFogDistance (Pass 1 discards it);
        // Pass 2 (ClassicSkyRemainder) must fill the clear-sky right half while protecting foreground left half!
        {
            V2GpuRenderer msaaR(gpu.device.Get(), RenderMode::VanillaClassicDx12, 4ULL * 1024ULL * 1024ULL);
            msaaR.setWorldEpoch(1);
            msaaR.setStyleTable(fixture.styles);
            D3D12_CLEAR_VALUE clrC{};
            clrC.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            clrC.Color[0] = 0.04F; clrC.Color[1] = 0.08F; clrC.Color[2] = 0.16F; clrC.Color[3] = 1.0F;
            auto colorTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 2,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clrC);
            auto resolved = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr);
            D3D12_CLEAR_VALUE clrSkyD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
            clrSkyD.DepthStencil = {1.0F, 0};
            D3D12_CLEAR_VALUE clrFgD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
            clrFgD.DepthStencil = {0.5F, 0};
            auto skyDepthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 2,
                                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrSkyD);
            auto fgDepthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 2,
                                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrFgD);
            D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            ComPtr<ID3D12DescriptorHeap> rtvH, dsvH;
            check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "msaa2 rtvH");
            check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "msaa2 dsvH");
            gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());
            D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
            dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            const auto skyDsv = dsvH->GetCPUDescriptorHandleForHeapStart();
            auto fgDsv = skyDsv;
            fgDsv.ptr += gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            gpu.device->CreateDepthStencilView(skyDepthTex.Get(), &dsvd, skyDsv);
            gpu.device->CreateDepthStencilView(fgDepthTex.Get(), &dsvd, fgDsv);

            const float aspect = float(W) / float(H);
            const XMMATRIX proj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 0.1F, 4096.0F);
            const XMMATRIX revProj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 4096.0F, 0.1F);
            const XMMATRIX viewM = XMMatrixLookToRH(XMVectorZero(), XMVectorSet(0.08F, -0.26F, 1.0F, 0.0F), XMVectorSet(0, 1, 0, 0));
            FrameViewContext vM{};
            XMFLOAT4X4 tmp;
            XMStoreFloat4x4(&tmp, viewM); std::memcpy(vM.view.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, proj); std::memcpy(vM.proj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, XMMatrixInverse(nullptr, proj)); std::memcpy(vM.invProj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, revProj); std::memcpy(vM.lodProjReverseZ.data(), tmp.m, 64);
            vM.cameraPosDouble = {16.0, 10.0, -24.0};
            vM.viewport = {0, 0, float(W), float(H), 0, 1};
            vM.fogColor = {0.04F, 0.08F, 0.16F};
            vM.fogStart = 400.0F;
            vM.fogEnd = 2000.0F;
            vM.terrainRadius = 2048.0F;
            vM.clearDepthOnly = true;
            vM.classicFogDistance = 128.0F; // Entire fixture (< 92 blocks) discarded by Pass 1 -> Pass 2 MUST fill sky!
            vM.rightHanded = true;
            vM.outputSrgbEncode = true;
            vM.enableDepthCompare = true;

            const auto runMsaaCase = [&](D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle, float clearDepthVal, bool uploadNodes) {
                check(gpu.alloc->Reset(), "Reset msaa2 alloc");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset msaa2 list");
                const auto fM = gpu.nextFence + 1;
                if (uploadNodes) {
                    for (const auto& m : fixture.meshes) {
                        require(msaaR.upsertNode(gpu.list.Get(), 1, m, fM), "MSAA2 node upload failed");
                    }
                }
                gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrC.Color, 0, nullptr);
                gpu.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, clearDepthVal, 0, 0, nullptr);
                HostFrameAttachments attM{};
                attM.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
                attM.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
                attM.hostDsv = dsvHandle;
                attM.hostDsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                attM.hostSampleCount = 2;
                attM.submissionFence = fM;
                V2PassOptions oM{};
                oM.enableHiZ = true;
                oM.enableLodSelection = false;
                msaaR.recordPass(gpu.list.Get(), vM, attM, oM, gpu.queue.Get());
                D3D12_RESOURCE_BARRIER toRes{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
                toRes.Transition = {colorTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
                gpu.list->ResourceBarrier(1, &toRes);
                gpu.list->ResolveSubresource(resolved.Get(), 0, colorTex.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                std::swap(toRes.Transition.StateBefore, toRes.Transition.StateAfter);
                gpu.list->ResourceBarrier(1, &toRes);
                gpu.runAndWait();
                msaaR.collectCompleted(fM);
                const auto bytes = readbackRgba(gpu, resolved.Get(), W, H, D3D12_RESOURCE_STATE_RESOLVE_DEST, 4);
                const std::array<std::uint8_t, 4> bg{bytes[0], bytes[1], bytes[2], bytes[3]};
                std::size_t drawn = 0;
                for (std::size_t i = 0; i < W * H; ++i) {
                    if (bytes[i * 4] != bg[0] || bytes[i * 4 + 1] != bg[1] || bytes[i * 4 + 2] != bg[2]) ++drawn;
                }
                return drawn;
            };
            const auto skyFilled = runMsaaCase(skyDsv, 1.0F, true);
            const auto fgProtected = runMsaaCase(fgDsv, 0.5F, false);
            require(fgProtected == 0 && skyFilled == 41899,
                    "Classic 2x MSAA Pass 2 (ClassicSkyRemainder) must fill all 41899 clear-sky pixels while protecting foreground depth");
            std::cout << "PASS B3 Classic 2x MSAA ClassicSkyRemainder (fgProtected=0, skyFilled="
                      << skyFilled << ")\n";
        }
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, false, false, false, true, 1.0F,
                "Classic No-Depth Fallback");
        runMode(RenderMode::VanillaDeferredHdr, DXGI_FORMAT_R11G11B10_FLOAT, 1, true, false, false, false, 0.24F,
                "Vibrant Visuals Deferred HDR (R11G11B10F)");
        runMode(RenderMode::ArkeL1Composite, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, true, true, 1.0F,
                "Arke L1 Composite (FlipY + HostSky)");

        // ArkeShaderpack RGBA32F export ABI: verify (0,0) radius header, opaque/cutout material packing,
        // positive viewDepth, and BLUE-only negative water packing preserving submerged bed R/G/A!
        {
            V2GpuRenderer spRenderer(gpu.device.Get(), RenderMode::ArkeShaderpack, 4ULL * 1024ULL * 1024ULL);
            spRenderer.setWorldEpoch(1);
            spRenderer.setStyleTable(fixture.styles);

            D3D12_CLEAR_VALUE spClr{};
            spClr.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            auto spTarget = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &spClr);
            D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            ComPtr<ID3D12DescriptorHeap> spRtvH;
            check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&spRtvH)), "sp rtvH");
            gpu.device->CreateRenderTargetView(spTarget.Get(), nullptr, spRtvH->GetCPUDescriptorHandleForHeapStart());

            check(gpu.alloc->Reset(), "Reset sp alloc");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset sp list");
            const auto fSp = gpu.nextFence + 1;
            for (const auto& m : fixture.meshes) {
                require(spRenderer.upsertNode(gpu.list.Get(), 1, m, fSp), "ArkeShaderpack node upload failed");
            }

            const float aspect = float(W) / float(H);
            const XMMATRIX proj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 0.1F, 4096.0F);
            const XMMATRIX revProj = XMMatrixPerspectiveFovRH(XMConvertToRadians(65.0F), aspect, 4096.0F, 0.1F);
            const XMMATRIX viewM = XMMatrixLookToRH(XMVectorZero(), XMVectorSet(0.08F, -0.26F, 1.0F, 0.0F), XMVectorSet(0, 1, 0, 0));
            FrameViewContext vSp{};
            XMFLOAT4X4 tmp;
            XMStoreFloat4x4(&tmp, viewM); std::memcpy(vSp.view.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, proj); std::memcpy(vSp.proj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, XMMatrixInverse(nullptr, proj)); std::memcpy(vSp.invProj.data(), tmp.m, 64);
            XMStoreFloat4x4(&tmp, revProj); std::memcpy(vSp.lodProjReverseZ.data(), tmp.m, 64);
            vSp.cameraPosDouble = {16.0, 10.0, -24.0};
            vSp.viewport = {0, 0, float(W), float(H), 0, 1};
            vSp.terrainRadius = 2048.0F;
            vSp.rightHanded = true;
            vSp.enableDepthCompare = false;

            bool restoredSp = false;
            HostFrameAttachments attSp{};
            attSp.rtv = spRtvH->GetCPUDescriptorHandleForHeapStart();
            attSp.rtvFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
            attSp.shaderpackTarget = spTarget.Get();
            attSp.submissionFence = fSp;
            attSp.restoreBindings = [](ID3D12GraphicsCommandList*, void* ctx) noexcept {
                *static_cast<bool*>(ctx) = true;
            };
            attSp.restoreContext = &restoredSp;

            V2PassOptions oSp{};
            oSp.enableHiZ = true; // Must be skipped cleanly for ArkeShaderpack!
            oSp.enableLodSelection = false;
            spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(fSp);
            require(restoredSp, "ArkeShaderpack must invoke restoreBindings");
            require(spRenderer.lastFrameStats().drawnNodes == 3 && spRenderer.lastFrameStats().hiZCulled == 0,
                    "ArkeShaderpack must draw all 3 nodes with Hi-Z skipped");

            const auto raw = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
            std::vector<std::array<float, 4>> px(W * H);
            std::memcpy(px.data(), raw.data(), px.size() * sizeof(std::array<float, 4>));

            // 1) Header texel (0, 0) = (terrainRadius, 0, 0, 0)
            require(std::abs(px[0][0] - 2048.0F) < 1e-3F && px[0][1] == 0.0F && px[0][2] == 0.0F && px[0][3] == 0.0F,
                    "ArkeShaderpack header texel (0,0) must encode (terrainRadius, 0, 0, 0)");

            for (unsigned i = 1; i <= 3; ++i)
                require(px[i][3] <= -1024.0F && px[i][3] >= -1031.0F && px[i][2] >= 0,
                        "Arke direction rows must carry a signed projection marker and cannot be water");
            std::size_t opaquePx = 0, cutoutPx = 0, waterOverBedPx = 0;
            for (std::size_t i = 1; i < px.size(); ++i) {
                const auto [r, g, b, a] = px[i];
                if (b < 0.0F) {
                    const auto packedWater = static_cast<std::uint32_t>(-b);
                    require(-b > static_cast<float>(packedWater) && std::llround(-b) == packedWater,
                            "Surface skylight must preserve rounded and truncated water ABI reads");
                    const float waterDist = static_cast<float>(packedWater >> 10U) * 0.5F;
                    const std::uint32_t tint10 = packedWater & 0x3FFU;
                    require(waterDist > 0.5F && tint10 > 0U,
                            "ArkeShaderpack negative B water pixel must encode positive water distance and non-zero R3G4B3 tint");
                    if (a > 0.0F) {
                        require(r > 0.0F && waterDist <= a + 0.6F,
                                "ArkeShaderpack water pass must preserve submerged bed R/G/A and lie in front of bed");
                        ++waterOverBedPx;
                    }
                } else if (a > 0.0F) {
                    const auto rgb24 = static_cast<std::uint32_t>(std::llround(r));
                    const auto normLight = static_cast<std::uint32_t>(std::llround(g));
                    const auto matPack = static_cast<std::uint32_t>(std::llround(b));
                    const std::uint32_t mat = matPack & 0xFFU;
                    require(rgb24 <= 0xFFFFFFU && normLight <= 0xFFFFFFU && a > 1.0F && a < 256.0F,
                            "ArkeShaderpack surface pixel must pack valid 24-bit R/G and positive viewDepth A");
                    if (mat == 0U) ++opaquePx;
                    else if (mat == 1U) ++cutoutPx;
                }
            }
            if (!(opaquePx > 2000 && cutoutPx > 10 && waterOverBedPx > 50)) {
                throw std::runtime_error(std::format(
                    "ArkeShaderpack counts low: opaquePx={} cutoutPx={} waterOverBedPx={} header=({},{},{},{})",
                    opaquePx, cutoutPx, waterOverBedPx, px[0][0], px[0][1], px[0][2], px[0][3]));
            }
            std::cout << "PASS B3 ArkeShaderpack RGBA32F Export (header=" << px[0][0]
                      << ", opaquePx=" << opaquePx << ", cutoutPx=" << cutoutPx
                      << ", waterOverBedPx=" << waterOverBedPx << ", restore=ok)\n";
        }
    }
    gpu.checkDebugClean();
    std::cout << "PASS V2 B1/B2/B3 D3D12 Debug Layer clean (0 warnings/errors)\n";
    }
}

void testV2BridgeQueueAndFeedback() {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;

    const ColorLut colors;
    const auto fixture = makeJointV2FixtureScene(colors, 0x7777ULL);

    // 1) D3d12RenderBridge public v2 API contract (inactive/stale-epoch rejection & diagnostics).
    {
        D3d12RenderBridge bridge;
        bridge.setWorldEpoch(5);
        bridge.setV2Enabled(true);
        require(bridge.v2Enabled(), "setV2Enabled(true) must persist");
        V2PassOptions opts{};
        opts.subdividePxSq = 12.0F;
        opts.coarsenPxSq = 6.0F;
        bridge.setV2PassOptions(opts);
        require(bridge.v2PassOptions().subdividePxSq == 12.0F, "setV2PassOptions must persist");
        bridge.setV2StyleTable(fixture.styles);
        // Inactive bridge rejects uploads cleanly without blocking.
        require(!bridge.tryEnqueueV2Node(5, fixture.meshes[0]), "Inactive bridge must reject v2 upload");
        require(!bridge.removeV2Node(5, fixture.meshes[0].key), "Inactive bridge must reject v2 remove");
        // Verify exact WorldSessionConfig::NodeOutput / nodeRequests signature compatibility.
        const auto nodeOut = [&](std::int64_t ep, NodeKey k, const VoxelNode* n,
                                 const NodeNeighbors& nb, const ColorLut& lut) -> bool {
            return bridge.deliverV2VoxelNode(ep, k, n, nb, lut);
        };
        const auto nodeReq = [&](std::int64_t ep) -> std::vector<NodeKey> {
            return bridge.takeV2RequestedChildren(ep);
        };
        require(!nodeOut(5, fixture.meshes[0].key, nullptr, NodeNeighbors{}, colors),
                "Inactive deliverV2VoxelNode must reject cleanly");
        require(nodeReq(5).empty(), "Fresh takeV2RequestedChildren must be empty");
        require(bridge.takeV2PageRequests().empty(), "Fresh bridge must have no page-miss requests");
        const auto diag = bridge.diagnostics();
        require(diag.find("v2Nodes=0") != std::string::npos && diag.find("v2Pending=0") != std::string::npos,
                "diagnostics() must report v2 queue/node counters");
    }

    // 2) Full game-thread -> render-thread V2TransferQueue -> V2GpuRenderer -> GPU PageMissRequest loop!
    UINT adapterIdx = 0;
    GpuHarness gpu(adapterIdx);
    constexpr UINT W = 256, H = 256;

    V2TransferQueue queue;
    queue.setActive(true);
    queue.setEpoch(42);
    queue.setStyleTable(fixture.styles);
    V2PassOptions passOpts{};
    passOpts.enableHiZ = false;
    passOpts.enableLodSelection = true;
    passOpts.subdividePxSq = 4.0F;
    passOpts.coarsenPxSq = 2.0F;
    queue.setPassOptions(passOpts);

    // Prepare LOD1 parent + 4 partial children (octants 0..3) and a transient node that gets coalesced to removal.
    NodeQuadMesh parentMesh = fixture.meshes[1];
    parentMesh.key = {0x7777ULL, 0, 1, 0, 0, 0};
    parentMesh.childMask = 0xFFU;
    const NodeKey transientKey{0x7777ULL, 0, 0, 99, 0, 99};

    // Game-thread producer: queues style/nodes from a separate thread, verifies coalescing and stale-epoch rejection.
    std::jthread producer([&](std::stop_token st) {
        require(!queue.tryEnqueueNode(41, parentMesh), "Stale epoch must be rejected");
        require(queue.enqueueNode(42, parentMesh, st), "Enqueue LOD1 parent");
        NodeQuadMesh transient = fixture.meshes[0];
        transient.key = transientKey;
        require(queue.tryEnqueueNode(42, transient), "Enqueue transient node");
        require(queue.removeNode(42, transientKey), "Coalesce transient node to removal");
        for (std::uint8_t oct = 0; oct < 4; ++oct) {
            NodeQuadMesh kid = fixture.meshes[1];
            kid.key = childOf(parentMesh.key, oct);
            kid.childMask = 0;
            require(queue.tryEnqueueNode(42, std::move(kid)), "Enqueue partial LOD0 child");
        }
    });
    producer.join();
    // 1 parent + 1 coalesced transient removal + 4 children = 6 pending items.
    require(queue.pendingCount() == 6, "Trailing single-key edit must coalesce cleanly");

    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
    D3D12_CLEAR_VALUE clr{};
    clr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    clr.Color[0] = 0.05F; clr.Color[1] = 0.1F; clr.Color[2] = 0.2F; clr.Color[3] = 1.0F;
    auto colorTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clr);
    D3D12_DESCRIPTOR_HEAP_DESC rtvHd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> rtvH;
    check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvH)), "v2q rtvH");
    gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());

    const float aspect = float(W) / float(H);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(65.0F), aspect, 0.1F, 4096.0F);
    const XMMATRIX revProj = XMMatrixPerspectiveFovLH(XMConvertToRadians(65.0F), aspect, 4096.0F, 0.1F);
    const XMMATRIX viewM = XMMatrixLookToLH(XMVectorZero(), XMVectorSet(0.0F, -0.15F, 1.0F, 0.0F), XMVectorSet(0, 1, 0, 0));
    FrameViewContext v{};
    XMFLOAT4X4 tmp;
    XMStoreFloat4x4(&tmp, viewM); std::memcpy(v.view.data(), tmp.m, 64);
    XMStoreFloat4x4(&tmp, proj); std::memcpy(v.proj.data(), tmp.m, 64);
    XMStoreFloat4x4(&tmp, XMMatrixInverse(nullptr, proj)); std::memcpy(v.invProj.data(), tmp.m, 64);
    XMStoreFloat4x4(&tmp, revProj); std::memcpy(v.lodProjReverseZ.data(), tmp.m, 64);
    v.cameraPosDouble = {32.0, 24.0, -30.0};
    v.viewport = {0, 0, float(W), float(H), 0, 1};
    v.fogColor = {0.05F, 0.1F, 0.2F};
    v.fogStart = 400.0F;
    v.fogEnd = 2000.0F;
    v.rightHanded = false;
    v.outputSrgbEncode = true;
    v.enableDepthCompare = false;

    std::uint64_t appliedGen = 0, appliedStyleRev = 0, appliedAtlasRev = 0;
    std::uint64_t completedFence = 0;
    const auto renderFrame = [&](std::int64_t epoch) {
        check(gpu.alloc->Reset(), "Reset v2q alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset v2q list");
        const auto nextFence = gpu.nextFence + 1;
        const auto opts = queue.consumeToRenderer(
            gpu.list.Get(), renderer, epoch, completedFence, nextFence,
            appliedGen, appliedStyleRev, appliedAtlasRev, gpu.queue.Get());
        HostFrameAttachments att{};
        att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        att.submissionFence = nextFence;
        gpu.list->ClearRenderTargetView(att.rtv, clr.Color, 0, nullptr);
        if (renderer.residentNodeCount() > 0) {
            renderer.recordPass(gpu.list.Get(), v, att, opts, gpu.queue.Get());
        }
        gpu.runAndWait();
        completedFence = nextFence;
    };

    // Frame 1: consumes parent + 4 partial children, submits GPU select/draw.
    renderFrame(42);
    require(queue.uploadedNodeCount(42) == 5 && queue.pendingCount() == 0,
            "Render thread must consume parent + 4 children and ignore coalesced transient");
    // Frame 2: collects Frame 1 readback and publishes GPU PageMissRequest back to game thread!
    renderFrame(42);
    // Stale epoch query must NOT drain epoch 42's requests!
    require(queue.takeRequestedChildren(41).empty(), "Stale epoch takeRequestedChildren must return empty");
    const auto missingKids = queue.takeRequestedChildren(42);
    require(missingKids.size() == 4, "takeRequestedChildren(42) must expand 0xF0 into 4 exact child NodeKeys");
    for (std::uint8_t oct = 4; oct < 8; ++oct) {
        require(missingKids[oct - 4] == childOf(parentMesh.key, oct),
                "Expanded child NodeKey must match parent octant 4..7");
    }
    require(queue.takePageRequests().empty(), "takeRequestedChildren() must drain requests once");

    // Game thread responds to GPU page-miss by enqueueing remaining 4 children as an atomic batch!
    std::vector<V2NodeUpdate> missingBatch;
    for (std::uint8_t oct = 4; oct < 8; ++oct) {
        NodeQuadMesh kid = fixture.meshes[1];
        kid.key = childOf(parentMesh.key, oct);
        kid.childMask = 0;
        missingBatch.push_back({kid.key, std::move(kid)});
    }
    require(queue.enqueueBatch(42, std::move(missingBatch)), "Atomic batch enqueue of missing children");
    renderFrame(42); // Uploads 4 missing children & draws all 8 children
    renderFrame(42); // Collects completed stats
    const auto stComplete = queue.frameStats();
    require(stComplete.drawnNodes == 8 && stComplete.lodSkipped == 1 && queue.takePageRequests().empty(),
            "Atomic batch upload must resolve PageMissRequest with 8 children drawn and 0 remaining misses");

    // Epoch switch (42 -> 43): immediately discards stale queues/requests and clears GPU nodes on next frame.
    queue.setEpoch(43);
    require(queue.uploadedNodeCount(43) == 0 && queue.takePageRequests().empty(),
            "Epoch switch must invalidate old uploaded counts and stale feedback immediately");
    require(!queue.tryEnqueueNode(42, parentMesh), "Old epoch upload must be rejected after switch");
    renderFrame(43);
    require(renderer.residentNodeCount() == 0 && renderer.worldEpoch() == 43,
            "Render thread must clear GPU resident nodes on epoch bump");

    // 3) Verify Classic & invalid compute-SRV skip Hi-Z, while Deferred HDR with valid 1x compute SRV runs Hi-Z,
    //    and verify liveRadiusBlocks / maxRadiusBlocks + far clip plane up to 4096 chunks (65536 blocks).
    {
        D3D12_CLEAR_VALUE clrD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
        clrD.DepthStencil = {0.05F, 0};
        auto closeDepth = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 1,
                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrD);
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC srvHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> dsvH, srvH;
        check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvH)), "hizskip dsvH");
        check(gpu.device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvH)), "hizskip srvH");
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{}; dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        gpu.device->CreateDepthStencilView(closeDepth.Get(), &dsvd, dsvH->GetCPUDescriptorHandleForHeapStart());
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{}; srvd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
        gpu.device->CreateShaderResourceView(closeDepth.Get(), &srvd, srvH->GetCPUDescriptorHandleForHeapStart());

        check(gpu.alloc->Reset(), "Reset hizskip init alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset hizskip init list");
        gpu.list->ClearDepthStencilView(dsvH->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.05F, 0, 0, nullptr);
        D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
        b.Transition = {closeDepth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        gpu.list->ResourceBarrier(1, &b);
        gpu.runAndWait();

        const auto runHiZGuardCheck = [&](RenderMode mode, bool computeReadable, std::uint32_t expectedCulled, const char* msg) {
            V2GpuRenderer r(gpu.device.Get(), mode, 4ULL * 1024ULL * 1024ULL);
            r.setWorldEpoch(1);
            r.setStyleTable(fixture.styles);
            check(gpu.alloc->Reset(), "Reset guard alloc");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset guard list");
            const auto f = gpu.nextFence + 1;
            require(r.upsertNode(gpu.list.Get(), 1, fixture.meshes[1], f), "Upload guard node");
            HostFrameAttachments att{};
            att.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
            att.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            att.sceneDepthSrv = srvH->GetCPUDescriptorHandleForHeapStart();
            att.sceneDepthComputeReadable = computeReadable;
            att.hostSampleCount = 1;
            att.submissionFence = f;
            V2PassOptions o{};
            o.enableHiZ = true;
            o.useHostDepthForHiZ = true;
            o.enableLodSelection = false;
            auto vCheck = v;
            vCheck.cameraPosDouble = {16.0, 10.0, -32.0};
            vCheck.enableDepthCompare = true;
            r.recordPass(gpu.list.Get(), vCheck, att, o, gpu.queue.Get());
            gpu.runAndWait();
            r.collectCompleted(f);
            require(r.lastFrameStats().hiZCulled == expectedCulled, msg);
        };
        runHiZGuardCheck(RenderMode::VanillaClassicDx12, true, 0, "Classic mode must always skip compute Hi-Z");
        runHiZGuardCheck(RenderMode::VanillaDeferredHdr, false, 0, "Non-compute-readable SRV depth must skip Hi-Z");
        runHiZGuardCheck(RenderMode::VanillaDeferredHdr, true, 1, "Deferred HDR with valid 1x compute SRV must run Hi-Z");

        // Verify extreme render distance (4096 chunks = 65536 blocks) far-clip & radius culling.
        V2GpuRenderer rFar(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
        rFar.setWorldEpoch(1);
        rFar.setStyleTable(fixture.styles);
        NodeQuadMesh farNode = fixture.meshes[1];
        // LOD 7 node (size = 32 * 128 = 4096 blocks), placed at z = 40960 blocks (2560 chunks away).
        farNode.key = {0x7777ULL, 0, 7, 0, 0, 10};
        farNode.childMask = 0;
        check(gpu.alloc->Reset(), "Reset far alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset far list");
        const auto fFar1 = gpu.nextFence + 1;
        require(rFar.upsertNode(gpu.list.Get(), 1, farNode, fFar1), "Upload 2560-chunk distant LOD7 node");
        auto vFar = v;
        const XMMATRIX farRevProj = XMMatrixPerspectiveFovLH(XMConvertToRadians(65.0F), aspect, 99328.0F, 1.0F);
        XMStoreFloat4x4(&tmp, farRevProj); std::memcpy(vFar.lodProjReverseZ.data(), tmp.m, 64);
        vFar.cameraPosDouble = {2048.0, 200.0, 0.0};
        HostFrameAttachments attFar{};
        attFar.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        attFar.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        attFar.submissionFence = fFar1;
        V2PassOptions oWide{}; oWide.enableHiZ = false; oWide.enableLodSelection = false; oWide.maxRadiusBlocks = 65536.0F;
        rFar.recordPass(gpu.list.Get(), vFar, attFar, oWide, gpu.queue.Get());
        gpu.runAndWait();
        rFar.collectCompleted(fFar1);
        require(rFar.lastFrameStats().drawnNodes == 1, "Node at 2560 chunks must draw with 4096-chunk radius & extended far plane");

        check(gpu.alloc->Reset(), "Reset far2 alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset far2 list");
        const auto fFar2 = gpu.nextFence + 1;
        attFar.submissionFence = fFar2;
        V2PassOptions oTight = oWide; oTight.maxRadiusBlocks = 2048.0F;
        rFar.recordPass(gpu.list.Get(), vFar, attFar, oTight, gpu.queue.Get());
        gpu.runAndWait();
        rFar.collectCompleted(fFar2);
        require(rFar.lastFrameStats().drawnNodes == 0 && rFar.lastFrameStats().frustumCulled == 1,
                "Node beyond liveRadiusBlocks must be culled by GPU maxRadiusBlocks");
    }

    // 4) Budget-exhausted replacement failure must keep old revision live, unretired, and pixel-identical!
    {
        constexpr std::uint64_t kCapBytes = 4ULL * 1024ULL * 1024ULL; // 4 MiB = 524,288 quads
        V2GpuRenderer rCap(gpu.device.Get(), RenderMode::StandaloneViewer, kCapBytes);
        rCap.setWorldEpoch(77);
        rCap.setStyleTable(fixture.styles);
        // Pin simulated budget to 4 MiB so poolTargetBytes == 4 MiB and growMegaBuffer cannot expand.
        rCap.setSimulatedBudgetBytes(kCapBytes);
        rCap.refreshBudget();

        NodeQuadMesh rev1 = fixture.meshes[1];
        rev1.revision = 1;
        const std::uint64_t rev1Bytes = rev1.totalQuads() * sizeof(CompactQuad);

        auto vCap = v;
        vCap.cameraPosDouble = {16.0, 12.0, -24.0};
        V2PassOptions oCap{};
        oCap.enableHiZ = false;
        oCap.enableLodSelection = false;

        // Upload rev1 and capture baseline pixels.
        check(gpu.alloc->Reset(), "Reset cap1 alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset cap1 list");
        const auto fCap1 = gpu.nextFence + 1;
        require(rCap.upsertNode(gpu.list.Get(), 77, rev1, fCap1), "Upload rev1 into capped pool");
        HostFrameAttachments attCap{};
        attCap.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
        attCap.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        attCap.submissionFence = fCap1;
        gpu.list->ClearRenderTargetView(attCap.rtv, clr.Color, 0, nullptr);
        rCap.recordPass(gpu.list.Get(), vCap, attCap, oCap, gpu.queue.Get());
        gpu.runAndWait();
        rCap.collectCompleted(fCap1);
        const auto pxRev1 = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 4);
        require(rCap.lastFrameStats().drawnNodes == 1, "Baseline rev1 must draw");

        // Fill remaining 4 MiB pool with offscreen filler nodes (behind camera so frustum-culled) until < 1024 quads remain.
        NodeQuadMesh fillerTemplate;
        fillerTemplate.channels[0].assign(16384, rev1.channels[0][0]); // 16384 quads = 128 KiB per filler
        fillerTemplate.minCell = {0, 0, 0};
        fillerTemplate.maxCell = {32, 32, 32};
        fillerTemplate.revision = 1;
        check(gpu.alloc->Reset(), "Reset capFill alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset capFill list");
        const auto fFill = gpu.nextFence + 1;
        std::int32_t fillerId = 0;
        while (rCap.megaBufferStats().capacityBytes - rCap.megaBufferStats().liveUsedBytes >= 16384ULL * sizeof(CompactQuad)) {
            NodeQuadMesh fNode = fillerTemplate;
            fNode.key = {0x7777ULL, 0, 0, fillerId++, 0, -500}; // far behind camera
            require(rCap.upsertNode(gpu.list.Get(), 77, fNode, fFill), "Fill capped Mega-Buffer");
        }
        gpu.runAndWait();
        rCap.collectCompleted(fFill);
        const auto statsBeforeFail = rCap.megaBufferStats();
        require(statsBeforeFail.pendingRecycleBytes == 0 && statsBeforeFail.capacityBytes == kCapBytes,
                "Capped pool should be nearly full at 4 MiB with 0 pending recycle bytes");

        // Build a larger rev2 mesh for the SAME key that exceeds remaining free space -> replacement MUST fail!
        NodeQuadMesh rev2 = rev1;
        rev2.revision = 2;
        rev2.channels[0].resize(32768, rev1.channels[0][0]); // 256 KiB > remaining free space
        check(gpu.alloc->Reset(), "Reset capFail alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset capFail list");
        const auto fFail = gpu.nextFence + 1;
        require(!rCap.upsertNode(gpu.list.Get(), 77, rev2, fFail),
                "Oversized rev2 replacement must fail when Mega-Buffer cannot grow under budget");
        V2TransferQueue queue;
        queue.setEpoch(77);
        queue.setActive(true);
        queue.setEnabled(true);
        auto generation = queue.generation();
        std::uint64_t styleRevision{}, atlasRevision{};
        require(queue.tryEnqueueNode(77, rev2), "Queue rejected the replacement before recording");
        (void)queue.consumeToRenderer(gpu.list.Get(), rCap, 77, fFill, fFail,
                                      generation, styleRevision, atlasRevision, gpu.queue.Get());
        require(queue.pendingCount() == 1, "GPU budget rejection lost the pending replacement");

        // Old rev1 allocation MUST NOT be retired or altered!
        const auto statsAfterFail = rCap.megaBufferStats();
        require(statsAfterFail.pendingRecycleBytes == 0 &&
                statsAfterFail.liveUsedBytes == statsBeforeFail.liveUsedBytes &&
                statsAfterFail.residentQuads == statsBeforeFail.residentQuads &&
                statsAfterFail.residentNodes == statsBeforeFail.residentNodes,
                "Failed replacement must leave old revision allocation unretired and accounting untouched");

        // Complete fence & render again: old rev1 must still draw pixel-identically with 0 corruption!
        attCap.submissionFence = fFail;
        gpu.list->ClearRenderTargetView(attCap.rtv, clr.Color, 0, nullptr);
        rCap.recordPass(gpu.list.Get(), vCap, attCap, oCap, gpu.queue.Get());
        gpu.runAndWait();
        rCap.collectCompleted(fFail);
        const auto pxAfterFail = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 4);
        require(rCap.lastFrameStats().drawnNodes == 1 && pxAfterFail == pxRev1,
                "Old rev1 must continue rendering pixel-identically after failed rev2 replacement and fence recycle");

        // Once budget recovers, rev2 replacement succeeds and cleanly retires/recycles rev1's span!
        rCap.setSimulatedBudgetBytes(64ULL * 1024ULL * 1024ULL);
        rCap.refreshBudget();
        check(gpu.alloc->Reset(), "Reset capRecover alloc");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset capRecover list");
        const auto fRec = gpu.nextFence + 1;
        (void)queue.consumeToRenderer(gpu.list.Get(), rCap, 77, fFail, fRec,
                                      generation, styleRevision, atlasRevision, gpu.queue.Get());
        require(queue.pendingCount() == 0, "Replacement did not drain after GPU budget recovery");
        require(rCap.megaBufferStats().pendingRecycleBytes == rev1Bytes,
                "Successful rev2 replacement must retire exact rev1 span");
        gpu.runAndWait();
        rCap.collectCompleted(fRec);
        require(rCap.megaBufferStats().pendingRecycleBytes == 0 &&
                rCap.megaBufferStats().recycledBytesTotal == rev1Bytes,
                "Completed fence must recycle retired rev1 span after successful replacement");
    }

    gpu.checkDebugClean();
    std::cout << "PASS V2 Bridge TransferQueue (multithread enqueue, coalescing, atomic batch, child-key expansion, Classic/SRV Hi-Z guard, 4096-chunk radius/far-clip, failed-replacement old-rev preservation, epoch barrier)\n";
}

int main() {
    try {
        testTrackerLifetime();
        testSplicePlannerAllModes();
        testV2B1B2B3();
        testV2BridgeQueueAndFeedback();
        D3d12RenderBridge bridge;
        auto settings = bridge.settings();
        settings.hdrRadianceScale = 0.38F;
        settings.lodFogEnd = 3100.0F;
        bridge.updateSettings(settings);
        require(bridge.settings().hdrRadianceScale == 0.38F && bridge.settings().lodFogEnd == 3100.0F,"Settings not applied");
        try { settings.lodFogEnd = 0; bridge.updateSettings(settings); } catch (const std::invalid_argument&) {}
        require(bridge.settings().lodFogEnd == 3100.0F,"Invalid reload replaced previous settings");
        std::cout << "PASS updateSettings and invalid reload rollback\n";
        UINT nextAdapter = 0;
        do { testGpuRhWindingAndOcclusion(nextAdapter); } while (nextAdapter != UINT_MAX);
        std::cout << "PASS forced WARP fallback\n";
        std::cout << "rd_bridge_live_tests: all suites passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
