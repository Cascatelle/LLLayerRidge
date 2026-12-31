#include "horizon/lod_core/color_lut.hpp"
#include "lod_core/src/model_bakery.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"
#include "rd_bridge/live/splice_planner.hpp"
#include "rd_bridge/live/clear_depth_probe.hpp"
#include "rd_bridge/live/metadata_budget.hpp"
#include "rd_bridge/live/lod_projection.hpp"
#include "lod_render_d3d12/src/geometry_path.hpp"
#include "lod_render_d3d12/src/history_projection.hpp"
#include "rd_bridge/live/voxy_camera_history.hpp"
#include "rd_bridge/probe/hook_activity.hpp"
#include "rd_bridge/probe/hook_filter.hpp"
#include <thread>
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/live/v2_transfer_queue.hpp"
#include "rd_bridge/live/arke_frame.hpp"
#include "rd_bridge/live/arke_state.hpp"

#include "mc_adapter/v26_60_9/client_config.hpp"
#include "mc_adapter/v26_60_9/native_distance_fog.hpp"
#include "mc_adapter/v26_60_9/hud_diagnostics.hpp"
#include <nlohmann/json.hpp>
#include <fstream>
#include <DirectXMath.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <optional>
#include <numeric>
#include <set>
#include <source_location>
#include <stdexcept>
#include <vector>

namespace horizon::render::v2::detail {
[[nodiscard]] bool realNodeBlocksPrediction(lod::v2::NodeKey predicted, lod::v2::NodeKey real) noexcept;
}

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

void testVoxyCameraHistory() {
    VoxyCameraHistory history;
    for (unsigned p=8; p<=12; ++p) {
        auto c = std::make_shared<CameraState>();
        c->view = storeMatrix(XMMatrixRotationY(0.15F*float(p-8)));
        c->proj[0] = c->proj[5] = 1;
        history.record(p,c);
        history.samples[p % history.samples.size()].serial = 300+p;
    }
    const auto feedback = [&](unsigned serial, unsigned matched) {
        const auto& m = history.at(matched,0)->clear->view;
        return horizon::render::v2::VoxyCameraFeedback{serial,{-m[2],-m[6],-m[10]},{1.001F,1}};
    };
    require(history.select(12,history.lag)->present == 11, "Legacy timing starts with the measured Arke lag");
    history.observe(13,feedback(312,10));
    require(history.lag == 2 && history.focalScale[0] == 1.001F, "Delayed GPU feedback selects the matching present");
    history.observe(14,feedback(311,11));
    require(history.lag == 0, "A genuine same-present camera can be selected");
    auto intermediate = feedback(310,9);
    intermediate.forward = {0,1,0};
    history.observe(15,intermediate);
    require(history.lag == 0 && history.uncertainUntil == 17, "An unobserved intermediate pose requires guard, not a phase change");
    require(history.select(15,1)->present == 12 && !history.select(18,1), "A skipped present falls back only to fresh history");
    history = {};
    require(!history.select(12,1), "Pack, world and F9 resets discard all pose candidates");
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

    {
        const auto worldDepth = fakeAtt(0x3400, 31, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, W, H);
        const auto worldColor = fakeAtt(0x3500, 32, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W, H);
        const auto uiDepth = fakeAtt(0x3600, 33, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, W, H, 2);
        auto final = worldColor;
        final.identity = 34;
        final.samples = 2;
        std::array<CommandListSummary, 6> frame{};
        auto& clear = frame[0].passes.emplace_back();
        clear.depth = worldDepth; clear.clearDepth = 1.0F;
        auto& terrain = frame[1].passes.emplace_back();
        terrain.depth = worldDepth; terrain.draws = 74; terrain.hasDepthBinding = true;
        auto& color = frame[2].passes.emplace_back();
        color = terrain; color.colors[0] = worldColor; color.colorCount = 1;
        frame[3].resolvedHdrWidth = W; frame[3].resolvedHdrHeight = H;
        auto& resolve = frame[4].passes.emplace_back();
        resolve.colors[0] = final; resolve.colorCount = 1; resolve.depth = uiDepth;
        resolve.hasDepthBinding = true; resolve.draws = 1;
        frame[5].passes.push_back(resolve);
        const std::array<const CommandListSummary*,6> lists{&frame[0],&frame[1],&frame[2],&frame[3],&frame[4],&frame[5]};
        const auto match = [&] { return planSplice({lists,swap,0},W,H,true,false,true); };
        const auto plan = match();
        require(plan && plan->mode == RenderMode::VanillaRayTracedComposite && plan->insertBeforeIndex == 5 &&
            plan->depthTarget.identity == worldDepth.identity && !plan->useHardwareDepthTest,
            "DXR must preserve primary scene depth and composite before HUD");
        for (auto* pass : {&clear,&terrain,&color}) { pass->depth.width /= 2; pass->depth.height /= 2; }
        color.colors[0].width /= 2; color.colors[0].height /= 2;
        require(match().has_value(), "DXR must accept the matching scaled scene depth");
        frame[3].resolvedHdrWidth = 0;
        require(!match(), "Missing ray output must not match a UI resolve");
        frame[3].resolvedHdrWidth = W;
        clear.clearDepth = 0.0F;
        require(!match(), "Reverse-Z must not be interpreted as clear at one");
        clear.clearDepth = 1.0F;
        frame[3].endStates[worldDepth.identity] = std::nullopt;
        require(!match(), "DXR must reject incomplete world depth transitions");
        frame[3].endStates.clear();
        require(match().has_value(), "DXR must recover when depth transitions are known again");
        const std::array<const CommandListSummary*,7> unknown{
            &frame[0], &frame[1], &frame[2], &frame[3], nullptr, &frame[4], &frame[5]};
        require(!planSplice({unknown,swap,0},W,H,true,false,true),
                "Unobserved command lists must not be treated as state-preserving");
        CommandListSummary hud{};
        const std::array<const CommandListSummary*,8> trailingUnknown{
            &frame[0], &frame[1], &frame[2], &frame[3], &frame[4], &frame[5], &hud, nullptr};
        const auto baseline = match();
        const auto withTrailingUnknown = planSplice({trailingUnknown,swap,0},W,H,true,false,true);
        require(baseline && withTrailingUnknown && withTrailingUnknown->insertBeforeIndex == baseline->insertBeforeIndex,
                "Unobserved trailing lists must not invalidate an earlier proven DXR boundary");
        auto adjacentUnknown = trailingUnknown;
        adjacentUnknown[baseline->insertBeforeIndex] = nullptr;
        require(!planSplice({adjacentUnknown,swap,0},W,H,true,false,true),
                "Unobserved command list adjacent to the splice must still block injection");
    }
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
        require(!plan, "Unadapted Arke must not receive an unshaded late composite");
        const auto fallback = planSplice({lists, swap, 0}, W, H, true, true);
        require(fallback && fallback->mode == RenderMode::ArkeL1Composite && fallback->insertBeforeIndex == 2 &&
                    fallback->hostSkyColor && fallback->hostSkyColor->identity == arkeFinal.identity,
                "Opted-in unadapted pack must composite after Arke with its readable sky");
        require(!planSplice({lists, swap, 0}, W, H, false), "Strict mode must also reject late Arke composition");

        auto input = fakeAtt(0x3020, 4, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                             W, H, 1, AttachmentName::Colortex15Main);
        clArke.shaderpackInput = input;
        auto planned = [&] { return planSplice({lists, swap, 0}, W, H); };
        const auto producer = planned();
        require(producer && producer->mode == RenderMode::ArkeShaderpack && producer->insertBeforeIndex == 1 &&
            producer->colorTarget.identity == input.identity,
            "Pack terrain must be prepared before the consuming Arke command list");
        const auto strictProducer = planSplice({lists, swap, 0}, W, H, false);
        require(strictProducer && strictProducer->mode == RenderMode::ArkeShaderpack,
                "Strict mode must retain the matched shaderpack producer");
        clArke.shaderpackInput->name = AttachmentName::Colortex16Main;
        const auto alternate = planned();
        require(alternate && alternate->mode == RenderMode::ArkeShaderpack && alternate->insertBeforeIndex == 1 &&
                    alternate->colorTarget.name == AttachmentName::Colortex16Main,
                "Alternate marked attachment must preserve the early producer contract");
        clArke.shaderpackInput->name = AttachmentName::Colortex17Main;
        require(!planned(), "A lone Voxy opaque marker cannot claim the legacy producer");
        auto front = fakeAtt(0x3030, 5, input.format, input.viewFormat, W, H, 1, AttachmentName::Colortex18Main);
        clArke.shaderpackTranslucent = front;
        const auto pair = planned();
        require(pair && pair->mode == RenderMode::ArkeShaderpack && pair->insertBeforeIndex == 1 &&
                pair->colorTarget.name == AttachmentName::Colortex17Main, "Both marked Voxy inputs bind before Arke");
        clArke.passes = {pTerrain, pBlit}; // iterationRP presents directly to the swap chain.
        const auto direct = planned();
        require(direct && direct->mode == RenderMode::ArkeShaderpack && direct->insertBeforeIndex == 1,
                "Paired Voxy targets identify direct presentation without an intermediate final");
        clArke.shaderpackInput->name = AttachmentName::Colortex15Main;
        require(!planned(), "A legacy marker alone cannot identify a direct presentation producer");
        clArke.shaderpackInput->name = AttachmentName::Colortex17Main;
        clArke.passes = {pTerrain, pFinal, pBlit};
        clArke.shaderpackTranslucent->identity = input.identity;
        require(!planned(), "Opaque and transparent Voxy inputs must be distinct");
        clArke.shaderpackTranslucent->identity = front.identity;
        clArke.shaderpackTranslucent->width /= 2;
        require(!planned(), "Reject mismatched Voxy extents");
        clArke.shaderpackTranslucent.reset();
        clArke.shaderpackInput->name = AttachmentName::Other;
        require(!planned(), "Unrecognized attachment must not be used for shaderpack terrain");
        clArke.shaderpackInput->name = AttachmentName::Colortex16Main;
        clArke.shaderpackInput->width /= 2;
        require(!planned(), "Scaled pack input must not fall back to a late composite");
        require(!planSplice({lists, swap, 0}, W, H, true, true),
                "An incompatible marked input must not draw an extra late composite");
        clArke.shaderpackInput = input;
        clArke.shaderpackInput->viewFormat = DXGI_FORMAT_R32_FLOAT;
        require(!planned(), "Incompatible pack input must not fall back to a late composite");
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
        auto terrainCamera = std::make_shared<CameraState>();
        terrainCamera->qpc = 100;
        pGb.camera = terrainCamera;
        auto laterCamera = std::make_shared<CameraState>();
        laterCamera->qpc = 110;
        auto unrelated = pGb;
        unrelated.depth.identity += 1;
        unrelated.camera = laterCamera;
        clGb.passes = {pGb, unrelated};
        clGb.endStates[dsv.identity] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        PassSummary pLit{};
        pLit.colors[0] = hdr; pLit.colorCount = 1; pLit.depth = dsv; pLit.hasDepthBinding = true; pLit.draws = 1;
        pLit.depth.depthReadOnly = true;
        pLit.camera = laterCamera;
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
        require(!planSplice({lists, swap, 0}, W, H, false), "Strict mode must reject late HDR composition");
        require(plan->insertBeforeIndex == 3, "Deferred splice must insert right after Sky and before Clouds");
        require(plan->depthCamera == terrainCamera,
                "Deferred splice must use the selected GBuffer camera, not another DSV or the later lighting camera");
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
        require(!planSplice({lists, swap, 0}, W, H, false), "Strict mode must reject Classic late composition");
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
    require(!plan, "Re-enabled unadapted Arke must not receive late composition");
    std::cout << "PASS splice_planner (Arke ON -> VanillaDeferredHdr -> VanillaClassicMSAA -> Arke ON)\n";
}

bool forceWarp() {
    return GetEnvironmentVariableW(L"HORIZON_FORCE_WARP", nullptr, 0) != 0;
}

ComPtr<IDXGIAdapter> warpAdapter(IDXGIFactory4* factory) {
    ComPtr<IDXGIAdapter> adapter;
    check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
    return adapter;
}

struct GpuHarness {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    std::uint64_t nextFence{};
    bool software{};

    explicit GpuHarness(UINT& nextAdapter) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        if (GetEnvironmentVariableW(L"LLLAYER_MESH_INDIRECT", nullptr, 0) &&
            GetEnvironmentVariableW(L"LLLAYER_MESH_GBV", nullptr, 0)) {
            ComPtr<ID3D12Debug1> validation;
            check(D3D12GetDebugInterface(IID_PPV_ARGS(&validation)), "GPU validation interface");
            validation->SetEnableGPUBasedValidation(TRUE);
        }
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        if (forceWarp()) nextAdapter = UINT_MAX;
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
            software = true;
            std::cout << "Testing adapter: WARP\n";
            const auto warp = warpAdapter(factory.Get());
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

    std::uint64_t runAndWait(std::source_location caller = std::source_location::current()) {
        check(list->Close(), "Close");
        ID3D12CommandList* l[]{list.Get()};
        queue->ExecuteCommandLists(1, l);
        const auto v = ++nextFence;
        check(queue->Signal(fence.Get(), v), "Signal");
        if (fence->GetCompletedValue() < v) {
            check(fence->SetEventOnCompletion(v, event), "SetEventOnCompletion");
            // WARP compiles and runs large passes on the CPU, including the first-use shader cost.
            const DWORD timeoutMs = software ? 90'000 : 15'000;
            if (WaitForSingleObject(event, timeoutMs) != WAIT_OBJECT_0) {
                // A timed-out submission still owns its resources. Drain it before the
                // test unwinds, so the debug layer reports the original timeout.
                check(fence->SetEventOnCompletion(v, nullptr), "Drain timed-out submission");
                throw std::runtime_error(std::format("Fence {} timeout at {}:{}", v, caller.function_name(), caller.line()));
            }
        }
        check(device->GetDeviceRemovedReason(), "DeviceRemovedReason");
        return v;
    }

    // Draw the near half of the synthetic scene. A second rectangle clear with a
    // different depth would itself violate the resource's optimized clear value.
    auto drawOccluder(D3D12_CPU_DESCRIPTOR_HANDLE dsv, UINT w, UINT h, UINT samples,
                      std::optional<float> recessedDepth = {}, UINT sampleMask = UINT_MAX,
                      DXGI_FORMAT depthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT) {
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
        desc.DSVFormat = depthFormat;
        desc.SampleMask = sampleMask;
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
        std::cout << "PASS D3D12 Debug Layer warnings=0 errors=0\n";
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

void testArkeHostState(GpuHarness& gpu) {
    using namespace arke_state;
    constexpr UINT size = 8;
    constexpr auto colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto depthFormat = DXGI_FORMAT_D32_FLOAT;
    const D3D12_CLEAR_VALUE colorClear{colorFormat};
    const D3D12_CLEAR_VALUE depthClear{depthFormat, {.DepthStencil = {1.0F, 0}}};
    std::array<ComPtr<ID3D12Resource>, 2> colors;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
    check(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)), "Host shadow RTV heap");
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    check(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap)), "Host shadow DSV heap");
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs{rtvHeap->GetCPUDescriptorHandleForHeapStart()};
    rtvs[1].ptr = rtvs[0].ptr + gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    for (unsigned i = 0; i < colors.size(); ++i) {
        colors[i] = makeTex(gpu.device.Get(), size, size, colorFormat, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear);
        gpu.device->CreateRenderTargetView(colors[i].Get(), nullptr, rtvs[i]);
    }
    const auto depth = makeTex(gpu.device.Get(), size, size, depthFormat, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                               D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear);
    gpu.device->CreateDepthStencilView(depth.Get(), nullptr, dsv);

    constexpr char shader[] = R"(
        struct Output { float4 position : SV_Position; float color : COLOR; };
        Output vs(float2 p : POSITION, float color : COLOR) {
            Output o; o.position = float4(p, 0.5, 1); o.color = color; return o;
        }
        cbuffer Tint : register(b0) { float4 tint; };
        cbuffer Control : register(b1) { float4 control; };
        struct Targets { float4 first : SV_Target0; float4 second : SV_Target1; };
        Targets ps(Output i) {
            float color = i.color * tint.y * control.w;
            Targets o; o.first = float4(color,0,0,1); o.second = float4(0,color,0,1); return o;
        })";
    ComPtr<ID3DBlob> vs, ps, serialized;
    check(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, nullptr), "Host shadow VS");
    check(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, nullptr), "Host shadow PS");
    std::array<D3D12_ROOT_PARAMETER, 2> params{};
    for (UINT i = 0; i < params.size(); ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[i].Constants = {i, 0, 4};
    }
    D3D12_ROOT_SIGNATURE_DESC sig{};
    sig.NumParameters = static_cast<UINT>(params.size());
    sig.pParameters = params.data();
    sig.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    check(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr), "Host shadow signature blob");
    ComPtr<ID3D12RootSignature> root;
    check(gpu.device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                          IID_PPV_ARGS(&root)), "Host shadow root");
    const D3D12_INPUT_ELEMENT_DESC inputs[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.InputLayout = {inputs, static_cast<UINT>(std::size(inputs))};
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.SampleDesc.Count = 1;
    pd.DSVFormat = depthFormat;
    pd.NumRenderTargets = 2;
    for (unsigned i = 0; i < 2; ++i) {
        pd.RTVFormats[i] = colorFormat;
        pd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    ComPtr<ID3D12PipelineState> pso;
    check(gpu.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "Host shadow PSO");

    struct Geometry {
        float positions[6]{-1, -1, -1, 3, 3, -1};
        float colors[3]{1, 1, 1};
        UINT16 indices[3]{2, 1, 0};
    };
    D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, sizeof(Geometry), 1, 1, 1,
                                DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ComPtr<ID3D12Resource> geometry;
    check(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&geometry)), "Host shadow geometry");
    const Geometry mesh{};
    void* mapped{};
    const D3D12_RANGE noRead{};
    check(geometry->Map(0, &noRead, &mapped), "Host shadow map");
    std::memcpy(mapped, &mesh, sizeof(mesh));
    geometry->Unmap(0, nullptr);
    const auto address = geometry->GetGPUVirtualAddress();
    const D3D12_INDEX_BUFFER_VIEW ib{address + offsetof(Geometry, indices), sizeof(mesh.indices), DXGI_FORMAT_R16_UINT};
    const D3D12_VERTEX_BUFFER_VIEW vbs[] = {
        {address, sizeof(mesh.positions), 2 * sizeof(float)},
        {address + offsetof(Geometry, colors), sizeof(mesh.colors), sizeof(float)}
    };
    constexpr D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    constexpr D3D12_RECT scissor{0, 0, size, size};

    auto* list = gpu.list.Get();
    auto bind = [&] {
        require(!observeBeforeRecording(true, true, [&] { setRenderTargets(list, 2, rtvs.data(), TRUE, &dsv); }),
                "Arke must bypass bridge metadata after tracking its attachments");
        list->OMSetRenderTargets(2, rtvs.data(), TRUE, &dsv);
    };
    std::exception_ptr hostError;
    {
        std::jthread producer([&] {
            try {
                check(gpu.alloc->Reset(), "Host shadow allocator A");
                check(list->Reset(gpu.alloc.Get(), pso.Get()), "Host shadow Reset A");
                resetForNewList(list, pso.Get());
                bind();
            } catch (...) {
                hostError = std::current_exception();
            }
        });
        producer.join();
    }
    if (hostError) std::rethrow_exception(hostError);
    const auto bound = snapshot(list);
    require(bound && bound->renderTargetCount == 2 && bound->renderTargets[0].ptr == rtvs[0].ptr &&
            bound->renderTargets[1].ptr == rtvs[1].ptr && bound->depthStencil.ptr == dsv.ptr,
            "Arke must capture both contiguous RTVs and DSV while driving");
    for (auto rtv : rtvs) list->ClearRenderTargetView(rtv, colorClear.Color, 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
    list->SetGraphicsRootSignature(root.Get());
    list->SetComputeRootSignature(root.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->IASetIndexBuffer(&ib);
    list->IASetVertexBuffers(0, 2, vbs);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    setRootSignature<false>(list, root.Get());
    setRootSignature<true>(list, root.Get());
    constexpr UINT one = std::bit_cast<UINT>(1.0f);
    // Write the high slot first, insert sparse values in the low slot, then
    // overwrite one existing offset. Restore must retain both shader inputs.
    list->SetGraphicsRoot32BitConstant(1, one, 3);
    setConstant<false>(list, 1, one, 3);
    list->SetGraphicsRoot32BitConstant(0, 13, 3);
    setConstant<false>(list, 0, 13, 3);
    list->SetGraphicsRoot32BitConstant(0, 0, 1);
    setConstant<false>(list, 0, 0, 1);
    list->SetGraphicsRoot32BitConstant(0, one, 1);
    setConstant<false>(list, 0, one, 1);
    require(snapshot(list)->graphics.constants[2] == one, "Packed constants lost the high slot");
    setTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    setIndexBuffer(list, &ib);
    setVertexBuffers(list, 0, 2, vbs);
    setViewports(list, 1, &viewport);
    setScissors(list, 1, &scissor);

    ComPtr<ID3D12GraphicsCommandList4> list4;
    check(gpu.list.As(&list4), "Host shadow RenderPass command list");
    D3D12_RENDER_PASS_RENDER_TARGET_DESC passColors[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        passColors[i].cpuDescriptor = rtvs[i];
        passColors[i].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
        passColors[i].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    }
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC passDepth{dsv};
    passDepth.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
    passDepth.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    passDepth.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
    passDepth.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
    constexpr auto flags = D3D12_RENDER_PASS_FLAG_NONE;
    require(!observeBeforeRecording(true, true, [&] { beginRenderPass(list4.Get(), 2, passColors, &passDepth, flags); }),
            "Arke BeginRenderPass must skip metadata");
    list4->BeginRenderPass(2, passColors, &passDepth, flags);
    const auto inPass = snapshot(list);
    require(inPass && inPass->renderPassOpen && inPass->renderTargetCount == 2 &&
            inPass->renderTargets[1].ptr == rtvs[1].ptr && inPass->depthStencil.ptr == dsv.ptr,
            "Arke must track active pass attachments");
    restore(list, *inPass); // The debug layer would reject rebinding RTVs/DSV here.
    require(!observeBeforeRecording(true, true, [&] { endRenderPass(list4.Get()); }), "Arke EndRenderPass must skip metadata");
    list4->EndRenderPass();
    const auto ended = snapshot(list);
    require(ended && !ended->renderPassOpen && !ended->renderTargetsSet, "Arke must invalidate render-pass targets on end");
    bind();

    ComPtr<ID3D12CommandAllocator> allocB;
    ComPtr<ID3D12GraphicsCommandList> listB;
    check(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocB)), "Host shadow allocator B");
    check(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocB.Get(), nullptr, IID_PPV_ARGS(&listB)),
          "Host shadow command list B");
    check(listB->Close(), "Host shadow Close B for Reset");
    check(listB->Reset(allocB.Get(), nullptr), "Host shadow Reset B");
    resetForNewList(listB.Get(), nullptr);
    listB->SetPipelineState(pso.Get());
    setPipeline(listB.Get(), pso.Get());
    setTopology(listB.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    const auto other = snapshot(listB.Get());
    struct OpenList {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> commands;
    };
    std::array<OpenList, 24> open{};
    for (std::size_t i = 0; i < open.size(); ++i) {
        auto& entry = open[i];
        check(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&entry.alloc)),
              "Arke concurrent-list allocator");
        check(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, entry.alloc.Get(), nullptr,
                                             IID_PPV_ARGS(&entry.commands)), "Arke concurrent list");
        resetForNewList(entry.commands.Get(), nullptr);
        setRenderTargets(entry.commands.Get(), 1, &rtvs[i % rtvs.size()], FALSE, &dsv);
    }
    for (std::size_t i = 0; i < open.size(); ++i) {
        const auto state = snapshot(open[i].commands.Get());
        require(state && state->renderTargetCount == 1 && state->renderTargets[0].ptr == rtvs[i % rtvs.size()].ptr,
                "More than 16 open lists must keep their own shadow");
    }
    const auto host = snapshot(list);
    for (auto& entry : open) {
        check(entry.commands->Close(), "Close concurrent list");
        closeList(entry.commands.Get());
        require(!snapshot(entry.commands.Get()), "Close must remove the canonical list");
    }
    require(other && other->pipeline == pso.Get() && other->renderTargetCount == 0 && host &&
            host->pipeline == pso.Get() && host->renderTargetCount == 2 && host->hasDepthStencil &&
            host->renderTargets[0].ptr == rtvs[0].ptr && host->renderTargets[1].ptr == rtvs[1].ptr &&
            host->depthStencil.ptr == dsv.ptr && !host->renderPassOpen &&
            host->topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST && host->indexBuffer &&
            host->indexBuffer->BufferLocation == ib.BufferLocation &&
            host->vertexBuffers[0].BufferLocation == vbs[0].BufferLocation &&
            host->vertexBuffers[1].BufferLocation == vbs[1].BufferLocation && host->compute.signature == root.Get(),
            "Interleaved Reset and pipeline on B must preserve attachment and IA state on A");
    check(listB->Close(), "Host shadow Close B");
    closeList(listB.Get());
    require(!snapshot(listB.Get()), "Closed command list must leave the shadow table");

    list->ClearState(nullptr);
    restore(list, *host);
    list->DrawIndexedInstanced(3, 1, 0, 0, 0);
    gpu.runAndWait();
    closeList(list);
    for (unsigned i = 0; i < colors.size(); ++i) {
        const auto pixels = readbackRgba(gpu, colors[i].Get(), size, size, D3D12_RESOURCE_STATE_RENDER_TARGET);
        for (unsigned pixel = 0; pixel < size * size; ++pixel)
            require(pixels[4 * pixel + i] == 255, "Restored RTVs, depth and IA must support the host indexed draw");
    }

    ArkeLodFrame frame{};
    frame.size = 440;
    frame.occlusion = depth.Get();
    frame.occlusionView = dsv.ptr;
    require(!arkeFrameHasOcclusion(frame), "Legacy scene depth must not enter the occlusion/Hi-Z path");
    frame.size = sizeof(ArkeLodFrame);
    require(arkeFrameHasOcclusion(frame), "Current layout accepts a present occlusion resource and view");
    frame.occlusionView = 0;
    require(!arkeFrameHasOcclusion(frame), "An occlusion resource without its view cannot be bound");
    gpu.checkDebugClean();
    std::cout << "PASS Arke cross-thread restore, 26 open lists, packed root constants, legacy frame gate ("
              << sizeof(GraphicsState) << " bytes)\n";
}

#include "mesh_indirect.hpp"
#include "renderer_overhaul.hpp"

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
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    desc.NumDescriptors = 1;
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
        require(layers({0,1})==std::array{0,0,0}, "A fragment beyond the configured radius must be clipped");
        std::cout << "PASS overlapping near/far transparent layers, reverse order and outer radius clip\n";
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

        {
            D3D12_CLEAR_VALUE clear{DXGI_FORMAT_D32_FLOAT, {}};
            clear.DepthStencil.Depth = 1.0F;
            auto lowDepth = makeTex(gpu.device.Get(), W/2, H/2, DXGI_FORMAT_R32_TYPELESS, 1,
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear);
            ComPtr<ID3D12DescriptorHeap> dsv, srv;
            check(gpu.device->CreateDescriptorHeap(&dsvHd,IID_PPV_ARGS(&dsv)), "scaled D32 DSV");
            check(gpu.device->CreateDescriptorHeap(&srvHd,IID_PPV_ARGS(&srv)), "scaled R32 SRV");
            D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = DXGI_FORMAT_D32_FLOAT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R32_FLOAT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
            const auto dsvHandle = dsv->GetCPUDescriptorHandleForHeapStart();
            gpu.device->CreateDepthStencilView(lowDepth.Get(),&dd,dsvHandle);
            gpu.device->CreateShaderResourceView(lowDepth.Get(),&sd,srv->GetCPUDescriptorHandleForHeapStart());
            check(gpu.alloc->Reset(),"scaled allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"scaled list");
            gpu.list->ClearRenderTargetView(att.rtv,clrColor.Color,0,nullptr);
            gpu.list->ClearDepthStencilView(dsvHandle,D3D12_CLEAR_FLAG_DEPTH,1,0,0,nullptr);
            const auto scaledOccluder = gpu.drawOccluder(dsvHandle,W/2,H/2,1,{},UINT_MAX,DXGI_FORMAT_D32_FLOAT);
            auto ready = toSrv;
            ready.Transition.pResource = lowDepth.Get();
            gpu.list->ResourceBarrier(1,&ready);
            auto scaled = view; scaled.scaledSceneDepth = true; scaled.clearDepthOnly = true;
            auto output = att; output.sceneDepthSrv = srv->GetCPUDescriptorHandleForHeapStart();
            output.submissionFence = gpu.nextFence + 1;
            renderer.recordLodPass(gpu.list.Get(),scaled,output);
            gpu.runAndWait(); renderer.collectCompleted(output.submissionFence);
            const auto frame = readbackRgba(gpu,colorTex.Get(),W,H,D3D12_RESOURCE_STATE_RENDER_TARGET);
            require(frame[(H/2*W+3*W/8)*4] == leftPx[0] && frame[(H/2*W+5*W/8)*4] > 120,
                "Scaled D32 scene depth must protect the left foreground at output resolution");
            std::cout << "PASS scaled DXR primary visibility protects native foreground\n";
        }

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

        // One quantized D24 step below clear is still native geometry.
        check(gpu.alloc->Reset(), "Reset near-clear depth allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset near-clear depth list");
        auto toDepth = toSrv;
        std::swap(toDepth.Transition.StateBefore, toDepth.Transition.StateAfter);
        gpu.list->ResourceBarrier(1, &toDepth);
        const auto farOccluder = gpu.drawOccluder(dsvH->GetCPUDescriptorHandleForHeapStart(), W, H, 1,
                                                  std::nextafter(1.0F, 0.0F));
        gpu.list->ResourceBarrier(1, &toSrv);
        gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
        att.submissionFence = gpu.nextFence + 1;
        renderer.recordLodPass(gpu.list.Get(), liveView, att);
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        require(readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET) == livePixels,
                "Clear-only composite must preserve native D24 depth even one step below clear");
        check(gpu.alloc->Reset(), "Reset recessed depth allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset recessed depth list");
        gpu.list->ResourceBarrier(1, &toDepth);
        const auto restoredOccluder = gpu.drawOccluder(dsvH->GetCPUDescriptorHandleForHeapStart(), W, H, 1, recessedDepth);
        gpu.list->ResourceBarrier(1, &toSrv);
        gpu.runAndWait();
        std::cout << "PASS native depth ownership one D24 step below clear\n";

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

        check(gpu.alloc->Reset(), "Reset Classic clear-only SRV allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Classic clear-only SRV list");
        gpu.list->ClearRenderTargetView(att.rtv, clrColor.Color, 0, nullptr);
        liveView.blendLodAtVanillaEdge = false;
        att.submissionFence = gpu.nextFence + 1;
        renderer.recordLodPass(gpu.list.Get(), liveView, att);
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        const auto clearOnly = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(clearOnly[4 * ((5 * H / 8) * W + 3 * W / 8)] == hostRgba[0] &&
                clearOnly[4 * ((H / 2) * W + 5 * W / 8)] > 120,
                "Disabling edge blending must preserve occupied depth and still fill visible LOD");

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

void testPartialWallCoverage(GpuHarness& gpu, const FrameViewContext& view,
                             HostFrameAttachments attachments, const float (&clear)[4],
                             ID3D12Resource* colorTarget, const ColorLut& colors) {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;
    const auto width = static_cast<UINT>(view.viewport.Width);
    const auto height = static_cast<UINT>(view.viewport.Height);
    constexpr std::int64_t epoch = 53;
    for (bool continuous : {true, false}) {
        QuadStyleTable styles;
        const auto makeWall = [&](bool fine) {
            OwnedVoxelNode data;
            data.key = {0xBABE, 0, static_cast<std::uint8_t>(fine ? 0 : 1), 0, 0, 0};
            data.childMask = fine ? 0 : 3;
            data.materialPalette.push_back("minecraft:stone");
            data.voxels.resize(kNodeVoxelCount);
            const int scale = 1 << data.key.lod;
            for (int z = 8 / scale; z < 10 / scale; ++z) {
                for (int y = 8 / scale; y < 20 / scale; ++y) {
                    for (int x = 8 / scale; x < std::min(32, 56 / scale); ++x) {
                        if (continuous || x * scale < 16 || x * scale >= 48)
                            data.voxels[voxelIndex(x, y, z)] = {.materialId = 1, .skyLight = 15};
                    }
                }
            }
            return buildNodeQuadMesh(data.view(), colors, styles);
        };
        const auto coarse = makeWall(false);
        const auto leftChild = makeWall(true);
        V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL << 20);
        renderer.setWorldEpoch(epoch);
        renderer.setStyleTable(styles);
        V2PassOptions options{};
        options.enableHiZ = false;
        options.enableLodSelection = true;
        const auto render = [&](const NodeQuadMesh* mesh) {
            check(gpu.alloc->Reset(), "Reset wall test allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset wall test list");
            attachments.submissionFence = gpu.nextFence + 1;
            if (mesh) require(renderer.upsertNode(gpu.list.Get(), epoch, *mesh, attachments.submissionFence), "Upload test wall");
            gpu.list->ClearRenderTargetView(attachments.rtv, clear, 0, nullptr);
            renderer.recordPass(gpu.list.Get(), view, attachments, options, gpu.queue.Get());
            gpu.runAndWait();
            renderer.collectCompleted(attachments.submissionFence);
            return readbackRgba(gpu, colorTarget, width, height, D3D12_RESOURCE_STATE_RENDER_TARGET);
        };
        auto whole = coarse;
        whole.octantQuadStarts = {};
        auto clustered = coarse;
        ++clustered.revision;
        const auto empty = render(nullptr);
        const auto reference = render(&whole);
        if (continuous) {
            // Force the next real material beyond the 16-bit page index; the same wall must
            // survive both remapping and GPU upload without changing a single rendered pixel.
            QuadStyleTable residentStyles = styles;
            GpuQuadStyle filler{};
            for (unsigned i = 0; i < 65536; ++i) {
                filler.faceTextures[0] = 0x80000000u + i;
                residentStyles.internResident(filler);
            }
            std::vector<GpuQuadStyle> local(styles.entries().begin(), styles.entries().end());
            for (auto& entry : local) entry.textureTintRgb ^= 0x80000000u; // Distinct shaderpack material ID.
            auto extended = whole;
            remapQuadStyles(extended, local, residentStyles);
            require(!extended.residentStyleIds.empty() && extended.residentStyleIds.front() > 65535,
                    "A page with high material IDs must carry its 32-bit palette");
            renderer.setStyleTable(residentStyles);
            require(render(&extended) == reference, "Wide style IDs changed wall colors or geometry");
        }
        const auto before = render(&clustered);
        const auto after = render(&leftChild);
        const auto stats = renderer.lastFrameStats();
        require(stats.selectedNodesByLod[0] == 1 && stats.selectedNodesByLod[1] == 1,
                "Partial handoff must select the fine child and its sibling's coarse fallback");
        std::array<unsigned, 2> covered{};
        for (UINT y = 0; y < height; ++y) for (UINT x = 0; x < width; ++x) {
            const std::size_t offset = (std::size_t(y) * width + x) * 4;
            const auto hasWall = [&](const auto& pixels) {
                return std::memcmp(pixels.data() + offset, empty.data() + offset, 4) != 0;
            };
            const bool expected = hasWall(reference);
            covered[x >= width / 2] += expected;
            require(hasWall(before) == expected, "Clustered draws changed whole-channel coverage");
            require(hasWall(after) == expected, "Loading one child changed visible terrain coverage");
        }
        require(covered[0] && covered[1], "Reference wall must cover both sides of the view");
        std::cout << "PASS " << (continuous ? "continuous" : "split") << " wall partial handoff: "
                  << covered[0] << " left, " << covered[1] << " right pixels retained\n";
    }
}


// A complete flat strip of octrees spanning 128 chunks, with the real client defaults.
void testBalancedLodDistribution(GpuHarness& gpu, FrameViewContext view) {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;
    using namespace horizon::mc::v26_60_9;
    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 4u << 20);
    renderer.setWorldEpoch(1);
    auto options = passSettings(Config{}, {});
    options.maxRadiusBlocks = 2048;
    constexpr unsigned width = 1920, height = 1080;
    const float fov = XMConvertToRadians(70.0F);
    const float aspect = float(width) / height;
    const auto projection = XMMatrixPerspectiveFovLH(fov, aspect, 0.1F, 4096.0F);
    view.proj = storeMatrix(projection);
    view.invProj = storeMatrix(XMMatrixInverse(nullptr, projection));
    view.lodProjReverseZ = storeMatrix(XMMatrixPerspectiveFovLH(fov, aspect, 4096.0F, 0.1F));
    view.viewport = {0, 0, float(width), float(height), 0, 1};
    view.terrainRadius = 2048;
    D3D12_CLEAR_VALUE clear{DXGI_FORMAT_R8G8B8A8_UNORM, {}};
    auto target = makeTex(gpu.device.Get(),width,height,clear.Format,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                          D3D12_RESOURCE_STATE_RENDER_TARGET,&clear);
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    desc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(gpu.device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)),"Create benchmark RTV heap");
    HostFrameAttachments att{};
    att.rtvFormat = clear.Format;
    att.rtv = heap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(target.Get(),nullptr,att.rtv);
    const bool benchmark = GetEnvironmentVariableW(L"LLLAYER_PERF_SAMPLES", nullptr, 0) != 0;
    std::uint64_t warmAllocations{};
    for (unsigned frame=0; frame<(benchmark ? 20u : 5u); ++frame) {
        check(gpu.alloc->Reset(),"Reset benchmark allocator");
        check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"Reset benchmark list");
        att.submissionFence = gpu.nextFence+1;
        if (!frame) {
            for (int lod = 0; lod <= 3; ++lod) {
                for (int z = 0; z < (64 >> lod); ++z) {
                    for (int x = 0; x < (8 >> lod); ++x) {
                        NodeQuadMesh mesh{};
                        mesh.key = {42,0,static_cast<std::uint8_t>(lod),x,0,z};
                        mesh.revision = 1;
                        mesh.minCell = {0,0,0}; mesh.maxCell = {32,1,32};
                        mesh.childMask = lod ? 0x33 : 0;
                        mesh.faceOctants = 0x33;
                        mesh.channels[0].push_back(packQuad(UnpackedQuad{.width=32,.height=32,.face=FaceDir::PosY}));
                        require(renderer.upsertNode(gpu.list.Get(),1,mesh,att.submissionFence),"Upload benchmark strip");
                    }
                }
            }
        }
        gpu.list->ClearRenderTargetView(att.rtv,clear.Color,0,nullptr);
        renderer.recordPass(gpu.list.Get(),view,att,options,gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        const auto stats = renderer.lastFrameStats();
        if (frame == 2) warmAllocations = renderer.megaBufferStats().stagingAllocations;
        if (frame >= 4) {
            require(stats.selectedNodesByLod[0] && stats.selectedNodesByLod[1] && stats.selectedNodesByLod[2],
                    "Balanced at 128 chunks must select fine, intermediate and coarse terrain together");
            require(renderer.megaBufferStats().stagingAllocations == warmAllocations, "Steady frames must reuse upload storage");
            require(std::abs(stats.gpuTotalMs-stats.gpuHiZMs-stats.gpuSelectMs-stats.gpuDrawMs-stats.gpuCompositeMs) < 1e-6,
                    "GPU total must include the composite pass");
        }
        if (benchmark && frame >= 4) {
            std::cout << "P0_SAMPLE " << nlohmann::json{
                {"lod",stats.selectedNodesByLod},{"quads",stats.drawnQuads},
                {"uploadAllocations",renderer.megaBufferStats().stagingAllocations},{"frame",frame},
                {"hiz",stats.gpuHiZMs},{"cull",stats.gpuSelectMs},{"geom",stats.gpuDrawMs},
                {"comp",stats.gpuCompositeMs},{"total",stats.gpuTotalMs}}.dump() << "\n";
        }
    }
}

// Fixed seed, draw order and texture mip chains for comparing two renderer binaries.
void testTexturedRidges(GpuHarness& gpu, bool benchmark) {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;
    constexpr unsigned w = 961, h = 541;
    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 8u << 20);
    renderer.setWorldEpoch(1);
    auto atlas = std::make_shared<FaceTextureAtlas>();
    QuadStyleTable styles;
    std::array<std::uint16_t, 5> ids{};
    for (unsigned i = 0; i < ids.size(); ++i) {
        auto& tex = atlas->faces.emplace_back();
        unsigned offset = 0;
        for (unsigned size = 16; size; size /= 2) {
            for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
                unsigned alpha = i == 1 && ((x + y) % 3 == 0) ? 0 : 255;
                if (i == 0) alpha = (x & 1) ? 192 : 64; // Coverage of the grass-side tint mask.
                tex[offset++] = (alpha << 24) | ((48 + i * 16) << 16) |
                                ((90 + ((x ^ y) & 7) * 8) << 8) | (60 + 24 * i);
            }
        }
        GpuQuadStyle style{};
        style.faceTextures.fill(i + 1);
        if (i == 0) {
            style.textureTintRgb = 0x00317821; // Linear, packed RGB like the CPU biome LUT.
            style.faceTextures.fill(1u | kFaceTint | kFaceTintMask);
            style.faceTextures[3] = 1u | kFaceTint;
        }
        if (i == 1) {
            style.channelAndFlags = 1 | ((kStyleFlagCutout | kStyleFlagFoliage) << 8);
            atlas->distantLeaves[2] = 2;
        }
        if (i == 2) style.faceTextures.fill((i + 1) | (1u << 28));
        if (i == 4) {
            // Bake a sloped roof from a two-color source swatch, including its five mip levels.
            using namespace horizon::lod::detail;
            const std::array<std::uint8_t,8> swatch{104,48,23,255, 191,91,52,255};
            BakePolygon roof{};
            roof.vertices = {{{{0,4,0},{0,0}},{{0,4,16},{0,1}},{{16,14,16},{1,1}},{{16,14,0},{1,0}}}};
            roof.normal = {-0.53f,0.85f,0};
            roof.image = {swatch,2,1};
            const auto baked = bakeSixFaces(std::span{&roof,1});
            require(!baked.faces[3].empty,"Roof must produce a baked top face");
            for (unsigned i = 0; i < 256; ++i) std::memcpy(&tex[i], &baked.faces[3].rgba[i*4], 4);
            unsigned source = 0, dest = 256;
            for (unsigned size = 8; size; size /= 2) {
                for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
                    const unsigned top = source + y * 4 * size + 2*x;
                    unsigned pixel = 0;
                    for (unsigned shift = 0; shift < 32; shift += 8) {
                        unsigned sum = 0;
                        for (unsigned offset : {0u,1u,2*size,2*size+1})
                            sum += (tex[top+offset] >> shift) & 255;
                        pixel |= ((sum+2)/4) << shift;
                    }
                    tex[dest + y*size + x] = pixel;
                }
                source = dest;
                dest += size*size;
            }
            style.channelAndFlags = kStyleFlagBakedModel << 8;
        }
        ids[i] = styles.internRaw(style);
    }
    atlas->animations[3] = 0x80040002u;
    renderer.setTextureAtlas(atlas);
    renderer.setStyleTable(styles);
    FrameViewContext view{};
    view.cameraPosDouble = {128, 19, -32};
    view.rightHanded = false;
    view.view = storeMatrix(XMMatrixLookToLH(XMVectorZero(), XMVectorSet(0,-0.08f,1,0), XMVectorSet(0,1,0,0)));
    const auto fov = XMConvertToRadians(68.f);
    auto proj = XMMatrixPerspectiveFovLH(fov,float(w)/h,0.1f,4096.f);
    view.proj = storeMatrix(proj);
    view.invProj = storeMatrix(XMMatrixInverse(nullptr,proj));
    view.lodProjReverseZ = storeMatrix(XMMatrixPerspectiveFovLH(fov,float(w)/h,4096.f,0.1f));
    view.viewport = {0,0,float(w),float(h),0,1};
    view.outputSrgbEncode = true;
    D3D12_CLEAR_VALUE clear{DXGI_FORMAT_R8G8B8A8_UNORM, {}};
    auto target = makeTex(gpu.device.Get(),w,h,clear.Format,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                          D3D12_RESOURCE_STATE_RENDER_TARGET,&clear);
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    desc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(gpu.device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)),"Create ridge RTV");
    HostFrameAttachments att{};
    att.rtvFormat = clear.Format;
    att.rtv = heap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(target.Get(),nullptr,att.rtv);
    V2PassOptions options{};
    // This Windows WARP build advertises mesh features, but the actual mesh
    // ExecuteIndirect stress run faults inside d3d10warp.dll. Validate software
    // rendering with the indexed path and run the mesh comparison on hardware.
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 meshFeatures{};
    const bool meshSupported = !gpu.software &&
        SUCCEEDED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &meshFeatures, sizeof(meshFeatures))) &&
        meshFeatures.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
    options.debugDisableMeshShaders = !meshSupported;
    const DWORD length = GetEnvironmentVariableW(L"LLLAYER_P1_CAPTURE", nullptr, 0);
    std::wstring capturePrefix(length, L'\0');
    if (length) capturePrefix.resize(GetEnvironmentVariableW(L"LLLAYER_P1_CAPTURE", capturePrefix.data(), length));
    const auto capture = [&](const std::wstring& suffix, const auto& pixels) {
        std::ofstream file(std::filesystem::path(capturePrefix + suffix + L".rgba"), std::ios::binary);
        file.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
        require(file.good(), "Write ridge comparison capture");
    };
    std::optional<std::uint64_t> warmAllocations;
    for (int quality = 0; quality < (benchmark ? 3 : 1); ++quality) {
        options.quality.terrainFilter = static_cast<TerrainFilterMode>(quality);
        for (unsigned frame = 0; frame < (benchmark ? 12u : 1u); ++frame) {
            view.animationTick = frame;
            check(gpu.alloc->Reset(),"Reset ridge allocator");
            check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"Reset ridge list");
            att.submissionFence = gpu.nextFence + 1;
            if (!quality && !frame) {
                // Submit the back ridges first to expose overdraw in an unsorted renderer.
                for (int z = 39; z >= 0; --z) for (int x = 0; x < 8; ++x) {
                    NodeQuadMesh mesh{};
                    mesh.key = {42,0,0,x,0,z};
                    mesh.revision = 1;
                    mesh.minCell = {0,0,0};
                    mesh.maxCell = {32,32,32};
                    for (unsigned row = 0; row < 32; row += 4) for (unsigned col = 0; col < 32; col += 2) {
                        const auto crest = static_cast<uint8_t>(8 + ((row + z * 3 + col / 4) % 20));
                        unsigned material = (row / 4 + col / 2 + z) % ids.size();
                        UnpackedQuad q{};
                        q.x = col; q.y = crest; q.z = row; q.skyLight = 15;
                        q.width = 4; q.height = 2; q.styleId = ids[material]; // +Y uses U=Z, V=X.
                        mesh.channels[material == 1].push_back(packQuad(q));
                        q.face = FaceDir::NegZ; q.y = 0; q.width = crest; q.height = 2;
                        mesh.channels[material == 1].push_back(packQuad(q));
                    }
                    require(renderer.upsertNode(gpu.list.Get(),1,mesh,att.submissionFence),"Upload ridge");
                }
            }
            gpu.list->ClearRenderTargetView(att.rtv,clear.Color,0,nullptr);
            renderer.recordPass(gpu.list.Get(),view,att,options,gpu.queue.Get());
            gpu.runAndWait();
            renderer.collectCompleted(att.submissionFence);
            auto stats = renderer.lastFrameStats();
            const auto allocations = renderer.megaBufferStats().stagingAllocations;
            if (warmAllocations) require(*warmAllocations == allocations,"Steady ridge frames must reuse upload storage");
            warmAllocations = allocations;
            if (frame >= 4) std::cout << "P1_SAMPLE " << nlohmann::json{
                {"quality",quality},{"frame",frame},{"hiz",stats.gpuHiZMs},{"cull",stats.gpuSelectMs},
                {"geom",stats.gpuDrawMs},{"comp",stats.gpuCompositeMs},{"total",stats.gpuTotalMs},
                {"occluded",stats.hiZCulled},{"quads",stats.drawnQuads},
                {"allocations",renderer.megaBufferStats().stagingAllocations}}.dump() << "\n";
            if (frame == 11 && !capturePrefix.empty())
                capture(std::to_wstring(quality), readbackRgba(gpu,target.Get(),w,h,D3D12_RESOURCE_STATE_RENDER_TARGET));
        }
    }

    if (benchmark) {
        // Isolate VS reuse from Hi-Z and fullscreen composition on an identical draw set.
        auto geometryOnly = options;
        geometryOnly.enableHiZ = false;
        geometryOnly.compositeToHost = false;
        ComPtr<ID3D12QueryHeap> queries;
        D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
        check(gpu.device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries)), "Create pipeline statistics query");
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC buf{D3D12_RESOURCE_DIMENSION_BUFFER, 0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ComPtr<ID3D12Resource> counters;
        check(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&counters)), "Create pipeline statistics readback");
        check(gpu.alloc->Reset(), "Reset geometry counter allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset geometry counter list");
        att.submissionFence = gpu.nextFence + 1;
        gpu.list->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        renderer.recordPass(gpu.list.Get(),view,att,geometryOnly,gpu.queue.Get());
        gpu.list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        gpu.list->ResolveQueryData(queries.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,0,1,counters.Get(),0);
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        void* mapped{};
        check(counters->Map(0,nullptr,&mapped), "Map geometry counters");
        const auto pipeline = *static_cast<D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(mapped);
        const D3D12_RANGE noWrites{0,0};
        counters->Unmap(0,&noWrites);
        const auto counts = renderer.lastFrameStats().drawnQuads;
        const auto quads = std::accumulate(counts.begin(), counts.end(), std::uint64_t{});
        require(quads > 0 && pipeline.IAPrimitives == 2 * quads, "Geometry query must cover exactly two triangles per quad");
        std::cout << "P1_VERTEX " << nlohmann::json{{"quads",quads},{"vsInvocations",pipeline.VSInvocations}}.dump() << '\n';
    }

    // Replay each pose on the exact same mesh, first with temporal culling then
    // without it. Compare the entire target, including newly uncovered pixels.
    view.activeRenderMode = RenderMode::VanillaClassicDx12;
    std::uint64_t present = 0;
    auto replay = [&](bool enabled) {
        view.hostPresent = ++present;
        options.enableHiZ = enabled;
        check(gpu.alloc->Reset(),"Reset history allocator");
        check(gpu.list->Reset(gpu.alloc.Get(),nullptr),"Reset history list");
        att.submissionFence = gpu.nextFence + 1;
        gpu.list->ClearRenderTargetView(att.rtv,clear.Color,0,nullptr);
        renderer.recordPass(gpu.list.Get(),view,att,options,gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(att.submissionFence);
        return readbackRgba(gpu,target.Get(),w,h,D3D12_RESOURCE_STATE_RENDER_TARGET);
    };
    for (const float yaw : {0.f,0.04f,0.08f,-0.10f,0.7f}) {
        replay(true);
        if (yaw != 0.f) view.cameraPosDouble[0] += 0.25;
        view.view = storeMatrix(XMMatrixLookToLH(XMVectorZero(), XMVectorSet(std::sin(yaw),-0.08f,std::cos(yaw),0),
                                                 XMVectorSet(0,1,0,0)));
        const auto culled = replay(true);
        const auto rejected = renderer.lastFrameStats().hiZCulled;
        const auto reference = replay(false);
        const auto mismatch = std::inner_product(culled.begin(),culled.end(),reference.begin(),std::size_t{},
                                                std::plus<>{},std::not_equal_to<>{});
        if (mismatch && !capturePrefix.empty()) {
            capture(L"culled", culled);
            capture(L"unculled", reference);
        }
        std::cout << "P1_HISTORY " << nlohmann::json{{"yaw",yaw},{"culled",rejected},{"mismatchBytes",mismatch}}.dump() << '\n';
        require(mismatch == 0,"Temporal Hi-Z must match the unculled moving-camera image");
        if (yaw == 0.f) require(rejected > 0,"A steady ridge must occlude the distant slopes");
        if (yaw == 0.7f) require(rejected == 0,"Fast turns must invalidate history");
    }
    replay(true);
    ++present;
    replay(true);
    require(renderer.lastFrameStats().hiZCulled == 0,"First live pass after a hidden frame must reject history");
    options.waitForFineCoverage = !options.waitForFineCoverage;
    replay(true);
    require(renderer.lastFrameStats().hiZCulled == 0,"A change of LOD fallback policy must reject history");
    // WO-P10B: Two-Phase Hi-Z + GPU Top-Down Hierarchy must still occlude slopes even after a fast turn (zero history)
    // and match the unculled reference image byte-for-byte.
    {
        auto twoPhaseOpts = options;
        twoPhaseOpts.debugForceHierarchicalTraversal = true;
        twoPhaseOpts.debugForceTwoPhaseHiZ = true;
        // Prime visibility at yaw = 0, then force a cut change so temporal history is invalidated and Two-Phase Hi-Z runs.
        view.view = storeMatrix(XMMatrixLookToLH(XMVectorZero(), XMVectorSet(0.f, -0.08f, 1.f, 0), XMVectorSet(0, 1, 0, 0)));
        options = twoPhaseOpts;
        replay(true);
        options.waitForFineCoverage = !options.waitForFineCoverage;
        const auto tpImg = replay(true);
        const auto tpCulled = renderer.lastFrameStats().hiZCulled;
        const auto tpRef = replay(false);
        const auto tpMismatch = std::inner_product(tpImg.begin(), tpImg.end(), tpRef.begin(), std::size_t{},
                                                   std::plus<>{}, std::not_equal_to<>{});
        std::cout << "PASS WO-P10B Two-Phase Hi-Z + Top-Down GPU Octree (culled=" << tpCulled
                  << ", mismatchBytes=" << tpMismatch << ")\n";
        require(tpMismatch == 0 && tpCulled > 0, "Two-Phase Hi-Z must occlude hidden slopes with zero pixel mismatch");
    }
    // WO-P10C: SM 6.5 Mesh Shader path (RTX/Tier-1) must match DrawIndexed VS fallback byte-for-byte.
    if (meshSupported) {
        options.debugForceHierarchicalTraversal = false;
        options.debugForceTwoPhaseHiZ = false;
        options.debugDisableMeshShaders = false;
        const auto msImg = replay(false);
        options.debugDisableMeshShaders = true;
        const auto vsImg = replay(false);
        options.debugDisableMeshShaders = false;
        const auto msMismatch = std::inner_product(msImg.begin(), msImg.end(), vsImg.begin(), std::size_t{},
                                                   std::plus<>{}, std::not_equal_to<>{});
        std::cout << "PASS WO-P10C Mesh Shader vs DrawIndexed equivalence (mismatchBytes=" << msMismatch << ")\n";
        require(msMismatch == 0, "Mesh Shader path must match DrawIndexed VS fallback byte-for-byte");
    } else {
        std::cout << "SKIP WO-P10C mesh dispatch; indexed and Hi-Z comparisons ran\n";
    }
    gpu.checkDebugClean();
}

void testGpuMemoryMaintenance(GpuHarness& gpu) {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;
    constexpr std::uint64_t mib = 1ULL << 20;
    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::StandaloneViewer, 128 * mib);
    renderer.setWorldEpoch(1);
    renderer.setSimulatedBudgetBytes(8ULL << 30);
    const bool meshCapable = renderer.megaBufferStats().indexedArgumentBytes == 1024;
    const auto reset = [&] {
        check(gpu.alloc->Reset(), "Reset memory regression allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset memory regression list");
    };
    const auto wait = [&] {
        const auto done = gpu.runAndWait();
        renderer.collectCompleted(done);
        return done;
    };
    NodeQuadMesh mesh{};
    mesh.key = {19, 0, 0, 0, 0, 0};
    mesh.revision = 1;
    mesh.minCell = {0, 0, 0};
    mesh.maxCell = {1, 1, 1};
    const auto quad = packQuad(UnpackedQuad{.width=1, .height=1, .face=FaceDir::PosY});

    reset();
    const auto initialFence = gpu.nextFence + 1;
    mesh.channels[0].assign(6 * mib / sizeof(CompactQuad), quad);
    const auto firstBurst = mesh.key;
    require(renderer.upsertNode(gpu.list.Get(), 1, mesh, initialFence), "Upload moderate burst");
    const auto beforeLarge = renderer.megaBufferStats();
    require(beforeLarge.uploadCapacityBytes >= 6 * mib && beforeLarge.uploadCapacityBytes <= 32 * mib,
            "Moderate upload must remain in the capped ring");
    ++mesh.key.x;
    const auto secondBurst = mesh.key;
    mesh.channels[0].resize(9 * mib / sizeof(CompactQuad), quad);
    require(renderer.upsertNode(gpu.list.Get(), 1, mesh, initialFence), "Upload large temporary burst");
    const auto afterLarge = renderer.megaBufferStats();
    require(afterLarge.uploadCapacityBytes == beforeLarge.uploadCapacityBytes &&
                afterLarge.temporaryUploads == beforeLarge.temporaryUploads + 1,
            "Large node upload must use a fence-owned temporary resource");
    mesh.channels[0].resize(2048);
    for (int i = 0; i < 30; ++i) {
        ++mesh.key.x;
        require(renderer.upsertNode(gpu.list.Get(), 1, mesh, initialFence), "Seed compaction moves");
    }
    wait();
    renderer.removeNode(1, firstBurst, initialFence);
    renderer.removeNode(1, secondBurst, initialFence);
    renderer.collectCompleted(initialFence);

    auto view = mesh_indirect::camera();
    view.viewport = {0, 0, 8, 8, 0, 1};
    HostFrameAttachments attachments{};
    V2PassOptions opts{};
    opts.enableHiZ = opts.enableLodSelection = opts.compositeToHost = false;
    const auto frame = [&] {
        reset();
        attachments.submissionFence = gpu.nextFence + 1;
        renderer.recordPass(gpu.list.Get(), view, attachments, opts, gpu.queue.Get());
        return wait();
    };
    auto done = frame();
    const auto compacted = renderer.megaBufferStats();
    require(compacted.compactedNodes == 24 && compacted.compactionBatches == 1 &&
                compacted.pendingRecycleBytes == 0 && compacted.residentNodes == 30,
            "Compaction must relocate one bounded batch and fence-recycle its old spans");
    renderer.clearNodes(done);
    renderer.collectCompleted(done);

    for (unsigned i = 1; i <= 301; ++i) {
        done = frame();
        const auto stats = renderer.megaBufferStats();
        if (i == 100) require(stats.capacityBytes == 128 * mib && stats.uploadCapacityBytes > 4 * mib,
                              "Low-water maintenance must wait for the configured window");
        if (i == 120) require(stats.capacityBytes == 64 * mib,
                              "120 low-water frames must shrink the Mega-Buffer");
    }
    require(renderer.megaBufferStats().uploadCapacityBytes == 4 * mib, "Idle upload ring must return to 4 MiB");
    if (meshCapable) {
        require(renderer.megaBufferStats().indexedArgumentBytes == 1024,
                "Mesh frames must retain only four 256 byte argument placeholders");
        opts.debugDisableMeshShaders = true;
        done = frame();
        require(renderer.megaBufferStats().indexedArgumentBytes > mib, "Indexed fallback must allocate arguments on demand");
        std::cout << "PASS indexed arguments stay at 1024 bytes until DrawIndexed fallback\n";
    }
    require(!renderer.releaseWorldResources(done - 1) && renderer.megaBufferStats().capacityBytes == 64 * mib,
            "World release must reject an outstanding fence");
    require(renderer.releaseWorldResources(done) && renderer.megaBufferStats().capacityBytes == 8 * mib,
            "Drained world release must restore the 8 MiB pool");
    std::cout << "PASS VRAM maintenance: compaction=24 moves, idle Mega=64 MiB, world release=8 MiB, upload=4 MiB\n";

    if (!gpu.software) {
        V2GpuRenderer growth(gpu.device.Get(), RenderMode::StandaloneViewer, 128 * mib);
        growth.setWorldEpoch(1);
        constexpr auto localBudget = 8ULL << 30;
        growth.setSimulatedBudgetBytes(localBudget, 0);
        reset();
        const auto fence = gpu.nextFence + 1;
        mesh.channels[0].resize(8 * mib / sizeof(CompactQuad), quad);
        for (int i = 0; i < 16; ++i) {
            ++mesh.key.x;
            require(growth.upsertNode(gpu.list.Get(), 1, mesh, fence), "Fill the 128 MiB arena");
        }
        // The logical growth allowance is nonzero, but after the host reserve
        // the full replacement cannot fit alongside the existing allocation.
        growth.setSimulatedBudgetBytes(localBudget, localBudget - 300 * mib);
        ++mesh.key.x;
        require(!growth.upsertNode(gpu.list.Get(), 1, mesh, fence) && growth.megaBufferStats().capacityBytes == 128 * mib,
                "Do not grow a committed arena without room for the full replacement");
        growth.setSimulatedBudgetBytes(localBudget, 0);
        require(growth.upsertNode(gpu.list.Get(), 1, mesh, fence) && growth.megaBufferStats().capacityBytes == 192 * mib,
                "A 128 MiB arena should take a 64 MiB growth step");
        growth.collectCompleted(gpu.runAndWait());
        std::cout << "PASS Mega-Buffer 128 -> 192 MiB incremental growth and full replacement headroom\n";
    }
    gpu.checkDebugClean();
}

void testArkeListCache() {
    using namespace horizon::rd::live::arke_state;
    struct FakeList {
        void** table;
        unsigned queries{};
        static HRESULT STDMETHODCALLTYPE query(FakeList* self, REFIID iid, void** out) {
            ++self->queries;
            if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
            *out = self;
            return S_OK;
        }
        static ULONG STDMETHODCALLTYPE release(FakeList*) { return 1; }
        auto list() { return reinterpret_cast<ID3D12GraphicsCommandList*>(this); }
    };
    std::array<void*, 3> vtable{reinterpret_cast<void*>(&FakeList::query), nullptr,
                                reinterpret_cast<void*>(&FakeList::release)};
    std::vector<FakeList> lists(kMaxOpenLists + 1, FakeList{vtable.data()});
    clearOpenLists();
    resetForNewList(lists[0].list(), nullptr);
    resetForNewList(lists[1].list(), nullptr);
    for (unsigned i = 0; i < 4; ++i)
        require(bool(find(lists[i].list())) == (i < 2), "Prime two positive and two negative entries");
    std::array<unsigned, 4> counts{};
    for (unsigned i = 0; i < 4; ++i) counts[i] = lists[i].queries;
    for (unsigned round = 0; round < 64; ++round) {
        for (unsigned i : {2u, 0u, 3u, 1u})
            require(bool(find(lists[i].list())) == (i < 2) && lists[i].queries == counts[i],
                    "Four hot positive and negative hits must skip IUnknown queries across interleaved lists");
    }
    std::jthread registerMissing([&] { resetForNewList(lists[2].list(), nullptr); });
    registerMissing.join();
    require(find(lists[2].list()) != nullptr, "Cross-thread publication invalidates a cached negative");
    std::jthread clear([] { clearOpenLists(); });
    clear.join();
    require(!find(lists[0].list()) && !find(lists[2].list()), "Cross-thread clear invalidates cached positives");
    for (auto& list : lists) resetForNewList(list.list(), nullptr);
    {
        std::shared_lock lock(listMutex);
        require(openLists.size() == kMaxOpenLists, "Arke shadow list storage is bounded");
    }
    require(!find(lists.back().list()), "An overflow list must use the untracked path");
    clearOpenLists();
    std::cout << "PASS Arke 4-slot cache, zero warm IUnknown queries, cross-thread invalidation and open-list cap\n";
}

void testResourceBarrierFilter() {
    using List = ID3D12GraphicsCommandList;
    const auto attachment = [](const D3D12_RESOURCE_DESC&) { return false; };
    const auto observeLive = [&](UINT count, const D3D12_RESOURCE_BARRIER* input) {
        return horizon::rd::probe::observeHook<&List::ResourceBarrier, true>(attachment, count, input);
    };
    std::array<D3D12_RESOURCE_BARRIER, 3> barriers{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    require(!observeLive(0, nullptr) && !observeLive(2, barriers.data()) && observeLive(3, barriers.data()) &&
                horizon::rd::probe::observeHook<&List::ResourceBarrier, false>(attachment, 2U, barriers.data()),
            "Live metadata should skip UAV/aliasing barriers without filtering them out of topology capture");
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
        OwnedVoxelNode canopy{};
        canopy.materialPalette = {"minecraft:air", "minecraft:oak_leaves", "minecraft:copper_grate"};
        canopy.voxels.resize(kNodeVoxelCount);
        // The upper leaf meets one edge of each target's top face.
        for (unsigned x : {4u, 12u}) {
            canopy.voxels[voxelIndex(x, 5, 5)].materialId = x == 4 ? 1 : 2;
            canopy.voxels[voxelIndex(x + 1, 6, 5)].materialId = 1;
        }
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(canopy.view(), colors, styles);
        unsigned checked{};
        for (const auto packed : mesh.channels[unsigned(MaterialChannel::Cutout)]) {
            const auto q = unpackQuad(packed);
            if (q.face != FaceDir::PosY || q.y != 5) continue;
            const auto flags = styles.entries()[q.styleId].channelAndFlags >> 8U;
            require(bool(flags & kStyleFlagFoliage) == (q.x == 4), "Only leaf cubes carry the foliage material");
            require((std::ranges::max(q.cornerAo) > 0) == (q.x == 4),
                    "A leaf must shade the canopy without making the neighboring grate opaque");
            ++checked;
        }
        require(checked == 2, "Both cutout top faces must remain visible");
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
            require(((style.channelAndFlags >> 8U) & kStyleFlagGrass) == (q.x == 2 ? kStyleFlagGrass : 0U),
                    "Only grass blades should use the grass-specific alpha test, not sunflower blades");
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
                const float expectedAo = vertex.localPos[1] == 1.0F ? 0.4F : 0.0F;
                require(std::abs(vertex.ao - expectedAo) < 1e-5F, "Plant AO darkens roots only, without a band at the upper sprite");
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
    for (UINT adapterIdx = 0; ;) {
    GpuHarness gpu(adapterIdx);
    testArkeHostState(gpu);
    renderer_overhaul::run(gpu);
    if (adapterIdx == 1 || forceWarp()) testGpuMemoryMaintenance(gpu);
    if (adapterIdx == 1) mesh_indirect::run(gpu);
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
        renderer.setSimulatedBudgetBytes(renderer.megaBufferStats().liveUsedBytes / 2);
        const auto shrunk = renderer.budget();
        require(shrunk.simulated && shrunk.underPressure && shrunk.errorScale > 1.0F,
                "Simulated VRAM shrink must trigger pressure and relax distant errorScale");
        constexpr std::uint64_t mib = 1ULL << 20;
        constexpr std::uint64_t budget = 8ULL << 30;
        constexpr std::array modes{VramBudgetMode::Low, VramBudgetMode::Auto, VramBudgetMode::High, VramBudgetMode::Ultra};
        constexpr std::array<std::uint64_t, 4> caps{192 * mib, 384 * mib, 640 * mib, 1024 * mib};
        renderer.setSimulatedBudgetBytes(budget, 2ULL << 30);
        for (std::size_t i = 0; i < modes.size(); ++i) {
            require(renderer.refreshBudget(nullptr, modes[i]).poolTargetBytes == caps[i],
                    "Each VRAM mode must apply its own pool ceiling");
        }
        constexpr auto freeBytes = 420 * mib;
        renderer.setSimulatedBudgetBytes(budget, budget - freeBytes);
        for (std::size_t i = 0; i < modes.size(); ++i) {
            const auto reserve = (i < 2 ? 256 : 384) * mib;
            const auto pressure = renderer.refreshBudget(nullptr, modes[i]);
            require(pressure.poolTargetBytes == renderer.megaBufferStats().capacityBytes + (freeBytes - reserve) / 2 &&
                        pressure.underPressure,
                    "Every VRAM mode must respond to free bytes and preserve host reserve");
        }
        renderer.setSimulatedBudgetBytes(budget, budget);
        for (const auto mode : modes)
            require(renderer.refreshBudget(nullptr, mode).poolTargetBytes <= renderer.megaBufferStats().capacityBytes,
                    "An exhausted local budget must prevent all new pool growth");
        renderer.setSimulatedBudgetBytes(1 * mib, 0);
        require(renderer.refreshBudget(nullptr, VramBudgetMode::Ultra).poolTargetBytes <= mib,
                "A DXGI budget smaller than a page still caps the target");
        require(nodeStreamBudgetBytes(VramBudgetMode::Low) == (128u << 20) &&
                nodeStreamBudgetBytes(VramBudgetMode::Auto) == (256u << 20) &&
                nodeStreamBudgetBytes(VramBudgetMode::High) == (512u << 20) &&
                nodeStreamBudgetBytes(VramBudgetMode::Ultra) == (1024u << 20), "CPU streaming limits by VRAM mode");
        renderer.refreshBudget();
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
        // 合成测试把第七子区分别标为有、无父面，独立验证接管判定。
        parentMesh.faceOctants = 0xFFU;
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

        testTexturedRidges(gpu, false);
        testBalancedLodDistribution(gpu, makeV2Cam(128,40,-1));
        testPartialWallCoverage(gpu, makeV2Cam(32, 24, -65), att, clr.Color, colorTex.Get(), colors);

        const auto stPartial = renderer.lastFrameStats();
        const auto reqs = renderer.takePageRequests();
        require(stPartial.drawnNodes == 1 && stPartial.lodSkipped == 4,
                "When children are incomplete, parent must draw as fallback and children must be skipped (no double-draw)");
        require(!reqs.empty() && reqs[0].worldEpoch == 20 && reqs[0].missingChildMask == 0xF0U,
                "GPU must emit PageMissRequest with exact missing octant mask (0xF0) and epoch");

        const auto drawLodUpdate = [&](auto&& upload) {
            check(gpu.alloc->Reset(), "Reset LOD update alloc");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset LOD update list");
            const auto fence = gpu.nextFence + 1;
            upload(fence);
            att.submissionFence = fence;
            gpu.list->ClearRenderTargetView(att.rtv, clr.Color, 0, nullptr);
            renderer.recordPass(gpu.list.Get(), vClose, att, opts, gpu.queue.Get());
            gpu.runAndWait();
            renderer.collectCompleted(fence);
            return renderer.lastFrameStats();
        };

        // Finish residency, but leave octant 7 with neither geometry nor proof of emptiness.
        NodeQuadMesh unresolved{};
        unresolved.key = childOf(parentMesh.key, 7);
        unresolved.revision = 1;
        const auto stUnresolved = drawLodUpdate([&](std::uint64_t fence) {
            for (std::uint8_t oct = 4; oct < 7; ++oct) {
                NodeQuadMesh kid = fixture.meshes[1];
                kid.key = childOf(parentMesh.key, oct);
                kid.childMask = 0;
                require(renderer.upsertNode(gpu.list.Get(), 20, kid, fence), "Upload drawable LOD0 child");
            }
            require(renderer.upsertNode(gpu.list.Get(), 20, unresolved, fence), "Upload unresolved LOD0 child");
        });
        const auto unresolvedReqs = renderer.takePageRequests();
        require(renderer.megaBufferStats().residentNodes == 9 && stUnresolved.drawnNodes == 1 &&
                    stUnresolved.lodSkipped == 8,
                "An active zero-quad child without known emptiness must keep only the parent drawn");
        require(stUnresolved.pageMissCount == 1 && unresolvedReqs.size() == 1 &&
                    unresolvedReqs[0].worldEpoch == 20 && unresolvedReqs[0].nodeKey == parentMesh.key &&
                    unresolvedReqs[0].missingChildMask == 0x80U,
                "Page miss must report only the unresolved resident octant");

        opts.waitForFineCoverage = true;
        const auto stFinePriority = drawLodUpdate([](auto) {});
        const auto finePriorityRequests = renderer.takePageRequests();
        require(stFinePriority.selectedNodesByLod[0] == 7 && stFinePriority.selectedNodesByLod[1] == 0 &&
                finePriorityRequests.size() == 1 && finePriorityRequests.front().missingChildMask == 0x80U,
                "Fine-first mode must draw ready siblings and request the gap without drawing the coarse parent");
        opts.waitForFineCoverage = false;
        std::cout << "PASS fine-first missing coverage feedback without coarse draw\n";

        const auto stRestoredReady = drawLodUpdate([](auto) {});
        require(stRestoredReady.drawnNodes == 1 && stRestoredReady.pageMissCount == 1,
                "A resident but unresolved child must keep the coarse cover on the next frame");
        require(renderer.takePageRequests().size() == 1, "An unresolved octant must continue requesting detail");
        std::cout << "PASS resident pages cannot retire unresolved coarse coverage\n";

        // 升降时缺页不能造成父级提前消失，也不能停止请求缺页。
        for (const double y : {24.0, 48.0, 12.0, 24.0}) {
            vClose = makeV2Cam(32.0, y, -30.0);
            const auto moving = drawLodUpdate([](auto) {});
            const auto requests = renderer.takePageRequests();
            require(moving.selectedNodesByLod[1] == 1 && moving.selectedNodesByLod[0] == 0 &&
                        requests.size() == 1 && requests.front().missingChildMask == 0x80U,
                    "Vertical motion with incomplete fine coverage must keep the parent and request the gap");
        }
        std::cout << "PASS vertical motion retains terrain while the fine octant is missing\n";

        auto sampledAir = unresolved;
        sampledAir.airWithUnknown = true;
        const auto stProtected = drawLodUpdate([&](auto fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, sampledAir, fence), "Upload partially sampled air");
        });
        require(stProtected.drawnNodes == 1 && renderer.takePageRequests().size() == 1,
                "Partially sampled air must not remove parent faces in a covered octant");
        auto noUpperFaces = parentMesh;
        noUpperFaces.faceOctants = 0x7f;
        const auto stFineHandoff = drawLodUpdate([&](auto fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, noUpperFaces, fence), "Upload parent geometry coverage proof");
        });
        require(stFineHandoff.selectedNodesByLod[0] == 7 && stFineHandoff.selectedNodesByLod[1] == 0 &&
                    renderer.takePageRequests().empty(), "Uncovered air octant must not block drawable siblings");
        // 固定驻留数据和机位，只转视角；可见细级不能重新被粗父级覆盖。
        for (const float yaw : {-0.05F, 0.05F, 0.0F}) {
            vClose = makeV2Cam(32.0, 24.0, -30.0, yaw);
            const auto turned = drawLodUpdate([](auto) {});
            require(turned.selectedNodesByLod[0] != 0 && turned.selectedNodesByLod[1] == 0,
                    "Turning at a fixed position must retain the fine handoff in view");
        }
        require(drawLodUpdate([&](auto fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, parentMesh, fence), "Restore parent octant coverage");
        }).drawnNodes == 1, "Restoring coverage must restore protection");
        require(renderer.takePageRequests().size() == 1, "Restoring parent coverage must request the unresolved child");
        std::cout << "PASS partially sampled air handoff respects parent face coverage\n";

        auto emptyChild = unresolved;
        ++emptyChild.revision;
        emptyChild.knownEmpty = true;
        const auto stEmpty = drawLodUpdate([&](std::uint64_t fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, emptyChild, fence), "Upload known-empty LOD0 child");
        });
        require(stEmpty.lodSkipped == 1 && stEmpty.drawnNodes == 7 && stEmpty.pageMissCount == 0 &&
                    renderer.takePageRequests().empty(),
                "An explicitly known-empty child must allow the parent to yield without drawing or requesting it");

        VoxelNode sealedVoxel;
        sealedVoxel.key = unresolved.key;
        sealedVoxel.revision = emptyChild.revision + 1;
        sealedVoxel.materialPalette.insert(sealedVoxel.materialPalette.end(), {"minecraft:stone", "minecraft:deepslate"});
        sealedVoxel.palette = {{.materialId = 1}, {.materialId = 2}};
        sealedVoxel.bits = 1;
        sealedVoxel.words.assign(kNodeVoxelCount / 64, 0xAAAAAAAAAAAAAAAAULL);
        NodeNeighbors sealedHalo;
        sealedHalo.faces.fill(&sealedVoxel);
        QuadStyleTable sealedStyles;
        const auto sealedChild = buildNodeQuadMesh(sealedVoxel, sealedHalo, colors, sealedStyles);
        require(sealedChild.enclosedSolid && !sealedChild.hasGeometry() && !sealedChild.knownEmpty,
                "Mixed buried cells must produce sealed coverage from the actual mesher");
        const auto stSealed = drawLodUpdate([&](std::uint64_t fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, sealedChild, fence), "Upload sealed LOD0 child");
        });
        require(stSealed.selectedNodesByLod[0] == 7 && stSealed.selectedNodesByLod[1] == 0 &&
                    stSealed.pageMissCount == 0 && renderer.takePageRequests().empty(),
                "A sealed solid child must not trap seven drawable siblings behind a coarse parent");

        auto drawableChild = fixture.meshes[1];
        drawableChild.key = unresolved.key;
        drawableChild.revision = sealedChild.revision + 1;
        drawableChild.childMask = 0;
        auto incompleteDrawable = drawableChild;
        incompleteDrawable.hasUnobservedBoundary = true;
        const auto stIncompleteDrawable = drawLodUpdate([&](auto fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, incompleteDrawable, fence), "Upload fine child with unresolved boundary");
        });
        require(stIncompleteDrawable.selectedNodesByLod[1] == 1 && stIncompleteDrawable.selectedNodesByLod[0] == 0,
                "A drawable child with unresolved boundary must not replace a parent covering that octant");
        const auto boundaryRequests = renderer.takePageRequests();
        require(boundaryRequests.size() == 1 && boundaryRequests.front().missingChildMask == 0x80,
                "A partially drawable leaf must request its missing source samples");
        std::cout << "PASS coverage rejects drawable child with unresolved boundary\n";
        ++drawableChild.revision;
        const auto stComplete = drawLodUpdate([&](std::uint64_t fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, drawableChild, fence), "Replace with drawable LOD0 child");
        });
        require(stComplete.lodSkipped == 1 && stComplete.drawnNodes == 8 && stComplete.pageMissCount == 0 &&
                    renderer.takePageRequests().empty(),
                "Once all 8 children are drawable, parent must yield atomically with zero page-miss requests");
        vClose = makeV2Cam(32.0, 48.0, -30.0);
        const auto stEvicted = drawLodUpdate([&](auto fence) {
            renderer.removeNode(20, drawableChild.key, fence);
        });
        const auto evictedRequests = renderer.takePageRequests();
        require(stEvicted.selectedNodesByLod[1] == 1 && stEvicted.selectedNodesByLod[0] == 0 &&
                    evictedRequests.size() == 1 && evictedRequests.front().missingChildMask == 0x80U,
                "Evicting a fine child during ascent must restore exactly one covering parent");
        vClose = makeV2Cam(32.0, 12.0, -30.0);
        const auto stReturned = drawLodUpdate([&](auto fence) {
            require(renderer.upsertNode(gpu.list.Get(), 20, drawableChild, fence), "Reload evicted child during descent");
        });
        require(stReturned.selectedNodesByLod[0] == 8 && stReturned.selectedNodesByLod[1] == 0 &&
                    renderer.takePageRequests().empty(), "Reloading the child must hand off without double draw");
        vClose = makeV2Cam(32.0, 24.0, -30.0);
        std::cout << "PASS vertical LOD handoff through eviction and reload\n";

        {
            // 逐簇：粗页在两个八分区有面，只有一个子区已有可画细页时，粗页只应画剩下的簇。
            V2GpuRenderer partial(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
            partial.setWorldEpoch(24);
            partial.setStyleTable(fixture.styles);
            NodeQuadMesh coarse{};
            coarse.key = {0xCAFEULL, 0, 2, 0, 0, 0};
            coarse.revision = 1;
            coarse.childMask = 0x01; // Only octant 0 is indexed, but octant 1 still owns a coarse face.
            coarse.minCell = {0, 0, 0};
            coarse.maxCell = {20, 2, 2};
            coarse.channels[0] = {
                packQuad(UnpackedQuad{.x = 1, .y = 1, .z = 1, .width = 2, .height = 2, .face = FaceDir::NegZ}),
                packQuad(UnpackedQuad{.x = 17, .y = 1, .z = 1, .width = 2, .height = 2, .face = FaceDir::NegZ}),
            };
            require(rebuildOctantClusters(coarse), "Coarse fixture must cluster by octant");
            require(coarse.octantQuadCount(0, 0) == 1 && coarse.octantQuadCount(0, 1) == 1,
                    "Coarse fixture must place one quad in each of two octants");
            auto fine = coarse;
            fine.key = childOf(coarse.key, 0);
            fine.childMask = 0;
            fine.channels[0] = {packQuad(UnpackedQuad{.x = 1, .y = 1, .z = 1, .width = 2, .height = 2, .face = FaceDir::NegZ})};
            require(rebuildOctantClusters(fine), "Leaf fixture carries no clusters");
            check(gpu.alloc->Reset(), "Reset cluster alloc");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset cluster list");
            const auto testFence = gpu.nextFence + 1;
            require(partial.upsertNode(gpu.list.Get(), 24, coarse, testFence), "Upload coarse cluster page");
            require(partial.upsertNode(gpu.list.Get(), 24, fine, testFence), "Upload fine child");
            auto clusterAtt = att;
            clusterAtt.submissionFence = testFence;
            auto clusterOpts = opts;
            clusterOpts.subdividePxSq = 4.0F;
            clusterOpts.coarsenPxSq = 2.5F;
            partial.recordPass(gpu.list.Get(), makeV2Cam(16., 16., -20.), clusterAtt, clusterOpts, gpu.queue.Get());
            gpu.runAndWait();
            partial.collectCompleted(testFence);
            const auto clustered = partial.lastFrameStats();
            std::cout << "  cluster probe: nodes=" << clustered.drawnNodes << " draws=" << clustered.indirectDraws[0]
                      << " quads=" << clustered.drawnQuads[0] << " skipped=" << clustered.lodSkipped << "\n";
            // 粗页只画未让位的那一个簇，细页画自己的整页：两次绘制、两个四边形，而不是整页粗几何。
            require(clustered.drawnNodes == 2 && clustered.indirectDraws[0] == 2 &&
                        clustered.drawnQuads[0] == 2,
                    "A yielded octant must stop the coarse page from redrawing that cluster");
            const auto unmatched = partial.takePageRequests();
            require(unmatched.size() == 1 && unmatched.front().missingChildMask == 2u,
                    "The unindexed coarse cluster must remain visible and request its own fine data");
            std::cout << "PASS partial octant yield draws only the unmatched clusters\n";
        }

        {
            V2GpuRenderer rotation(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
            rotation.setWorldEpoch(21);
            rotation.setStyleTable(fixture.styles);
            NodeQuadMesh parent{};
            parent.key = {0xCAFEULL, 0, 1, 0, 0, 0};
            parent.revision = 1;
            parent.childMask = 1;
            parent.minCell = {0, 0, 0};
            parent.maxCell = {2, 1, 1};
            const auto quad = packQuad(UnpackedQuad{.width = 1, .height = 1, .face = FaceDir::NegZ});
            parent.channels[0] = {quad};
            auto child = parent;
            child.key = childOf(parent.key, 0);
            child.childMask = 0;
            child.channels[0].push_back(packQuad(UnpackedQuad{.x = 1, .width = 1, .height = 1, .face = FaceDir::NegZ}));
            auto rotationOpts = opts;
            rotationOpts.subdividePxSq = 22.0F;
            rotationOpts.coarsenPxSq = 17.5F;
            auto rotationAtt = att;
            const auto draw = [&](double cameraZ, float yaw, bool upload = false) {
                check(gpu.alloc->Reset(), "Reset rotation alloc");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset rotation list");
                const auto fence = gpu.nextFence + 1;
                if (upload) {
                    require(rotation.upsertNode(gpu.list.Get(), 21, parent, fence), "Upload rotation parent");
                    require(rotation.upsertNode(gpu.list.Get(), 21, child, fence), "Upload rotation child");
                }
                rotationAtt.submissionFence = fence;
                rotation.recordPass(gpu.list.Get(), makeV2Cam(0.0, 0.0, cameraZ, yaw), rotationAtt, rotationOpts, gpu.queue.Get());
                gpu.runAndWait();
                rotation.collectCompleted(fence);
                const auto stats = rotation.lastFrameStats();
                require(stats.drawnNodes == 1 && stats.lodSkipped == 1 && stats.frustumCulled == 0,
                        "Rotation LOD fixture must keep exactly one in-view level selected");
                return stats.drawnQuads[0];
            };
            // 旧 clip-W 误差在两种朝向约为 16.6 和 21.6 px²，足以跨过滞回区间。
            require(draw(-100.0, 0.0F, true) == 1 && draw(-100.0, 0.50F) == 1 && draw(-100.0, 0.0F) == 1,
                    "Rotating a fixed camera must not switch LOD for a visible node");
            require(draw(-75.0, 0.50F) == 2 && draw(-92.0, 0.0F) == 2 && draw(-100.0, 0.0F) == 1,
                    "Actual translation must refine and coarsen through both hysteresis thresholds");
            rotationOpts.subdividePxSq = 15.0F;
            rotationOpts.coarsenPxSq = 12.0F;
            require(draw(-100.0, 0.0F) == 2 && draw(-100.0, 0.50F) == 2 && draw(-100.0, 0.0F) == 2,
                    "Normalized radial error bound must retain finer geometry at a fixed camera distance");
            rotationOpts.subdividePxSq = 100.0F;
            rotationOpts.coarsenPxSq = 80.0F;
            require(draw(-100.0, 0.0F) == 1, "Control scene must use the coarse level");
            rotationOpts.blockDetailDistance = 600.0F;
            require(draw(-100.0, 0.0F) == 2, "A normal camera must resolve block detail before zoom");
            std::cout << "PASS fixed-camera finer selection and translation through GPU LOD hysteresis\n";
        }

        {
            V2GpuRenderer edge(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
            edge.setWorldEpoch(21);
            edge.setStyleTable(fixture.styles);
            NodeQuadMesh parent{};
            parent.key = {0xCAFEULL, 0, 1, 0, 0, 0};
            parent.revision = 1;
            parent.childMask = 0x03;
            parent.minCell = {7, 6, 24};
            parent.maxCell = {10, 10, 25};
            parent.channels[0] = {packQuad(UnpackedQuad{.x=7, .y=6, .z=24, .width=3, .height=4, .face=FaceDir::NegZ})};
            auto child = parent;
            child.key = childOf(parent.key, 0);
            child.childMask = 0;
            child.minCell = {14, 12, 10};
            child.maxCell = {20, 20, 11};
            child.channels[0] = {packQuad(UnpackedQuad{.x=14, .y=12, .z=10, .width=6, .height=8, .face=FaceDir::NegZ})};
            auto edgeOptions = opts;
            edgeOptions.enableHiZ = false;
            edgeOptions.traceSelectedKeys = true;
            edgeOptions.watchedNode = std::array<std::int32_t, 5>{child.key.dimension, child.key.lod,
                child.key.x, child.key.y, child.key.z};
            auto edgeAtt = att;
            std::vector<std::uint8_t> coarseOnlyPixels;
            struct EdgeCase { float radius; bool diagonal, square; unsigned expectedLod; bool independentChild{}; };
            for (const auto [radius, diagonal, square, level, independentChild] : std::array{
                     EdgeCase{48.F, false, false, 0}, EdgeCase{100.F, false, false, 1},
                     EdgeCase{48.F, false, false, 0}, EdgeCase{70.F, true, false, 0},
                     EdgeCase{70.F, true, true, 1}, EdgeCase{70.F, true, false, 0},
                     EdgeCase{100.F, false, false, 1, true}}) {
                check(gpu.alloc->Reset(), "Reset edge alloc");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset edge list");
                const auto fence = gpu.nextFence + 1;
                if (edge.megaBufferStats().residentNodes == 0) {
                    require(edge.upsertNode(gpu.list.Get(), 21, parent, fence), "Upload edge parent");
                    require(edge.upsertNode(gpu.list.Get(), 21, child, fence), "Upload edge child");
                }
                if (independentChild) {
                    auto staleParent = parent;
                    staleParent.revision++;
                    staleParent.childMask = 0x02;
                    staleParent.faceOctants = 0xf0; // Coarse surface in the upper Z half only.
                    require(edge.upsertNode(gpu.list.Get(), 21, staleParent, fence), "Upload parent without fine octant");
                }
                edgeOptions.maxRadiusBlocks = radius;
                edgeOptions.retainCaptureStats = independentChild;
                edgeAtt.submissionFence = fence;
                edge.requestCutTrace();
                auto edgeView = diagonal ? makeV2Cam(-40., 16., -12., 0.76F) : makeV2Cam(16., 16., -20.);
                edgeView.terrainRadius = square ? radius : 0.F;
                edgeView.depthCameraQpc = static_cast<std::int64_t>(fence * 10);
                edgeView.latestCameraQpc = edgeView.depthCameraQpc + 3;
                gpu.list->ClearRenderTargetView(edgeAtt.rtv, clr.Color, 0, nullptr);
                edge.recordPass(gpu.list.Get(), edgeView, edgeAtt, edgeOptions, gpu.queue.Get());
                const auto submittedEye = edgeView.cameraPosDouble;
                edgeView.cameraPosDouble[1] += 100.; // 录制后修改调用方相机，不得污染异步回读。
                gpu.runAndWait();
                edge.collectCompleted(fence);
                const auto stats = edge.lastFrameStats();
                const auto capture = edge.takeCaptureStats();
                require(capture.has_value() == independentChild, "Only the requested submission may retain capture stats");
                if (capture) require(capture->submissionFence == fence && capture->worldEpoch == 21 &&
                    capture->depthCameraQpc == stats.depthCameraQpc && capture->watchedSelected,
                    "Capture must retain the watched decision from its exact GPU submission");
                require(!edge.takeCaptureStats(), "Capture stats must be consumed once");
                require(stats.submissionFence == fence && stats.worldEpoch == 21 &&
                            stats.depthCameraQpc == static_cast<std::int64_t>(fence * 10) &&
                            stats.latestCameraQpc == stats.depthCameraQpc + 3 && stats.cameraPosition == submittedEye,
                        "GPU readback must retain the submitting camera and fence");
                std::array<std::uint32_t, 2> expectedKeys{};
                for (const auto& entry : edge.cutTrace()) {
                    const auto hash = static_cast<std::uint32_t>(NodeKeyHash{}(entry.key));
                    expectedKeys[0] ^= hash;
                    expectedKeys[1] += hash * (hash | 1u);
                }
                require(stats.selectedKeyFingerprint == expectedKeys, "GPU selected-key fingerprint must match the expected cut");
                require(stats.watchedNode == edgeOptions.watchedNode && stats.watchedResident &&
                            stats.watchedSelected == (independentChild || level == 0),
                        "Watched GPU page must distinguish resident fallback suppression from selection");
                require(stats.watchedSelected ? stats.watchedSkipReason == 0 :
                            stats.watchedSkipReason == 3 || stats.watchedSkipReason == 6,
                        "Watched GPU decision must report ancestor suppression, not culling");
                if (radius == 100.F && !diagonal) {
                    auto pixels = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    if (!independentChild) {
                        coarseOnlyPixels = std::move(pixels);
                    } else {
                        require(coarseOnlyPixels.size() == pixels.size(), "Missing same-pose coarse pixel control");
                        unsigned newlyCovered = 0;
                        for (std::size_t i = 0; i < pixels.size(); i += 4) {
                            if (std::memcmp(coarseOnlyPixels.data() + i, coarseOnlyPixels.data(), 4) == 0 &&
                                std::memcmp(pixels.data() + i, coarseOnlyPixels.data(), 4) != 0) ++newlyCovered;
                        }
                        require(newlyCovered > 100, "An independent child must actually cover previously clear pixels");
                        std::cout << "PASS independent fine page reaches final color (new pixels=" << newlyCovered << ")\n";
                    }
                }
                if (independentChild) {
                    require(stats.drawnNodes == 2 && stats.selectedNodesByLod[0] == 1 && stats.selectedNodesByLod[1] == 1 &&
                                edge.cutTrace().size() == 2,
                            "An older parent with neither child nor face coverage in the octant must not suppress new detail");
                    continue;
                }
                require(stats.drawnNodes == 1 && stats.selectedNodesByLod[level] == 1 &&
                            edge.cutTrace().size() == 1 && edge.cutTrace().front().key.lod == level,
                        "A radius-culled parent must not suppress a visible child; an eligible parent retains coverage");
            }
            std::cout << "PASS culled ancestor does not suppress valid fine terrain\n";
        }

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
        {
            // The simplified parent is behind the host plane, but its finer surface is in front.
            V2GpuRenderer split(gpu.device.Get(), RenderMode::StandaloneViewer, 4ULL * 1024ULL * 1024ULL);
            split.setWorldEpoch(23);
            split.setStyleTable(fixture.styles);
            NodeQuadMesh coarse{};
            coarse.key = {0xCAFEULL, 0, 1, 0, 0, 0};
            coarse.revision = 1;
            coarse.childMask = 0x03;
            coarse.minCell = {7, 6, 24};
            coarse.maxCell = {10, 10, 25};
            coarse.channels[0] = {packQuad(UnpackedQuad{.x=7, .y=6, .z=24, .width=3, .height=4, .face=FaceDir::NegZ})};
            auto fine = coarse;
            fine.key = childOf(coarse.key, 0);
            fine.childMask = 0;
            fine.minCell = {14, 12, 10};
            fine.maxCell = {20, 20, 11};
            fine.channels[0] = {packQuad(UnpackedQuad{.x=14, .y=12, .z=10, .width=6, .height=8, .face=FaceDir::NegZ})};
            check(gpu.alloc->Reset(), "Reset split Hi-Z allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset split Hi-Z list");
            D3D12_CLEAR_VALUE planeClear{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
            planeClear.DepthStencil = {0.9973F, 0};
            auto planeDepth = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, 1,
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &planeClear);
            ComPtr<ID3D12DescriptorHeap> planeDsv, planeSrv;
            check(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&planeDsv)), "split Hi-Z DSV");
            check(gpu.device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&planeSrv)), "split Hi-Z SRV");
            gpu.device->CreateDepthStencilView(planeDepth.Get(), &dsvd, planeDsv->GetCPUDescriptorHandleForHeapStart());
            gpu.device->CreateShaderResourceView(planeDepth.Get(), &srvd, planeSrv->GetCPUDescriptorHandleForHeapStart());
            gpu.list->ClearDepthStencilView(planeDsv->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH,
                planeClear.DepthStencil.Depth, 0, 0, nullptr);
            auto planeToSrv = dToSrv;
            planeToSrv.Transition.pResource = planeDepth.Get();
            gpu.list->ResourceBarrier(1, &planeToSrv);
            const auto fence = gpu.nextFence + 1;
            require(split.upsertNode(gpu.list.Get(), 23, coarse, fence), "Upload occluded coarse page");
            require(split.upsertNode(gpu.list.Get(), 23, fine, fence), "Upload visible fine page");
            auto splitAtt = att;
            splitAtt.sceneDepthSrv = planeSrv->GetCPUDescriptorHandleForHeapStart();
            splitAtt.submissionFence = fence;
            auto splitOpts = opts;
            splitOpts.watchedNode = std::array<std::int32_t, 5>{0, 0, 0, 0, 0};
            auto splitView = makeV2Cam(16., 16., -20.);
            splitView.enableDepthCompare = true;
            // 先清除上一帧颜色；否则选中计数无法证明本次细页写入了像素。
            gpu.list->ClearRenderTargetView(splitAtt.rtv, clr.Color, 0, nullptr);
            split.recordPass(gpu.list.Get(), splitView, splitAtt, splitOpts, gpu.queue.Get());
            gpu.runAndWait();
            split.collectCompleted(fence);
            const auto s = split.lastFrameStats();
            require(s.hiZCulled == 1 && s.drawnNodes == 1 && s.watchedSelected,
                    "Hi-Z occluded coarse fallback must not suppress the visible fine page");
            const auto pixels = readbackRgba(gpu, colorTex.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
            unsigned covered = 0;
            for (std::size_t i = 0; i < pixels.size(); i += 4) {
                bool changed = false;
                for (unsigned ch = 0; ch < 3; ++ch)
                    changed |= std::abs(int(pixels[i + ch]) - int(std::lround(clr.Color[ch] * 255.F))) > 1;
                covered += changed;
            }
            require(covered > 100, "Visible fine page must change final color after the clear");
            std::cout << "PASS Hi-Z occluded fallback retains visible fine terrain (pixels=" << covered << ")\n";
        }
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
        // The intermediate page can be evicted while the older grandparent still
        // contains a coarse face in that octant, even if its child bit is absent.
        check(gpu.alloc->Reset(), "Reset face-only ancestor allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset face-only ancestor list");
        const auto fFaceOnly = gpu.nextFence + 1;
        ++grandparent.revision;
        grandparent.childMask = 0;
        grandparent.faceOctants = 1;
        require(renderer.upsertNode(gpu.list.Get(), 20, grandparent, fFaceOnly), "Upload face-only grandparent");
        att.submissionFence = fFaceOnly;
        renderer.requestCutTrace();
        renderer.recordPass(gpu.list.Get(), vClose, att, opts, gpu.queue.Get());
        gpu.runAndWait();
        renderer.collectCompleted(fFaceOnly);
        const auto faceOnly = renderer.lastFrameStats();
        require(faceOnly.drawnNodes == 1 && faceOnly.selectedNodesByLod[2] == 1 &&
                    renderer.cutTrace().size() == 1 && renderer.cutTrace().front().key == grandparent.key,
                "Face-only grandparent must not double draw an overlapping fine branch across an evicted middle page");
        std::cout << "PASS face-only grandparent protects coverage across an evicted middle page\n";
        // A resident meshless middle level must not trap selection at the coarse draw.
        // Force the threshold between LOD2 and LOD1 at equal radial distance so the
        // middle level cannot simply depend on its own ordinary subdivision decision.
        renderer.setWorldEpoch(22);
        att.sceneDepthSrv = {};
        att.sceneDepthComputeReadable = false;
        const float focalPx = std::abs(vClose.lodProjReverseZ[5]) * vClose.viewport.Height * 0.5F;
        opts.subdividePxSq = opts.coarsenPxSq = 9.0F * focalPx * focalPx / (30.0F * 30.0F);
        NodeQuadMesh coarse{};
        coarse.key = {0xCAFEULL, 0, 2, 0, 0, 0};
        coarse.revision = 1;
        coarse.childMask = 0x01U;
        coarse.minCell = {8, 6, 0};
        coarse.maxCell = {9, 7, 1};
        coarse.channels[0] = {packQuad(UnpackedQuad{.x = 8, .y = 6, .width = 1, .height = 1, .face = FaceDir::NegZ})};
        NodeQuadMesh middle{};
        middle.key = childOf(coarse.key, 0);
        middle.revision = 1;
        middle.childMask = 0x03U;
        auto fine0 = coarse;
        fine0.key = childOf(middle.key, 0);
        fine0.childMask = 0;
        fine0.minCell = {16, 20, 8};
        fine0.maxCell = {18, 21, 9};
        fine0.channels[0] = {
            packQuad(UnpackedQuad{.x = 16, .y = 20, .z = 8, .width = 1, .height = 1, .face = FaceDir::NegZ}),
            packQuad(UnpackedQuad{.x = 17, .y = 20, .z = 8, .width = 1, .height = 1, .face = FaceDir::NegZ}),
        };
        auto fine1 = fine0;
        fine1.key = childOf(middle.key, 1);
        opts.watchedNode = std::array<std::int32_t, 5>{middle.key.dimension, middle.key.lod,
            middle.key.x, middle.key.y, middle.key.z};
        const auto stMissingFine = drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            require(renderer.upsertNode(gpu.list.Get(), 22, fine0, fence), "Upload first fine descendant");
            require(renderer.upsertNode(gpu.list.Get(), 22, middle, fence), "Upload meshless middle level");
            require(renderer.upsertNode(gpu.list.Get(), 22, coarse, fence), "Upload coarse fallback");
        });
        const auto fineReqs = renderer.takePageRequests();
        require(stMissingFine.drawnNodes == 1 && stMissingFine.drawnQuads[0] == 1,
                "An incomplete meshless branch must retain only the coarse fallback draw");
        require(fineReqs.size() == 1 && fineReqs[0].worldEpoch == 22 && fineReqs[0].nodeKey == middle.key &&
                    fineReqs[0].missingChildMask == 0x02U,
                "Request the missing fine descendant, not the already-resident meshless node");
        const auto stFine = drawLodUpdate([&](std::uint64_t fence) {
            require(renderer.upsertNode(gpu.list.Get(), 22, fine1, fence), "Upload requested fine descendant");
        });
        require(stFine.selectedNodesByLod[0] == 2 && stFine.selectedNodesByLod[2] == 0,
                "LOD diagnostics must show the fine cut replacing its coarse fallback");
        require(stFine.drawnNodes == 2 && stFine.drawnQuads[0] == 4 && stFine.pageMissCount == 0 &&
                    renderer.takePageRequests().empty(),
                "A fully covered meshless branch must select its descendants, even below its error threshold");
        const auto middleWatch = opts.watchedNode;
        opts.watchedNode = std::array<std::int32_t, 5>{coarse.key.dimension, coarse.key.lod,
            coarse.key.x, coarse.key.y, coarse.key.z};
        const auto stDeeper = drawLodUpdate([](std::uint64_t) {});
        require(stDeeper.watchedSkipReason == 4 &&
                    stDeeper.watchedChildMasks == std::array<std::uint8_t, 5>{1,1,1,0,1},
                "Selected grandchildren must mark their containing octant without marking the direct child selected");
        opts.watchedNode = middleWatch;
        const auto stFineEvicted = drawLodUpdate([&](std::uint64_t fence) {
            renderer.removeNode(22, fine1.key, fence);
        });
        require(stMissingFine.watchedChildMasks == std::array<std::uint8_t, 5>{3,1,1,0,0} &&
                    stFine.watchedChildMasks == std::array<std::uint8_t, 5>{3,3,3,3,0} &&
                    stFineEvicted.watchedChildMasks == std::array<std::uint8_t, 5>{3,1,1,0,0},
                "Watched direct-child masks must describe the same-frame fallback and handoff");
        opts.watchedNode.reset();
        std::cout << "PASS watched child masks distinguish missing, selected and evicted fine pages\n";
        const auto evictedReqs = renderer.takePageRequests();
        require(stFineEvicted.drawnNodes == 1 && stFineEvicted.drawnQuads[0] == 1 && evictedReqs.size() == 1 &&
                    evictedReqs[0].nodeKey == middle.key && evictedReqs[0].missingChildMask == 0x02U,
                "Evicting fine coverage must restore the coarse fallback and request the missing descendant again");
        const auto stNoDrawableFallback = drawLodUpdate([&](std::uint64_t fence) {
            renderer.removeNode(22, coarse.key, fence);
        });
        const auto partialReqs = renderer.takePageRequests();
        require(stNoDrawableFallback.drawnNodes == 1 && stNoDrawableFallback.drawnQuads[0] == 2 &&
                    partialReqs.size() == 1 && partialReqs[0].nodeKey == middle.key &&
                    partialReqs[0].missingChildMask == 0x02U && std::isfinite(partialReqs[0].priorityPxSq) &&
                    partialReqs[0].priorityPxSq < opts.subdividePxSq,
                "Without a drawable fallback, draw the known descendant and request only missing coverage at real priority");
        std::cout << "PASS meshless middle-level fallback, descendant requests, refinement and eviction\n";

        renderer.setWorldEpoch(25);
        coarse.childMask = 0x03U;
        middle.childMask = 0x01U;
        middle.minCell = {16, 12, 0};
        middle.maxCell = {17, 13, 1};
        middle.channels[0] = {packQuad(UnpackedQuad{.x = 16, .y = 12, .width = 1, .height = 1, .face = FaceDir::NegZ})};
        opts.subdividePxSq = opts.coarsenPxSq = 0.01F;
        const auto prefetch = drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            require(renderer.upsertNode(gpu.list.Get(), 25, coarse, fence), "Upload covering root");
            require(renderer.upsertNode(gpu.list.Get(), 25, middle, fence), "Upload ready intermediate sibling");
        });
        const auto prefetchRequests = renderer.takePageRequests();
        require(prefetch.drawnNodes == 1 && prefetch.selectedNodesByLod[2] == 1 &&
                    prefetchRequests.size() == 2 &&
                    std::ranges::any_of(prefetchRequests, [&](const auto& r) {
                        return r.nodeKey == middle.key && r.missingChildMask == 1;
                    }), "Keep coarse coverage, but request fine terrain from the ready sibling while the other waits");
        const auto handoff = drawLodUpdate([&](std::uint64_t fence) {
            auto emptySibling = NodeQuadMesh{};
            emptySibling.key = childOf(coarse.key, 1);
            emptySibling.revision = 1;
            emptySibling.knownEmpty = true;
            require(renderer.upsertNode(gpu.list.Get(), 25, emptySibling, fence), "Resolve delayed sibling");
            require(renderer.upsertNode(gpu.list.Get(), 25, fine0, fence), "Upload prefetched leaf");
        });
        require(handoff.drawnNodes == 1 && handoff.selectedNodesByLod[0] == 1 && handoff.pageMissCount == 0,
                "Handoff must jump directly from LOD2 to the already prepared leaf without double drawing");
        std::cout << "PASS fine prefetch while coarse ancestor retains coverage\n";

        renderer.setWorldEpoch(23);
        auto behind = middle;
        behind.key = {0xCAFEULL, 0, 1, 0, 0, -6};
        behind.childMask = 1;
        behind.minCell = {15, 11, 0};
        behind.maxCell = {17, 13, 2};
        behind.channels[0] = {packQuad(UnpackedQuad{.x = 15, .y = 11, .width = 1, .height = 1, .face = FaceDir::NegZ})};
        opts.maxRadiusBlocks = 512.0F;
        opts.subdividePxSq = 0.01F;
        opts.coarsenPxSq = 0.005F;
        const auto outsideView = drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            require(renderer.upsertNode(gpu.list.Get(), 23, behind, fence), "Upload distant out-of-view parent");
        });
        const auto offscreenRequests = renderer.takePageRequests();
        require(outsideView.drawnNodes == 0 && outsideView.frustumCulled == 1 &&
                    offscreenRequests.size() == 1 && offscreenRequests[0].nodeKey == behind.key &&
                    offscreenRequests[0].missingChildMask == 1 && offscreenRequests[0].prefetch,
                "Live radius must request fine coverage behind a stationary camera without drawing off-screen");
        opts.maxRadiusBlocks = 256.0F;
        const auto outsideRadius = drawLodUpdate([](std::uint64_t) {});
        require(outsideRadius.drawnNodes == 0 && renderer.takePageRequests().empty(),
                "Off-screen prefetch must respect the configured radius");
        opts.maxRadiusBlocks = 4096.0F;
        drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            behind.key.z = -16;
            require(renderer.upsertNode(gpu.list.Get(), 23, behind, fence), "Upload distant off-screen fine parent");
        });
        require(renderer.takePageRequests().empty(), "Distant fine prefetch must leave capacity for the current view");
        drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            behind.key.lod = 3;
            behind.key.z = -4;
            require(renderer.upsertNode(gpu.list.Get(), 23, behind, fence), "Upload coarse parent at the same distance");
        });
        require(!renderer.takePageRequests().empty(), "Distant coarse coverage must still prefetch for turns");
        std::cout << "PASS stationary off-screen refinement request inside live radius\n";

        renderer.setWorldEpoch(24);
        constexpr int requestCount = 513;
        opts.maxRadiusBlocks = 4096.0F;
        opts.subdividePxSq = opts.coarsenPxSq = 0.0001F;
        const auto flood = drawLodUpdate([&](std::uint64_t fence) {
            renderer.clearNodes(fence);
            for (int i = 0; i < requestCount; ++i) {
                behind.key = {0xCAFEULL, 0, 1, i % 8 - 4, i / 64 - 4, (i / 8) % 8 - 4};
                require(renderer.upsertNode(gpu.list.Get(), 24, behind, fence), "Upload request saturation fixture");
            }
        });
        const auto firstWindow = renderer.takePageRequests();
        require(flood.pageMissCount == 512 && firstWindow.size() == 512,
                "A saturated frame must stay within the readback budget");
        drawLodUpdate([](std::uint64_t) {});
        const auto secondWindow = renderer.takePageRequests();
        std::set<NodeKey> requested;
        for (const auto& req : firstWindow) requested.insert(req.nodeKey);
        for (const auto& req : secondWindow) requested.insert(req.nodeKey);
        require(requested.size() == requestCount,
                "Persistent misses must not starve other nodes while the camera is stationary");
        std::cout << "PASS saturated page requests rotate within budget without camera movement\n";

        renderer.setWorldEpoch(25);
        vClose = makeV2Cam(32, 64, 0);
        vClose.proj[0] *= 5; vClose.proj[5] *= 5;
        vClose.lodProjReverseZ[0] *= 5; vClose.lodProjReverseZ[5] *= 5;
        const NodeKey zoomTarget{0xCAFEULL, 0, 1, 0, 0, 5};
        const auto scoped = drawLodUpdate([&](auto fence) {
            renderer.clearNodes(fence);
            for (int i = 0; i < 512; ++i) {
                behind.key = {0xCAFEULL, 0, 1, i % 8 - 4, i / 64 - 4, (i / 8) % 8 - 12};
                require(renderer.upsertNode(gpu.list.Get(), 25, behind, fence), "Upload off-axis zoom fixture");
            }
            behind.key = zoomTarget;
            require(renderer.upsertNode(gpu.list.Get(), 25, behind, fence), "Upload zoom target after the rotation window");
        });
        const auto zoomRequests = renderer.takePageRequests();
        require(scoped.pageMissCount <= 512 && std::ranges::any_of(zoomRequests, [&](auto const& req) {
            return req.nodeKey == zoomTarget && !req.prefetch;
        }), "Scoped view must request its visible target before the rotating window reaches it");
        std::cout << "PASS scoped page requests reach the visible target on the first readback\n";
        std::cout << "PASS B2 Parent/Child LOD swap, PageMissRequest (0xF0), Hi-Z occlusion (8/8 culled, gpuMs="
                  << stHiZ.gpuTotalMs << ")\n";
    }

    // --- B3: 3-Mode Host Splice/Composite Acceptance (Classic 1x/2x MSAA/No-Depth, Deferred HDR, Arke) ---
    {
        const auto fixture = makeJointV2FixtureScene(colors, 0x1234ULL);
        const auto runMode = [&](RenderMode mode, DXGI_FORMAT rtvFmt, UINT samples, bool hasSrvDepth,
                                 bool hwDsv, bool flipY, bool srgbOut, float radScale, const char* label,
                                 SunShadowQuality shadows = SunShadowQuality::Low,
                                 LodRenderScale lodScale = LodRenderScale::Native) {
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

            V2PassOptions pass{};
            pass.quality.sunShadows = shadows;
            pass.quality.lodRenderScale = lodScale;
            renderer.recordPass(gpu.list.Get(), v, att, pass, gpu.queue.Get());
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
            return bytes;
        };

        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, false, true, 1.0F,
                "Classic 1x SRV Standard-Z");
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, false, true, 1.0F,
                "Classic 1x SRV 75% Scale", SunShadowQuality::Low, LodRenderScale::Quality75);
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, false, true, 1.0F,
                "Classic 1x SRV 50% Scale", SunShadowQuality::Low, LodRenderScale::Performance50);
        const auto classicLow = runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 2, false, true,
                                        false, true, 1.0F, "Classic 2x MSAA HW-DSV");
        const auto classicOff = runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 2, false, true,
                                        false, true, 1.0F, "Classic 2x MSAA shadows off", SunShadowQuality::Off);
        require(classicLow != classicOff, "HW depth composite must apply the sun shadow");
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, true, false, true, 1.0F,
                "Classic 4x MSAA HW-DSV (live attachment sample count)");

        // Classic HW-DSV: both live clear-only and the optional fog-band path
        // must distinguish untouched depth from the last occupied D24 step.
        for (const UINT sampleCount : {2u, 4u}) {
            V2GpuRenderer msaaR(gpu.device.Get(), RenderMode::VanillaClassicDx12, 4ULL * 1024ULL * 1024ULL);
            msaaR.setWorldEpoch(1);
            msaaR.setStyleTable(fixture.styles);
            D3D12_CLEAR_VALUE clrC{};
            clrC.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            clrC.Color[0] = 0.04F; clrC.Color[1] = 0.08F; clrC.Color[2] = 0.16F; clrC.Color[3] = 1.0F;
            auto colorTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, sampleCount,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &clrC);
            auto resolved = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr);
            D3D12_CLEAR_VALUE clrSkyD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
            clrSkyD.DepthStencil = {1.0F, 0};
            D3D12_CLEAR_VALUE clrFgD{DXGI_FORMAT_D24_UNORM_S8_UINT, {}};
            const float occupiedDepth = std::nextafter(1.0F, 0.0F);
            clrFgD.DepthStencil = {occupiedDepth, 0};
            auto skyDepthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, sampleCount,
                                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrSkyD);
            auto fgDepthTex = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_R24G8_TYPELESS, sampleCount,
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

            const auto runMsaaCase = [&](D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle, float clearDepthVal, bool uploadNodes,
                                         UINT occupiedSamples = 0, std::vector<std::uint8_t>* rgba = nullptr,
                                         const NodeQuadMesh* changedPage = nullptr, bool evict = false,
                                         std::vector<float>* lodDepth = nullptr) {
                check(gpu.alloc->Reset(), "Reset msaa2 alloc");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset msaa2 list");
                const auto fM = gpu.nextFence + 1;
                if (uploadNodes) {
                    for (const auto& m : fixture.meshes) {
                        require(msaaR.upsertNode(gpu.list.Get(), 1, m, fM), "MSAA2 node upload failed");
                    }
                }
                if (changedPage) {
                    if (evict) msaaR.removeNode(1, changedPage->key, fM);
                    else require(msaaR.upsertNode(gpu.list.Get(), 1, *changedPage, fM), "Restore missing fixture page");
                }
                gpu.list->ClearRenderTargetView(rtvH->GetCPUDescriptorHandleForHeapStart(), clrC.Color, 0, nullptr);
                gpu.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, clearDepthVal, 0, 0, nullptr);
                std::optional<decltype(gpu.drawOccluder(dsvHandle, W, H, sampleCount))> mixed;
                if (occupiedSamples) {
                    mixed = gpu.drawOccluder(dsvHandle, W, H, sampleCount, occupiedDepth, occupiedSamples);
                }
                HostFrameAttachments attM{};
                attM.rtv = rtvH->GetCPUDescriptorHandleForHeapStart();
                attM.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
                attM.hostDsv = dsvHandle;
                attM.hostDsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                attM.hostSampleCount = sampleCount;
                attM.submissionFence = fM;
                V2PassOptions oM{};
                oM.enableHiZ = true;
                oM.enableLodSelection = false;
                std::optional<ClearDepthSample> depthSample;
                if (lodDepth) {
                    depthSample.emplace(gpu.device.Get(), W, H, DXGI_SAMPLE_DESC{sampleCount, 0});
                    depthSample->prepareLodDepth(gpu.device.Get());
                    require(depthSample->prepareColor(gpu.device.Get(), colorTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM),
                        "Expected supported Classic color attachment");
                    depthSample->record(gpu.list.Get(), dsvHandle);
                    attM.inspectLodDepthContext = &*depthSample;
                    attM.inspectLodDepth = [](ID3D12GraphicsCommandList* list, ID3D12Resource* opaque,
                                              ID3D12Resource* transparent, void* context) noexcept {
                        static_cast<ClearDepthSample*>(context)->recordLodDepth(list, opaque, transparent);
                    };
                }
                msaaR.recordPass(gpu.list.Get(), vM, attM, oM, gpu.queue.Get());
                if (depthSample) depthSample->recordColor(gpu.list.Get());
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
                if (rgba) *rgba = bytes;
                if (lodDepth) {
                    require(depthSample->readColor() == bytes, "Same-submission Classic color must match the reference resolve");
                    *lodDepth = depthSample->readLodDepth();
                    require(lodDepth->size() == W * H && std::ranges::all_of(*lodDepth, [](float z) {
                        return std::isfinite(z) && z >= 0.F && z <= 1.F;
                    }), "Expected complete reverse-Z depth attachment capture");
                    const auto counts = depthSample->readCounts();
                    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
                        const unsigned expected = x < W / 2 ? 4 - std::popcount(occupiedSamples) : 4;
                        require(counts[y * W + x] == expected, "Native clear mask must match the same submission");
                    }
                }
                return drawn;
            };
            const auto skyFilled = runMsaaCase(skyDsv, 1.0F, true);
            const auto fgWrites = runMsaaCase(fgDsv, occupiedDepth, false);
            require(fgWrites == 0 && skyFilled == 41899,
                    "Classic MSAA sky remainder must fill sky but preserve the last occupied D24 step");
            vM.classicFogDistance = 16.0F;
            vM.blendLodAtVanillaEdge = false;
            const auto liveSkyFilled = runMsaaCase(skyDsv, 1.0F, false);
            const auto liveFgWrites = runMsaaCase(fgDsv, occupiedDepth, false);
            require(liveFgWrites == 0 && liveSkyFilled == skyFilled,
                    "Classic MSAA live clear-only must preserve the last occupied D24 step without losing sky coverage");
            std::cout << "PASS B3 Classic " << sampleCount << "x MSAA exact D24 ownership (skyFilled="
                      << liveSkyFilled << ")\n";
            if (sampleCount == 4) {
                std::vector<std::uint8_t> sky, foreground, mixedEdge;
                runMsaaCase(skyDsv, 1.0F, false, 0, &sky);
                runMsaaCase(fgDsv, occupiedDepth, false, 0, &foreground);
                // Write native depth to 1, 2 and 3 samples of the same pixel in turn.
                for (UINT occupied : {1u, 2u, 3u}) {
                    runMsaaCase(skyDsv, 1.0F, false, (1u << occupied) - 1, &mixedEdge);
                    unsigned tested = 0;
                    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
                        const auto i = (y * W + x) * 4;
                        if (x < W / 2 && std::abs(int(sky[i]) - int(foreground[i])) > 8) ++tested;
                        for (unsigned c = 0; c < 3; ++c) {
                            const auto j = i + c;
                            const int expected = x < W / 2
                                ? (sky[j] * (4 - occupied) + foreground[j] * occupied + 2) / 4
                                : sky[j];
                            require(std::abs(int(mixedEdge[j]) - expected) <= 1,
                                    "Classic mixed MSAA pixel must fill only its clear samples");
                        }
                    }
                    require(tested > 100, "Mixed MSAA fixture needs visible terrain behind the native mask");
                }
                std::cout << "PASS B3 Classic 4x MSAA mixed native/sky depth at 1/2/3 occupied samples\n";

                // 原版实机使用强类型 D24，不建立深度 SRV。逐样本比较后仅解析颜色掩码。
                auto typedDepth = makeTex(gpu.device.Get(), W, H, DXGI_FORMAT_D24_UNORM_S8_UINT, 4,
                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clrSkyD);
                gpu.device->CreateDepthStencilView(typedDepth.Get(), &dsvd, skyDsv);
                const ClearDepthSample probe(gpu.device.Get(), W, H, {4, 0});
                for (UINT occupied = 0; occupied <= 4; ++occupied) {
                    check(gpu.alloc->Reset(), "Reset clear-depth probe allocator");
                    check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset clear-depth probe list");
                    gpu.list->ClearDepthStencilView(skyDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0F, 0, 0, nullptr);
                    std::optional<decltype(gpu.drawOccluder(skyDsv, W, H, 4))> native;
                    if (occupied) native = gpu.drawOccluder(skyDsv, W, H, 4, occupiedDepth, (1u << occupied) - 1u);
                    probe.record(gpu.list.Get(), skyDsv);
                    gpu.runAndWait();
                    const auto mask = probe.readCounts();
                    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
                        const auto expected = x < W / 2 ? 4 - occupied : 4;
                        require(mask[y * W + x] == expected,
                            "Typed D24 clear probe must count only exact clear samples");
                    }
                }
                gpu.device->CreateDepthStencilView(skyDepthTex.Get(), &dsvd, skyDsv);
                gpu.device->CreateRenderTargetView(colorTex.Get(), nullptr, rtvH->GetCPUDescriptorHandleForHeapStart());
                std::cout << "PASS typed D24 4x hardware probe counts 0..4 clear samples without depth SRV\n";

                // 同一相机与原版深度：仅逐出并恢复一个远景页，读回每帧最终颜色。
                constexpr UINT nativeSamples = 0x03;
                const auto& page = fixture.meshes.at(1);
                std::vector<std::uint8_t> before, missingPage, restoredPage, fullyNative;
                std::vector<float> beforeDepth, missingDepth, restoredDepth;
                runMsaaCase(skyDsv, 1.0F, false, nativeSamples, &before, nullptr, false, &beforeDepth);
                runMsaaCase(skyDsv, 1.0F, false, nativeSamples, &missingPage, &page, true, &missingDepth);
                const auto missingStats = msaaR.lastFrameStats();
                runMsaaCase(skyDsv, 1.0F, false, nativeSamples, &restoredPage, &page, false, &restoredDepth);
                require(restoredDepth == beforeDepth, "Restoring page must recover the original LOD depth");
                const auto restoredStats = msaaR.lastFrameStats();
                require(missingStats.drawnNodes + 1 == restoredStats.drawnNodes && restoredPage == before,
                        "Restoring a missing page must recover the original selection count and color");
                runMsaaCase(fgDsv, occupiedDepth, false, 0, &fullyNative);
                unsigned recoveredUnderMixedDepth = 0, recoveredFromClearLodDepth = 0;
                for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W / 2; ++x) {
                    const auto i = (y * W + x) * 4;
                    if (std::memcmp(missingPage.data() + i, fullyNative.data() + i, 3) == 0 &&
                        std::memcmp(restoredPage.data() + i, missingPage.data() + i, 3) != 0) {
                        for (unsigned c = 0; c < 3; ++c) {
                            const auto j = i + c;
                            const int expected = (sky[j] + foreground[j] + 1) / 2;
                            require(std::abs(int(restoredPage[j]) - expected) <= 1,
                                    "Restored page must fill only the clear samples of the fixture pixel");
                        }
                        if (missingDepth[i / 4] == 0.F && restoredDepth[i / 4] > 0.F)
                            ++recoveredFromClearLodDepth;
                        ++recoveredUnderMixedDepth;
                    }
                }
                require(recoveredUnderMixedDepth > 100 && recoveredFromClearLodDepth > 100,
                        "Page must recover both empty LOD depth and final color under mixed native depth");
                std::cout << "PASS B3 Classic 4x MSAA restored page fills mixed-depth pixels="
                          << recoveredUnderMixedDepth << " recoveredFromClearLodDepth="
                          << recoveredFromClearLodDepth << "\n";
            }
        }
        runMode(RenderMode::VanillaClassicDx12, DXGI_FORMAT_R8G8B8A8_UNORM, 1, false, false, false, true, 1.0F,
                "Classic No-Depth Fallback");
        const auto hdrLow = runMode(RenderMode::VanillaDeferredHdr, DXGI_FORMAT_R11G11B10_FLOAT, 1, true, false,
                                    false, false, 0.24F, "Vibrant Visuals Deferred HDR (R11G11B10F)");
        const auto hdrOff = runMode(RenderMode::VanillaDeferredHdr, DXGI_FORMAT_R11G11B10_FLOAT, 1, true, false,
                                    false, false, 0.24F, "Vibrant Visuals shadows off", SunShadowQuality::Off);
        require(hdrLow != hdrOff, "HDR SRV composite must apply the sun shadow");
        runMode(RenderMode::VanillaRayTracedComposite, DXGI_FORMAT_R8G8B8A8_UNORM, 1, false, true,
                false, true, 1.0F, "Vanilla DXR composite", SunShadowQuality::High);
        runMode(RenderMode::ArkeL1Composite, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true, false, true, true, 1.0F,
                "Arke L1 Composite (FlipY + HostSky)");

        // ArkeShaderpack RGBA32F export ABI: verify (0,0) radius header, opaque/cutout material packing,
        // positive viewDepth, and BLUE-only negative water packing preserving submerged bed R/G/A!
        {
            V2GpuRenderer spRenderer(gpu.device.Get(), RenderMode::ArkeShaderpack, 4ULL * 1024ULL * 1024ULL);
            spRenderer.setWorldEpoch(1);
            auto glassColors = colors;
            auto glassMaterial = glassColors.lookup("minecraft:blue_stained_glass");
            glassMaterial.faces.fill(1u | kFaceGlass);
            auto grassMaterial = glassColors.lookup("minecraft:short_grass");
            auto fernMaterial = glassColors.lookup("minecraft:fern");
            grassMaterial.faces.fill(2049u | kFaceCutout);
            fernMaterial.faces.fill(3u | kFaceCutout);
            glassColors.replaceOverrides({{"minecraft:blue_stained_glass", glassMaterial},
                                         {"minecraft:short_grass", grassMaterial}, {"minecraft:fern", fernMaterial},
                                         {"minecraft:tall_grass", grassMaterial}});
            auto glassFixture = makeJointV2FixtureScene(glassColors,0x1234ULL);
            auto& surfaceNode = glassFixture.nodes[1];
            const auto grassId = static_cast<std::uint16_t>(surfaceNode.materialPalette.size());
            surfaceNode.materialPalette.emplace_back("minecraft:short_grass");
            surfaceNode.materialPalette.emplace_back("minecraft:fern");
            for (int x = 10; x < 22; ++x)
                surfaceNode.voxels[voxelIndex(x, 5, 1)].materialId = grassId + (x & 1);
            // The tall-grass halves deliberately collide with v1's emitter and foliage codes.
            struct Swatch { const char* name; std::uint8_t shape{}; };
            constexpr Swatch swatches[]{
                {"minecraft:tall_grass",0xc0}, {"minecraft:tall_grass",0xc1}, {"minecraft:sand"},
                {"minecraft:packed_ice"}, {"minecraft:red_sand"}, {"minecraft:quartz_block"},
                {"minecraft:oxidized_copper"}, {"minecraft:lightning_rod"}, {"minecraft:torch"},
                {"minecraft:snow_block"}, {"minecraft:sea_lantern"}
            };
            for (unsigned i=0; i<std::size(swatches); ++i) {
                const auto id = static_cast<std::uint16_t>(surfaceNode.materialPalette.size());
                surfaceNode.materialPalette.emplace_back(swatches[i].name);
                auto& cell = surfaceNode.voxels[voxelIndex(6+2*i,11,2)];
                cell.materialId = id;
                cell.shape = swatches[i].shape;
            }
            const auto below = glassFixture.nodes[0].view();
            const auto east = glassFixture.nodes[2].view();
            std::array<const VoxelNodeView*, 6> neighbours{};
            neighbours[static_cast<unsigned>(FaceDir::NegY)] = &below;
            neighbours[static_cast<unsigned>(FaceDir::PosX)] = &east;
            glassFixture.meshes[1] = buildNodeQuadMesh(surfaceNode.view(neighbours), glassColors, glassFixture.styles);
            auto atlas = std::make_shared<FaceTextureAtlas>();
            atlas->faces.emplace_back().fill(0x66ff0000u); // Blue with the stock texture's 102/255 interior alpha.
            atlas->faces.emplace_back();
            atlas->faces.emplace_back().fill(0x380000ffu); // Red fern fringe, below even the coarse mip cutoff.
            atlas->faces.resize(2049);
            atlas->faces.back().fill(0xff00ff00u); // Grass on page 1, slice 0.
            spRenderer.setTextureAtlas(atlas);
            spRenderer.setStyleTable(glassFixture.styles);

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
            for (const auto& m : glassFixture.meshes) {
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

            // Disabling AO may clear only the occlusion byte on non-water surface pixels.
            check(gpu.alloc->Reset(), "Reset Arke quality allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Arke quality list");
            attSp.submissionFence = gpu.nextFence + 1;
            oSp.quality.aoStrength = 0;
            oSp.quality.waterQuality = WaterQuality::Ultra;
            oSp.quality.sunShadows = SunShadowQuality::Ultra;
            oSp.quality.detailSharpen = false;
            spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(attSp.submissionFence);
            const auto aoOff = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
            auto expected = px;
            unsigned shadedPixels{};
            for (auto& pixel : expected) {
                if (pixel[3] <= 0 || pixel[2] < 0) continue; // header, sky or packed water
                const auto bits = static_cast<unsigned>(pixel[2]);
                shadedPixels += (bits >> 16) != 0;
                pixel[2] = static_cast<float>(bits & 65535u);
            }
            require(shadedPixels > 0 && std::memcmp(expected.data(), aoOff.data(), aoOff.size()) == 0,
                    "AO off must clear occlusion and preserve every other Arke byte");
            oSp.quality = {};

            // Render exactly the same view with the extended single-texture contract.
            // Apart from the advertised format and the material byte, compare every bit.
            using namespace horizon::rd::live;
            constexpr float legacyClear[]{0.125F,0.25F,0.5F,0};
            constexpr float materialClear[]{0.125F,0.375F,0.5F,0};
            constexpr float unrelatedClear[]{0.125F,0.375F,0.5F,1};
            static_assert(shaderpackClearPayload(legacyClear) == ShaderpackPayload::Legacy);
            static_assert(shaderpackClearPayload(materialClear) == ShaderpackPayload::MaterialIds);
            static_assert(shaderpackClearPayload(unrelatedClear) == ShaderpackPayload::None);
            static_assert(shaderpackClearPayload(nullptr) == ShaderpackPayload::None);
            check(gpu.alloc->Reset(), "Reset material ID allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset material ID list");
            attSp.submissionFence = gpu.nextFence + 1;
            attSp.shaderpackMaterialIds = true;
            spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(attSp.submissionFence);
            const auto materialBytes = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
            std::vector<std::array<float,4>> materialPx(px.size());
            std::memcpy(materialPx.data(),materialBytes.data(),materialBytes.size());
            std::array<unsigned,256> materialCounts{};
            for (std::size_t i=0; i<px.size(); ++i) {
                auto actual = materialPx[i];
                if (i == 4) {
                    require(actual[0] == 1 && px[i][0] == 0, "Material format advertised only for opt-in");
                    actual[0] = 0;
                } else if (actual[3] > 0 && actual[2] >= 0 && px[i][2] >= 0) {
                    const auto packed = static_cast<unsigned>(actual[2]);
                    const auto legacy = static_cast<unsigned>(px[i][2]) & 255u;
                    ++materialCounts[packed & 255u];
                    if (legacy == 4u) require((packed & 255u) == 5u, "Legacy foliage becomes Photon leaves");
                    if (legacy == 3u) require((packed & 255u) == 36u || (packed & 255u) == 32u,
                        "The legacy emitter kind covers both torch and sea lantern swatches");
                    if ((packed & 255u) >= 2u && (packed & 255u) <= 4u)
                        require(legacy == 1u, "All plant halves keep the old plant kind in legacy mode");
                    actual[2] = static_cast<float>((packed & ~255u) | legacy);
                }
                require(actual == px[i], "Non-material channels, water and sky must survive opt-in exactly");
            }
            for (const auto mask : {0,2,3,4,5,7,8,9,13,27,28,32,36,80,87})
                if (!materialCounts[mask]) throw std::runtime_error(std::format("Missing Photon GPU material {}", mask));
            attSp.shaderpackMaterialIds = false;

            constexpr float frontClear[]{0.125F,0.25F,0.75F,0};
            static_assert(shaderpackClearPayload(AttachmentName::Colortex17Main, legacyClear) == ShaderpackPayload::VoxyOpaque);
            static_assert(shaderpackClearPayload(AttachmentName::Colortex18Main, frontClear) == ShaderpackPayload::VoxyTranslucent);
            static_assert(shaderpackClearPayload(AttachmentName::Colortex17Main, frontClear) == ShaderpackPayload::None);
            static_assert(shaderpackClearPayload(AttachmentName::Colortex18Main, legacyClear) == ShaderpackPayload::None);
            static_assert(shaderpackClearPayload(AttachmentName::Colortex15Main, frontClear) == ShaderpackPayload::None);
            static_assert(shaderpackClearPayload(AttachmentName::Colortex19Main, legacyClear) == ShaderpackPayload::None);
            auto frontTarget = makeTex(gpu.device.Get(), W, H, spClr.Format, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_RENDER_TARGET, &spClr);
            ComPtr<ID3D12DescriptorHeap> frontHeap;
            check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&frontHeap)), "Voxy transparent RTV heap");
            attSp.shaderpackTranslucentTarget = frontTarget.Get();
            attSp.shaderpackTranslucentRtv = frontHeap->GetCPUDescriptorHandleForHeapStart();
            gpu.device->CreateRenderTargetView(frontTarget.Get(), nullptr, attSp.shaderpackTranslucentRtv);
            check(gpu.alloc->Reset(), "Reset Voxy allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Voxy list");
            attSp.submissionFence = gpu.nextFence + 1;
            // Match the intentionally wider legacy projection for the bitwise payload comparison.
            auto sameRaster = vSp;
            sameRaster.shaderpackReferenceView = vSp.view;
            for (unsigned row=0; row<4; ++row) {
                sameRaster.lodProjReverseZ[4*row] *= 1.0F/1.06F;
                sameRaster.lodProjReverseZ[4*row+1] *= 1.0F/1.06F;
            }
            spRenderer.recordPass(gpu.list.Get(), sameRaster, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(attSp.submissionFence);
            const auto layer = [&](ID3D12Resource* resource) {
                const auto bytes = readbackRgba(gpu, resource, W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
                std::vector<std::array<float,4>> pixels(W * H);
                std::memcpy(pixels.data(), bytes.data(), bytes.size());
                return pixels;
            };
            const auto bed = layer(spTarget.Get()), front = layer(frontTarget.Get());
            require(std::equal(bed.begin(), bed.begin()+7, front.begin()) && bed[0][0] == vSp.terrainRadius &&
                    bed[4][0] == 2 && bed[4][3] == -4096, "Both Voxy layers carry the same versioned camera header");
            unsigned underWater{}, glassPixels{}, checkedAo{};
            for (std::size_t i=7; i<bed.size(); ++i) {
                require(bed[i][2] >= 0 && front[i][2] >= 0, "Voxy alpha and AO words are independent unsigned RGB24 values");
                if (front[i][3] > 0) {
                    const auto word = static_cast<unsigned>(front[i][2]);
                    if (bed[i][3] > 0) require(front[i][3] <= bed[i][3], "Both depths must be linear with front nearest");
                    if (word >> 16 == 2 && bed[i][3] > front[i][3]) {
                        require((word & 255u) == 1u, "Water uses the Photon water material");
                        ++underWater;
                    }
                    if ((word & 255u) == 87u && ((word >> 8) & 255u) == 102u) ++glassPixels;
                } else if (bed[i][3] > 0 && materialPx[i][3] == bed[i][3] && materialPx[i][2] >= 0) {
                    const auto old = static_cast<unsigned>(materialPx[i][2]);
                    const auto word = static_cast<unsigned>(bed[i][2]);
                    require((word & 255u) == (old & 255u) && ((word>>8)&255u) == (old>>16) &&
                            bed[i][0] == materialPx[i][0] && bed[i][1] == materialPx[i][1],
                            "Voxy dry opaque pixel preserves full RGB, oct-normal, lights, AO and material");
                    if (old>>16) ++checkedAo;
                }
            }
            require(underWater && glassPixels && checkedAo, "Dual readback must include submerged beds, glass alpha and terrain AO");
            require(bed[5] == std::array<float,4>{1,0,0,-4097} && bed[6][3] == -4098,
                    "Cold Voxy export must advertise a full-resolution unjittered viewport");
            const auto projectionHeader = [&](const Matrix4& reference) {
                auto frame = vSp;
                frame.shaderpackReferenceView = reference;
                check(gpu.alloc->Reset(), "Reset Voxy guard allocator");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Voxy guard list");
                attSp.submissionFence = gpu.nextFence + 1;
                spRenderer.recordPass(gpu.list.Get(), frame, attSp, oSp, gpu.queue.Get());
                gpu.runAndWait();
                spRenderer.collectCompleted(attSp.submissionFence);
                return layer(spTarget.Get());
            };
            const auto still = projectionHeader(vSp.view)[1];
            unsigned largest = unsigned(std::max_element(still.begin(),still.begin()+3)-still.begin());
            require(std::abs(still[largest]/bed[1][largest]-1.06F) < 1e-5F,
                    "Same-frame Voxy must use every pixel of the native field of view");
            XMFLOAT4X4 rotated;
            XMStoreFloat4x4(&rotated, viewM * XMMatrixRotationY(0.2F));
            auto otherView = vSp.view;
            std::memcpy(otherView.data(), &rotated, sizeof(rotated));
            const auto moving = projectionHeader(otherView)[1];
            require(moving[largest] < still[largest], "Mouse motion widens the export");
            // Test the actual GPU header against four corners on both sides of a 30-degree reversal.
            const auto savedView = vSp;
            vSp.view = storeMatrix(XMMatrixIdentity());
            const auto wide = XMMatrixPerspectiveFovRH(XMConvertToRadians(70.0F),16.0F/9.0F,1,8192);
            vSp.proj = storeMatrix(wide);
            vSp.lodProjReverseZ = makeRhReverseZ(vSp.proj,1,8192);
            for (const float turn : {15.0F,30.0F,-30.0F}) {
                const auto header = projectionHeader(storeMatrix(XMMatrixRotationY(XMConvertToRadians(turn))));
                const auto axis = [&](unsigned index) {
                    const auto& h = header[index];
                    const unsigned s = static_cast<unsigned>(-1024-h[3]);
                    return XMVectorSet(s&1 ? -h[0]:h[0],s&2 ? -h[1]:h[1],s&4 ? -h[2]:h[2],0);
                };
                for (float delta : {turn,-turn}) for (float x : {-1.f,1.f}) for (float y : {-1.f,1.f}) {
                    const auto ray = XMVector3TransformNormal(XMVectorSet(x/vSp.proj[0],y/vSp.proj[5],-1,0),
                                                              XMMatrixRotationY(XMConvertToRadians(delta)));
                    const float w = XMVectorGetX(XMVector3Dot(ray,axis(3)));
                    require(w>0 && std::abs(XMVectorGetX(XMVector3Dot(ray,axis(1))))<w &&
                            std::abs(XMVectorGetX(XMVector3Dot(ray,axis(2))))<w,
                            "Guard must contain all four corners during a fast reversal");
                }
            }
            for (int i=0; i<2; ++i) projectionHeader(vSp.view);
            require(projectionHeader(vSp.view)[1][0] == vSp.proj[0], "Stationary guard returns to exactly 1:1 in three frames");
            // WO-P10D: Gentle 0.5-degree pan tightens guard-band expansion well above legacy (~0.925X / ~0.932Y) while keeping corners inside.
            const auto gentleHeader = projectionHeader(storeMatrix(XMMatrixRotationY(XMConvertToRadians(0.5F))));
            const float gentleScaleX = gentleHeader[1][0] / vSp.proj[0];
            const float gentleScaleY = gentleHeader[2][1] / vSp.proj[5];
            require(gentleScaleX > 0.95F && gentleScaleX < 1.0F && gentleScaleY > 0.96F && gentleScaleY < 1.0F,
                    "WO-P10D gentle pan guard must tighten well above the legacy 6% flat floor");
            for (int i=0; i<3; ++i) projectionHeader(vSp.view);
            vSp = savedView;
            // Feed a completed Photon frame through a genuine 1x1 RT -> readback copy.
            ComPtr<ID3D12DescriptorHeap> timingHeap;
            check(gpu.device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&timingHeap)), "Timing RTV heap");
            const auto timingRtv = timingHeap->GetCPUDescriptorHandleForHeapStart();
            attSp.shaderpackTimingState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            attSp.shaderpackIdentity = 17;
            auto sampleTiming = [&](const std::array<float,4>& packet, bool withCamera = false) {
                auto clear = spClr;
                std::copy(packet.begin(),packet.end(),clear.Color);
                auto timingTexture = makeTex(gpu.device.Get(), withCamera ? 2 : 1, 1, clear.Format, 1,
                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST, &clear);
                gpu.device->CreateRenderTargetView(timingTexture.Get(), nullptr, timingRtv);
                attSp.shaderpackTiming = timingTexture.Get();
                check(gpu.alloc->Reset(), "Reset timing allocator");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset timing list");
                // Supply real texels: a two-pixel camera packet has two distinct values.
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
                D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,0,256,1,1,1,DXGI_FORMAT_UNKNOWN,
                                         {1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR,D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> upload;
                check(gpu.device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,
                    nullptr,IID_PPV_ARGS(&upload)), "Create camera packet upload");
                const std::array<std::array<float,4>,2> texels{packet,{1,1,0.81F,1.54F}};
                void* mapped{};
                check(upload->Map(0,nullptr,&mapped), "Map camera packet");
                std::memcpy(mapped,texels.data(),sizeof(texels));
                upload->Unmap(0,nullptr);
                D3D12_TEXTURE_COPY_LOCATION src{upload.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                src.PlacedFootprint.Footprint = {clear.Format,withCamera ? 2u : 1u,1,1,256};
                D3D12_TEXTURE_COPY_LOCATION dst{timingTexture.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                gpu.list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
                D3D12_RESOURCE_BARRIER ready{};
                ready.Transition = {timingTexture.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET};
                gpu.list->ResourceBarrier(1,&ready);
                attSp.submissionFence = gpu.nextFence + 1;
                spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
                gpu.runAndWait();
                spRenderer.collectCompleted(attSp.submissionFence);
                return layer(spTarget.Get());
            };
            const float serial = layer(spTarget.Get())[4][2];
            sampleTiming({serial, 100, -0.75F, -8192});
            const auto timed = sampleTiming({serial + 1, 101, -0.75F, -8192});
            require(!spRenderer.shaderpackCameraFeedback(17).serial, "Old 1x1 packet cannot advertise a camera");
            const auto expectedPhase = [](float step) {
                const float v = 102.0F*step + 0.5F;
                return (2.0F*(v-std::floor(v))-1.0F)/float(W)/0.75F;
            };
            require(timed[5][0] == 0.75F && std::abs(timed[5][1]-expectedPhase(1.3247179572F)) < 1e-7F &&
                    std::abs(timed[5][2]-expectedPhase(1.7548776662F)) < 1e-7F,
                    "TAAU must rasterize the actual Photon frame in its scaled viewport");
            // WO-P10D: Verify Two-Phase Hi-Z renders identically under Arke/Photon TAAU scaled viewport (0.75x + subpixel jitter).
            {
                auto oSpTwoPhase = oSp;
                oSpTwoPhase.debugForceTwoPhaseHiZ = true;
                auto savedOpts = oSp;
                oSp = oSpTwoPhase;
                // Invalidate prevDepthUsable via resourceGeneration bump so Two-Phase Hi-Z executes in TAAU mode.
                ++attSp.resourceGeneration;
                const auto taauTwoPhase = sampleTiming({serial + 1, 101, -0.75F, -8192});
                require(taauTwoPhase[5][0] == 0.75F && taauTwoPhase[4][3] == -4096.0F,
                        "WO-P10D Two-Phase Hi-Z must preserve TAAU scaled viewport and Voxy header");
                unsigned taauBedPx{};
                for (std::size_t i = 7; i < taauTwoPhase.size(); ++i)
                    taauBedPx += (taauTwoPhase[i][3] > 0.0F);
                require(taauBedPx > 0, "WO-P10D Two-Phase Hi-Z in TAAU mode must produce valid terrain depth");
                oSp = savedOpts;
            }
            sampleTiming({serial + 2,102,0,-8192},true);
            const auto measured = spRenderer.shaderpackCameraFeedback(17);
            require(measured.serial == static_cast<unsigned>(serial+2) && measured.forward[2] == -1 &&
                    measured.focal == std::array<float,2>{0.81F,1.54F}, "New second texel carries exact focal lengths and facing");
            require(spRenderer.lastFrameStats().usedOpaqueHistory && spRenderer.compositeSurfaceBytes() == 0,
                    "Synchronized dual export must use prior opaque Hi-Z without color or translucent depth targets");
            ++attSp.shaderpackIdentity;
            const auto cold = sampleTiming({0,0,0,0});
            require(cold[5] == std::array<float,4>{1,0,0,-4097}, "A different pack cannot inherit the previous clock");
            attSp.shaderpackTiming = nullptr;
            attSp.shaderpackTranslucentTarget = nullptr;
            attSp.shaderpackTranslucentRtv = {};

            // 1) Header texel (0, 0) = (terrainRadius, 0, 0, 0)
            require(std::abs(px[0][0] - 2048.0F) < 1e-3F && px[0][1] == 0.0F && px[0][2] == 0.0F && px[0][3] == 0.0F,
                    "ArkeShaderpack header texel (0,0) must encode (terrainRadius, 0, 0, 0)");

            for (unsigned i = 1; i <= 3; ++i)
                require(px[i][3] <= -1024.0F && px[i][3] >= -1031.0F && px[i][2] >= 0,
                        "Arke direction rows must carry a signed projection marker and cannot be water");
            const auto unguarded = XMMatrixMultiply(viewM, revProj);
            require(px[4][2] == 0.0F && px[4][3] == -2048.0F, "Long-range water encoding must be advertised");
            XMStoreFloat4x4(&tmp, unguarded);
            for (unsigned row = 1; row <= 3; ++row) {
                const unsigned column = row == 3 ? 3 : row - 1;
                const float scale = row == 3 ? 1.0F : 1.0F/1.06F;
                const auto signs = static_cast<unsigned>(-1024.0F - px[row][3]);
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float value = (signs & (1u << axis)) ? -px[row][axis] : px[row][axis];
                    require(std::abs(value - tmp.m[axis][column] * scale) < 1e-5F,
                            "Arke export must describe the widened raster projection, without scaling view depth");
                }
            }
            std::size_t opaquePx = 0, cutoutPx = 0, waterOverBedPx = 0;
            unsigned leastGrassAo = 255, mostGrassAo = 0;
            const auto redFringe = [](const std::array<float,4>& p) {
                return p[3] > 0 && p[2] >= 0 && (static_cast<unsigned>(p[2]) & 255u) == 1u &&
                       p[0] > 0 && static_cast<unsigned>(p[0]) <= 255u;
            };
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
                    if (mat == 1u && rgb24 && (rgb24 & 0xff00ffu) == 0) {
                        leastGrassAo = std::min(leastGrassAo, matPack >> 16u);
                        mostGrassAo = std::max(mostGrassAo, matPack >> 16u);
                    }
                    if (mat == 0U) ++opaquePx;
                    else if (mat == 4U) ++cutoutPx; // The cutout geometry in this scene is an oak canopy.
                }
            }
            if (!(opaquePx > 2000 && cutoutPx > 10 && waterOverBedPx > 50)) {
                throw std::runtime_error(std::format(
                    "ArkeShaderpack counts low: opaquePx={} cutoutPx={} waterOverBedPx={} header=({},{},{},{})",
                    opaquePx, cutoutPx, waterOverBedPx, px[0][0], px[0][1], px[0][2], px[0][3]));
            }
            require(leastGrassAo < 25 && mostGrassAo > 75 && mostGrassAo <= 102,
                    "Arke grass tips and roots must carry the interpolated 0 to 0.4 AO gradient");
            require(std::ranges::none_of(px, redFringe), "Plant cutout must reject transparent fringes");
            // At 40% alpha, six samples per 4x4 tile can carry the glass surface.
            // Remaining samples must keep the previous surface (or sky) and its depth.
            unsigned interiorGlassTiles{}, glassOverTerrain{};
            for (unsigned y=0; y+3<H; y+=4) for (unsigned x=0; x+3<W; x+=4) {
                unsigned glass{};
                float glassDepth{}, farthestBackground{};
                for (unsigned dy=0; dy<4; ++dy) for (unsigned dx=0; dx<4; ++dx) {
                    const auto& sample = px[(y+dy)*W+x+dx];
                    if (sample[2]>=0 && sample[3]>0 && ((unsigned(sample[2]) >> 8) & 255u)==102u) {
                        ++glass;
                        glassDepth=std::max(glassDepth,sample[3]);
                    } else {
                        farthestBackground=std::max(farthestBackground,sample[3]);
                    }
                }
                require(glass<=6,"Glass must not overwrite the background across a whole export tile");
                if (glass==6) {
                    ++interiorGlassTiles;
                    if (farthestBackground>glassDepth+1) ++glassOverTerrain;
                }
            }
            require(interiorGlassTiles && glassOverTerrain,"Export must preserve terrain behind translucent glass");
            std::cout << "PASS B3 Arke glass coverage: " << interiorGlassTiles << " full tiles, "
                      << glassOverTerrain << " with farther terrain\n";
            // At distance, micro-detail may alter the packed albedo word only, including submerged beds.
            const auto farSurface = [&](bool microDetail) {
                check(gpu.alloc->Reset(), "Reset far material allocator");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset far material list");
                attSp.submissionFence = gpu.nextFence + 1;
                oSp.quality.microDetail = microDetail;
                spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
                gpu.runAndWait();
                spRenderer.collectCompleted(attSp.submissionFence);
                const auto bytes = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
                std::vector<std::array<float,4>> pixels(W * H);
                std::memcpy(pixels.data(), bytes.data(), bytes.size());
                return pixels;
            };
            vSp.cameraPosDouble = {16, 100, -325};
            const auto plain = farSurface(false);
            const auto detailed = farSurface(true);
            require(std::ranges::none_of(plain, redFringe), "Coarse plant mips must also reject transparent fringes");
            unsigned changedAlbedos = 0;
            for (unsigned i = 0; i < plain.size(); ++i) {
                if (plain[i] == detailed[i]) continue;
                require(plain[i][3] > 0 && plain[i][1] == detailed[i][1] && plain[i][2] == detailed[i][2] &&
                        plain[i][3] == detailed[i][3], "Micro-detail modified Arke metadata, normal, light or depth");
                ++changedAlbedos;
            }
            require(changedAlbedos > 0, "Distant Arke terrain albedos must respond to micro-detail");
            std::cout << "PASS Arke distant micro-detail changed only albedo on " << changedAlbedos << " pixels\n";
            vSp.cameraPosDouble = {16, 10, -24};
            // Leave node culling wide open so this also checks pages that straddle the stream edge.
            vSp.terrainRadius = 40.0F;
            check(gpu.alloc->Reset(), "Reset radius allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset radius list");
            attSp.submissionFence = gpu.nextFence + 1;
            spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(attSp.submissionFence);
            const auto limited = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
            std::vector<std::array<float, 4>> rim(W * H);
            std::memcpy(rim.data(), limited.data(), rim.size() * sizeof(rim.front()));
            unsigned removed{}, retained{}, removedWater{};
            for (unsigned i = 4; i < W*H; ++i) {
                if (px[i][3] > 0.0F) {
                    if (rim[i][3] > 0.0F) ++retained;
                    else ++removed;
                }
                if (px[i][2] < 0.0F && rim[i][2] >= 0.0F) ++removedWater;
            }
            require(removed && retained && removedWater, "A straddling page must export only in-range land and water");

            // The provider writes separate integer surfaces and device depths without the legacy guard band.
            {
                check(gpu.alloc->Reset(), "Reset Arke provider allocator");
                check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Arke provider list");
                auto hd = rtvHd;
                hd.NumDescriptors = 4;
                ComPtr<ID3D12DescriptorHeap> heap;
                check(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "Arke provider RTV heap");
                std::array<ComPtr<ID3D12Resource>, 4> targets;
                D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4]{};
                auto handle = heap->GetCPUDescriptorHandleForHeapStart();
                for (unsigned i = 0; i < targets.size(); ++i) {
                    D3D12_CLEAR_VALUE clear{};
                    clear.Format = i % 2 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32G32B32A32_UINT;
                    targets[i] = makeTex(gpu.device.Get(), W, H, clear.Format, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                         D3D12_RESOURCE_STATE_RENDER_TARGET, &clear);
                    rtvs[i] = handle;
                    gpu.device->CreateRenderTargetView(targets[i].Get(), nullptr, handle);
                    gpu.list->ClearRenderTargetView(handle, clear.Color, 0, nullptr);
                    handle.ptr += gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                }
                HostFrameAttachments provider{};
                provider.arke = ArkeTargets{{rtvs[0], rtvs[1]}, {rtvs[2], rtvs[3]}, {}};
                provider.submissionFence = gpu.nextFence + 1;
                restoredSp = false;
                provider.restoreBindings = attSp.restoreBindings;
                provider.restoreContext = &restoredSp;
                spRenderer.recordPass(gpu.list.Get(), vSp, provider, oSp, gpu.queue.Get());
                gpu.runAndWait();
                spRenderer.collectCompleted(provider.submissionFence);
                require(restoredSp, "ArkeTargets must invoke restoreBindings");

                const auto surface = readbackRgba(gpu, targets[0].Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
                const auto depth = readbackRgba(gpu, targets[1].Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const auto inv = XMMatrixInverse(nullptr, unguarded);
                const auto grassKey = glassColors.blockKey("minecraft:short_grass", 0);
                bool land{}, grassU{};
                for (unsigned i = 0; i < W * H; ++i) {
                    float z;
                    std::memcpy(&z, depth.data() + i * sizeof(z), sizeof(z));
                    if (z == 0) continue;
                    const auto ndc = XMVectorSet((i % W + 0.5F) * 2 / W - 1, 1 - (i / W + 0.5F) * 2 / H, 1 - z, 1);
                    const auto p = XMVector3TransformCoord(ndc, inv);
                    require(std::hypot(XMVectorGetX(p), XMVectorGetZ(p)) <= vSp.terrainRadius + 0.5F,
                            "ArkeTargets must clip opaque fragments beyond the terrain radius");
                    std::array<std::uint32_t, 4> pixel;
                    std::memcpy(pixel.data(), surface.data() + i * sizeof(pixel), sizeof(pixel));
                    const auto key = pixel[2] & 65535u;
                    if (key != grassKey) land = true;
                    if (key == grassKey && (pixel[3] & 65535u)) grassU = true;
                }
                require(land, "ArkeTargets must retain in-range opaque terrain");
                require(grassU, "ArkeTargets must export nonzero U coordinates on short grass");
                std::cout << "PASS B3 ArkeTargets opaque radius, grass UV and restoreBindings\n";

                // Compare the opaque export of cutouts with identical view and targets.
                // The first pass seeds visibility without creating reusable depth history.
                auto uncertain = vSp;
                uncertain.shaderpackUncertainView = true;
                auto cutoutOpts = oSp;
                cutoutOpts.enableHiZ = true;
                const auto leavesKey = glassColors.blockKey("minecraft:oak_leaves", 0);
                const auto captureCutouts = [&](bool twoPhase) {
                    cutoutOpts.debugForceTwoPhaseHiZ = twoPhase;
                    check(gpu.alloc->Reset(), "Reset Arke cutout allocator");
                    check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset Arke cutout list");
                    constexpr float zero[4]{};
                    for (const auto rtv : rtvs) gpu.list->ClearRenderTargetView(rtv, zero, 0, nullptr);
                    provider.submissionFence = gpu.nextFence + 1;
                    spRenderer.recordPass(gpu.list.Get(), uncertain, provider, cutoutOpts, gpu.queue.Get());
                    gpu.runAndWait();
                    spRenderer.collectCompleted(provider.submissionFence);
                    const auto stats = spRenderer.lastFrameStats();
                    require(stats.usedTwoPhaseHiZ == twoPhase && !stats.usedOpaqueHistory,
                            "Arke cutout regression must exercise the requested Hi-Z path with no history");
                    const auto image = readbackRgba(gpu, targets[0].Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
                    const auto depths = readbackRgba(gpu, targets[1].Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    std::vector<std::array<std::uint32_t, 5>> pixels;
                    for (unsigned i = 0; i < W * H; ++i) {
                        std::array<std::uint32_t, 4> pixel;
                        std::memcpy(pixel.data(), image.data() + i * sizeof(pixel), sizeof(pixel));
                        const auto key = pixel[2] & 65535u;
                        if (key != grassKey && key != leavesKey) continue;
                        std::uint32_t depthBits{};
                        std::memcpy(&depthBits, depths.data() + i * sizeof(depthBits), sizeof(depthBits));
                        if (depthBits) pixels.push_back({i, key, pixel[1], pixel[3], depthBits});
                    }
                    return pixels;
                };
                const auto singlePhase = captureCutouts(false);
                const auto twoPhase = captureCutouts(true);
                require(!singlePhase.empty(), "Reference ArkeTargets pass must render cutout vegetation");
                if (singlePhase != twoPhase) {
                    throw std::runtime_error(std::format("Arke two-phase cutouts differ from single-phase: {} vs {} pixels",
                                                         twoPhase.size(), singlePhase.size()));
                }
                std::cout << "PASS ArkeTargets two-phase Hi-Z cutouts (" << twoPhase.size() << " matching pixels)\n";
            }
            const auto turned = viewM * XMMatrixRotationY(XMConvertToRadians(10.0F));
            XMStoreFloat4x4(&tmp, turned);
            std::memcpy(vSp.view.data(), tmp.m, sizeof(tmp));
            check(gpu.alloc->Reset(), "Reset turn allocator");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset turn list");
            attSp.submissionFence = gpu.nextFence + 1;
            spRenderer.recordPass(gpu.list.Get(), vSp, attSp, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(attSp.submissionFence);
            const auto turnPixels = readbackRgba(gpu, spTarget.Get(), W, H, D3D12_RESOURCE_STATE_RENDER_TARGET, 16);
            std::array<float,4> turnX;
            std::memcpy(turnX.data(), turnPixels.data() + sizeof(turnX), sizeof(turnX));
            auto axisLength = [](const auto& row) { return std::hypot(row[0], row[1], row[2]); };
            require(axisLength(turnX) < 0.94F * axisLength(px[1]), "Turning must expand horizontal export coverage");
            require(spRenderer.compositeSurfaceBytes() == 0, "Arke must omit both composite-only render targets");
            check(gpu.alloc->Reset(), "Reset native allocator after Arke");
            check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset native list after Arke");
            HostFrameAttachments native{};
            native.submissionFence = gpu.nextFence + 1;
            vSp.activeRenderMode = RenderMode::VanillaClassicDx12;
            oSp.compositeToHost = false;
            spRenderer.recordPass(gpu.list.Get(), vSp, native, oSp, gpu.queue.Get());
            gpu.runAndWait();
            spRenderer.collectCompleted(native.submissionFence);
            require(spRenderer.compositeSurfaceBytes() == std::uint64_t{W} * H * 12,
                    "Native rendering must allocate the missing RGBA16F and R32F surfaces at the same resolution");
            std::cout << "PASS B3 ArkeShaderpack RGBA32F Export (header=" << px[0][0]
                      << ", opaquePx=" << opaquePx << ", cutoutPx=" << cutoutPx
                      << ", waterOverBedPx=" << waterOverBedPx << ", restore=ok)\n";
        }
    }
    gpu.checkDebugClean();
    std::cout << "PASS V2 B1/B2/B3 D3D12 Debug Layer clean (0 warnings/errors)\n";
    if (adapterIdx == UINT_MAX) break;
    }
}

void testMaintenancePanel() {
    using namespace horizon::ui;
    using namespace std::chrono_literals;
    ClearConfirmation confirmation;
    const auto now = ClearConfirmation::Clock::now();
    require(!confirmation.click(1, now) && confirmation.armed(1, now + 4s), "First click must only arm");
    require(!confirmation.click(1, now + 5s) && !confirmation.click(2, now + 6s), "Expired or stale confirmation");
    require(confirmation.click(2, now + 7s) && !confirmation.armed(2, now + 7s), "Second click must consume confirmation");
    GenerationProgress p{GenerationState::Running, 2, 29};
    require(!p.etaSeconds(), "ETA without a timing sample");
    p.activeMilliseconds = 10000;
    require(p.etaSeconds() == 135, "ETA must use committed columns");
    p.waitingForSimulation = true;
    require(!p.etaSeconds(), "Paused ETA must be unknown");
}

void testPanelQualitySettings() {
    using namespace horizon::mc::v26_60_9;
    using namespace horizon::ui;
    using namespace horizon::render::v2;
    const auto path = std::filesystem::temp_directory_path() /
        std::format("3lr-panel-test-{}-{}.json", GetCurrentProcessId(), GetTickCount64());
    for (auto preset : {QualityPreset::Low, QualityPreset::Balanced, QualityPreset::High, QualityPreset::Ultra}) {
        constexpr std::array<ThresholdPair, 4> oldLevels{{{16,9}, {4,2.25F}, {2,1.25F}, {0.5F,0.32F}}};
        PanelSettings expected;
        applyPreset(expected, preset);
        auto saved = panelChanges(PanelSettings{}, expected);
        const auto oldLevel = oldLevels[static_cast<unsigned>(preset)];
        saved["lodSubdividePxSq"] = oldLevel.first;
        saved["lodCoarsenPxSq"] = oldLevel.second;
        saved["lodRadiusChunks"] = expected.radius;
        if (preset == QualityPreset::Low) saved.erase("lodMicroDetail");
        std::ofstream(path) << saved.dump();
        require(panelSettings(loadConfig(path, true)) == expected && panelSettings(loadConfig(path)) == expected,
                "A serialized stock preset must keep its label and adopt calibrated thresholds");
        saveLodSettings(path, {{"lodSubdividePxSq",oldLevel.first}, {"lodCoarsenPxSq",oldLevel.second}});
        require(loadConfig(path).lodSubdividePxSq == oldLevel.first, "Later explicit edits must not migrate again");
    }
    std::ofstream(path) << R"({"lodRadiusChunks":128,"lodSubdividePxSq":4,"lodCoarsenPxSq":2.25,"lodSunShadows":"off"})";
    require(loadConfig(path).lodSubdividePxSq == 4, "A customized legacy profile retains its precision");
    std::ofstream(path) << R"({"privateOption":73,"lodSubdividePxSq":7.25,"lodCoarsenPxSq":3.5,"lodFogStart":321,"lodFogEnd":4321})";
    for (bool value : {false, true}) {
        saveLodSettings(path, {{"twoTapTerrainFilter",value},{"fancyWater",value}});
        const auto migrated = loadConfig(path).quality;
        require(migrated.terrainFilter == (value ? TerrainFilterMode::Standard : TerrainFilterMode::Fast) &&
                migrated.waterQuality == (value ? WaterQuality::Standard : WaterQuality::Simple) && migrated.microDetail,
                "Legacy filter and water booleans retain meaning, missing micro-detail defaults on");
        std::ifstream original(path);
        const auto json = nlohmann::json::parse(original);
        require(json.at("twoTapTerrainFilter") == value && json.at("fancyWater") == value, "Preserve existing booleans");
    }
    const auto old = loadConfig(path);
    const auto initial = panelSettings(old);
    require(old.quality.sunShadows == SunShadowQuality::Low, "Old configs must use six-tap sun shadows");
    auto shadowsOnly = initial;
    shadowsOnly.quality.sunShadows = SunShadowQuality::High;
    const auto shadowDelta = panelChanges(initial, shadowsOnly);
    require(shadowDelta.size() == 1 && shadowDelta.at("lodSunShadows") == "high", "Sun-only draft must merge independently");
    saveLodSettings(path, shadowDelta);
    require(passSettings(loadConfig(path, true), {}).quality.sunShadows == SunShadowQuality::High,
            "Hot reload must reach the live pass");
    saveLodSettings(path, panelChanges(shadowsOnly, initial));
    saveLodSettings(path, {{"aoStrength", 0.45F}});
    require(loadConfig(path, true).quality.aoStrength == 0.45F,
            "An explicit pre-calibration AO value must survive reload");
    saveLodSettings(path, {{"aoStrength", kStandardAoStrength}});
    const PanelSettings defaults{};
    require(aoLevels == std::array{0.0F,0.30F,0.58F,0.78F} &&
            old.quality.aoStrength == aoLevels[2], "Menu and config must agree on calibrated AO");
    {
        auto cfg = bridgeSettings(Config{});
        horizon::render::FrameViewContext view{};
        horizon::rd::live::setTerrainFog(view, cfg, 256, 2048);
        require(view.fogStart >= 256 && view.fogStart < 300 && view.fogEnd == 2048 &&
                view.terrainRadius == 2048, "Live terrain fog must start near the native edge");
        const auto originalStart = view.fogStart;
        cfg.lodFogStart = 420; cfg.lodFogEnd = 3800;
        horizon::rd::live::setTerrainFog(view, cfg, 256, 2048);
        require(view.fogStart > originalStart && view.fogEnd > 2048, "Menu fog settings must reach the live view");
        horizon::rd::live::setTerrainFog(view, cfg, 512, 256);
        require(view.fogEnd >= view.fogStart + 64, "Small radii must leave a positive fog interval");
        horizon::rd::live::setTerrainFog(view, cfg, 256, 0);
        require(view.fogStart == 420 && view.fogEnd == 3800 && !view.terrainRadius, "Preview fog uses block units");
    }
    require(panelSettings(Config{}) == defaults && qualityPreset(defaults) == QualityPreset::Balanced,
            "Missing fields must preserve the balanced configuration");
    require(initial.quality == defaults.quality && initial.leavesMode == LeavesMode::Follow &&
            qualityPreset(initial) == QualityPreset::Custom, "Legacy custom thresholds must survive migration");
    auto draft = initial;
    require(initial.language == Language::Auto && initial.hideVanillaDistanceFog && !initial.blendLodAtVanillaEdge,
            "Default to game language, hidden vanilla distance fog and protected native depth");
    draft.language = Language::English;
    draft.hideVanillaDistanceFog = false;
    draft.blendLodAtVanillaEdge = true;
    saveLodSettings(path, {{"lodFogStart", 345}, {"panelLanguage", "zh-CN"}});
    require(loadConfig(path).language == Language::Auto, "A legacy panel language must not override the game");
    auto delta = panelChanges(initial, draft);
    require(delta == nlohmann::json{{"uiLanguage", "en-US"}, {"hideVanillaDistanceFog", false},
                                     {"blendLodAtVanillaEdge", true}},
            "Only edited options belong in the patch");
    saveLodSettings(path, delta);
    const auto reopened = loadConfig(path, true);
    require(reopened.language == Language::English && !reopened.hideVanillaDistanceFog &&
            bridgeSettings(reopened).blendLodAtVanillaEdge && reopened.lodFogStart == 345 && reopened.lodSubdividePxSq == 7.25F &&
            reopened.lodCoarsenPxSq == 3.5F && reopened.lodFogEnd == 4321, "Apply must preserve custom values");
    for (auto preset : {QualityPreset::Low, QualityPreset::Balanced, QualityPreset::High, QualityPreset::Ultra}) {
        draft = panelSettings(reopened);
        applyPreset(draft, preset);
        require(qualityPreset(draft) == preset && draft.fogStart == 345 &&
                draft.language == Language::English && !draft.hideVanillaDistanceFog && draft.blendLodAtVanillaEdge,
                "Presets must preserve unrelated settings");
        // Use the current file as baseline on each independent edit.
        saveLodSettings(path, panelChanges(panelSettings(loadConfig(path, true)), draft));
        const auto parsed = loadConfig(path, true);
        require(panelSettings(parsed) == draft, "Preset fields must round-trip through config.json");
        V2PassOptions route{};
        route.maxRadiusBlocks = 876;
        route = passSettings(parsed, route);
        require(route.quality == draft.quality && route.subdividePxSq == draft.subdividePxSq &&
                route.coarsenPxSq == draft.coarsenPxSq && route.maxRadiusBlocks == 876 &&
                bridgeSettings(parsed).uploadBudgetMode == draft.quality.uploadBudgetMode, "Render option propagation");
        const auto nearReach = preset == QualityPreset::Low ? 0.F : preset == QualityPreset::Balanced ? 128.F
                             : preset == QualityPreset::High ? 192.F : 256.F;
        require(route.blockDetailDistance == nearReach, "Each detail preset has its own near-field protection");
        if (preset == QualityPreset::Low)
            require(draft.radius == 64 && draft.subdividePxSq == 64 && draft.coarsenPxSq == 36 &&
                    draft.leavesMode == LeavesMode::Opaque && draft.quality == QualityOptions{0,TerrainFilterMode::Fast,false,WaterQuality::Simple,VramBudgetMode::Low,UploadBudgetMode::Smooth,SunShadowQuality::Off,false}, "Low preset");
        if (preset == QualityPreset::Low) {
            auto legacy = nlohmann::json::parse(std::ifstream(path));
            legacy.erase("lodMicroDetail");
            legacy["twoTapTerrainFilter"] = legacy["fancyWater"] = false;
            std::ofstream(path) << legacy.dump();
            require(qualityPreset(panelSettings(loadConfig(path))) == QualityPreset::Low,
                    "A saved legacy Low preset keeps its label and disables micro-detail");
        }
        if (preset == QualityPreset::High)
            require(draft.radius == 256 && draft.subdividePxSq == 10 && draft.coarsenPxSq == 5.6F &&
                    draft.leavesMode == LeavesMode::Transparent && draft.quality == QualityOptions{0.78F,TerrainFilterMode::Standard,true,WaterQuality::Standard,VramBudgetMode::High,UploadBudgetMode::Fast,SunShadowQuality::High}, "High preset");
        if (preset == QualityPreset::Ultra)
            require(draft.radius == 384 && draft.subdividePxSq == 1.5F && draft.coarsenPxSq == 0.85F &&
                    draft.leavesMode == LeavesMode::Transparent && draft.quality == QualityOptions{
                        0.78F,TerrainFilterMode::Aniso4x,true,WaterQuality::Ultra,VramBudgetMode::Ultra,
                        UploadBudgetMode::Fast,SunShadowQuality::Ultra,true}, "Ultra preset");
        draft.quality.microDetail = !draft.quality.microDetail;
        require(qualityPreset(draft) == QualityPreset::Custom, "Manual changes must detach the preset");
    }
    require(transparentLeaves(LeavesMode::Follow, true) && !transparentLeaves(LeavesMode::Follow, false) &&
            transparentLeaves(LeavesMode::Transparent, false) && !transparentLeaves(LeavesMode::Opaque, true),
            "Explicit foliage modes override game settings");
    std::ifstream input(path);
    const auto saved = nlohmann::json::parse(input);
    require(saved.at("twoTapTerrainFilter") == "aniso4x" && saved.at("fancyWater") == "ultra" &&
            saved.at("lodSunShadows") == "ultra" && saved.at("vramBudgetMode") == "ultra" &&
            saved.at("lodMicroDetail") == true, "Ultra settings persist by name");
    require(saved.at("privateOption") == 73, "Preserve unknown config keys");
    input.close();
    require(!loadConfig(path, true).hudDetails, "HUD details must remain opt-in");
    saveLodSettings(path, {{"hudDetails",true},{"hudMemory",false},{"hudSlowRefresh",true}});
    auto hudConfig = loadConfig(path, true);
    require(hudConfig.hudDetails && !hudConfig.hudMemory && hudConfig.hudSlowRefresh,
            "Debug HUD settings did not survive reload");
    updateGameLanguage("zh_CN");
    require(!usesEnglish(Language::Auto) && usesEnglish(hudConfig.language),
            "The explicit English choice must override Chinese Minecraft");
    saveLodSettings(path, {{"uiLanguage", "zh-CN"}});
    updateGameLanguage("en_GB");
    require(usesEnglish(Language::Auto) && !usesEnglish(loadConfig(path, true).language),
            "The explicit Chinese choice must override English Minecraft");
    require(saved.at("blendLodAtVanillaEdge") == true && saved.at("hideVanillaDistanceFog") == false,
            "Fog removal and edge blending must stay independent");
    require(fogBeyondNativeView({40.0F, 65.0F}, 80.0F) == NativeFogRange{80.0F, 85.0F} &&
            fogBeyondNativeView({0.3F, 0.75F}, 1.0F) == NativeFogRange{1.0F, 1.0625F} &&
            !fogBeyondNativeView({80.0F, 84.0F}, 80.0F),
            "Extend world or relative fog to the view boundary and respect already clear ranges");
    const std::array<float, 16> wideInverseProjection{
        2, 0, 0, 0,
        0, 1.5F, 0, 0,
        0, 0, 0, -9.99F,
        0, 0, -1, 10
    };
    const float drawLimit = nativeFogDrawLimit(80.0F, wideInverseProjection);
    require(drawLimit > 260.0F && drawLimit < 280.0F &&
            nativeFogDrawLimit(80.0F, {}) == 576.0F &&
            nativeFogDrawLimit(0.0F, wideInverseProjection) == 0.0F,
            "Protect the wide view corners and handle missing projection safely");
    const auto shaderFog = fogBeyondNativeView({0.8F, 1.0F}, drawLimit / 80.0F);
    require(shaderFog && shaderFog->start > 3.25F && shaderFog->end > shaderFog->start,
            "Apply the same fog reach to normalized native shader values");
    horizon::mc::v26_60_9::HudMetrics metrics{.epoch = 4};
    metrics.engine.worldEpoch = 4;
    metrics.engine.queuedSnapshots = 13;
    metrics.gpu.worldEpoch = 3;
    metrics.gpu.submissionFence = 1;
    metrics.gpu.gpuTotalMs = 4.5;
    const auto detail = horizon::mc::v26_60_9::formatHudDetails(
        hudConfig, metrics, horizon::ui::Language::English);
    require(detail->find("Queued 13") != std::string::npos && detail->find("GPU timings: unavailable") != std::string::npos &&
            detail->find("4.50") == std::string::npos, "HUD must hide stale GPU frame timing");
    saveLodSettings(path, {{"uploadBudgetMode","invalid"}});
    bool rejected{};
    try { (void)loadConfig(path, true); } catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "An invalid mode must fail reload before changing live state");
    std::filesystem::remove(path);
    std::cout << "PASS pause presets, incremental config and render options\n";
}

void testV2BridgeQueueAndFeedback() {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;

    const ColorLut colors;
    const auto fixture = makeJointV2FixtureScene(colors, 0x7777ULL);
    for (auto mode : {UploadBudgetMode::Smooth, UploadBudgetMode::Balanced, UploadBudgetMode::Fast}) {
        const auto limits = V2TransferQueue::uploadLimits(mode);
        const unsigned count = mode == UploadBudgetMode::Smooth ? 12 : mode == UploadBudgetMode::Fast ? 64 : 32;
        const unsigned kib = mode == UploadBudgetMode::Smooth ? 768 : mode == UploadBudgetMode::Fast ? 4096 : 2048;
        require(limits.meshes == count && limits.bytes == kib * 1024, "Upload mode limits");
        V2TransferQueue queue;
        queue.setActive(true);
        queue.setEpoch(1);
        V2PassOptions options{};
        options.quality.uploadBudgetMode = mode;
        queue.setPassOptions(options);
        auto mesh = fixture.meshes.front();
        for (unsigned i = 0; i <= count; ++i) {
            ++mesh.key.x;
            require(queue.tryEnqueueNode(1, mesh), "Enqueue distinct meshes");
        }
        const auto batch = queue.drainForFrame(1, 0, 0);
        require(batch.updates.size() == count && batch.passOptions.quality == options.quality,
                "Frame drain must use the requested budget");
        (void)queue.drainForFrame(1, 0, 0); // Drain the final small mesh before testing the byte cap.
        mesh.channels[0].resize(limits.bytes / (2 * sizeof(CompactQuad)) + 1);
        for (int i = 0; i < 2; ++i) {
            ++mesh.key.x;
            require(queue.tryEnqueueNode(1, mesh), "Queue meshes larger than half the byte budget");
        }
        const auto drain = [&](unsigned frame) {
            return queue.drainForFrame(1, 0, 0, std::nullopt, 128, std::nullopt, frame).updates.size();
        };
        require(drain(11) == 1 && drain(11) == 0 && drain(12) == 1,
                "Multiple submissions in one present must share the mode-specific byte limit");
    }

    {
        V2TransferQueue transfers;
        transfers.setActive(true);
        transfers.setEpoch(1);
        auto mesh = fixture.meshes.front();
        const auto first = mesh.key;
        require(transfers.tryEnqueueNode(1, mesh), "Queue first frame upload");
        auto drain = [&](std::uint64_t present) { return transfers.drainForFrame(1, 0, 0, 1, 4, 1, present); };
        require(drain(10).updates.size() == 1, "An oversized single mesh must make progress");
        ++mesh.key.x;
        require(transfers.tryEnqueueNode(1, mesh), "Queue second upload after first submission");
        require(drain(10).updates.empty() && drain(11).updates.size() == 1,
                "Multiple submissions must share the displayed frame's upload budget");
        transfers.publishFeedback(1, {{1, first, 1, 10000.F, true}, {1, mesh.key, 1, 1.F, false}}, {}, {}, {});
        const auto requests = transfers.takePageRequests();
        require(requests.size() == 2 && requests.front().nodeKey == mesh.key,
                "Visible terrain must precede higher-error off-screen prefetch");
        transfers.publishFeedback(1, {{1, first, 1, 10000.F, true}, {1, first, 2, 1.F, false}}, {}, {}, {});
        const auto merged = transfers.takePageRequests();
        require(merged.size() == 1 && merged[0].missingChildMask == 3 && !merged[0].prefetch &&
                    merged[0].priorityPxSq == 1.F, "Promoting a page must use the on-screen error and retain both children");
    }

    // WO-P9B: Express Lane preemption + scoped burst limits + duplicate suppression.
    {
        V2TransferQueue expressQ;
        expressQ.setActive(true);
        expressQ.setEpoch(1);
        auto m = fixture.meshes.front();
        m.channels[0].resize(1);
        for (int i = 0; i < 40; ++i) {
            m.key = {0x7777ULL, 0, 0, i, 0, 0};
            require(expressQ.tryEnqueueNode(1, m), "Queue normal FIFO backlog");
        }
        const NodeKey expressKey{0x7777ULL, 0, 0, 999, 0, 0};
        m.key = expressKey;
        require(expressQ.tryEnqueueUpdate(1, V2NodeUpdate{.key = expressKey, .mesh = m}, true),
                "Queue high-priority Express spyglass mesh");
        // Also promote an existing FIFO key to Express without double-upload.
        const NodeKey promotedKey{0x7777ULL, 0, 0, 10, 0, 0};
        m.key = promotedKey;
        require(expressQ.tryEnqueueUpdate(1, V2NodeUpdate{.key = promotedKey, .mesh = m}, true),
                "Promote queued FIFO key to Express Lane");
        const auto drained = expressQ.drainForFrame(1, 0, 0, std::nullopt, 128, std::nullopt, 1, false, true);
        require(drained.updates.size() == 41, "Scoped burst Balanced must drain all 41 unique meshes in 1 frame (no duplicate)");
        require(drained.updates[0].key == expressKey && drained.updates[1].key == promotedKey,
                "Express Lane spyglass meshes must preempt normal FIFO backlog");
        // Audit regression: Express Lane + enqueueBatch ordering & anti-starvation fairness.
        {
            const NodeKey b1{0x7778ULL, 0, 0, 1, 0, 0};
            const NodeKey b2{0x7778ULL, 0, 0, 2, 0, 0};
            auto mOld = m; mOld.key = b2; mOld.revision = 10;
            auto mNew = m; mNew.key = b2; mNew.revision = 20;
            auto mFirst = m; mFirst.key = b1; mFirst.revision = 10;
            // (a) Express followed by atomic batch containing same key -> older Express is superseded.
            require(expressQ.tryEnqueueUpdate(1, V2NodeUpdate{.key = b2, .mesh = mOld}, true), "Queue Express b2");
            require(expressQ.enqueueBatch(1, {V2NodeUpdate{.key = b1, .mesh = mFirst},
                                              V2NodeUpdate{.key = b2, .mesh = mNew}}), "Queue atomic batch {b1,b2}");
            // (b) Subsequent Express update while atomic batch is pending stays strictly ordered AFTER batch.
            auto mNewest = m; mNewest.key = b2; mNewest.revision = 30;
            require(expressQ.tryEnqueueUpdate(1, V2NodeUpdate{.key = b2, .mesh = mNewest}, true),
                    "Queue post-batch Express b2");
            const auto ordered = expressQ.drainForFrame(1, 0, 0, 64, 64, std::nullopt, 2, false, true);
            require(ordered.updates.size() == 3 &&
                    ordered.updates[0].key == b1 &&
                    ordered.updates[1].key == b2 && ordered.updates[1].data()->revision == 20 &&
                    ordered.updates[2].key == b2 && ordered.updates[2].data()->revision == 30,
                    "Atomic batch and Express updates must preserve strict chronological revision order");
            // (c) Fairness: continuous Express uploads cannot starve pending removals.
            for (int i = 0; i < 20; ++i) {
                auto em = m; em.key = {0x7779ULL, 0, 0, i, 0, 0};
                require(expressQ.tryEnqueueUpdate(1, V2NodeUpdate{.key = em.key, .mesh = em}, true), "Fill Express");
            }
            const NodeKey remKey{0x777AULL, 0, 0, 1, 0, 0};
            require(expressQ.removeNode(1, remKey), "Queue pending removal");
            const auto fair = expressQ.drainForFrame(1, 0, 0, 8, 16, std::nullopt, 3, false, false);
            require(std::ranges::any_of(fair.updates, [&](const auto& u) { return u.key == remKey && !u.data(); }),
                    "Express Lane must reserve frame budget so pending removals cannot starve");
        }
        std::cout << "PASS WO-P9B Express Lane preemption, dedup, ordering, fairness, and scoped burst upload\n";
    }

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
        require(!bridge.deliverV2Mesh(5, fixture.meshes[0].key, nullptr, {}),
                "Inactive mesh delivery must reject retirement cleanly");
        require(!bridge.deliverV2Mesh(5, fixture.meshes[0].key, std::make_shared<NodeQuadMesh>(fixture.meshes[0]), fixture.styles.entries()),
                "Inactive bridge must reject prepared meshes");
        require(bridge.takeV2RequestedChildren(5).empty(), "Fresh takeV2RequestedChildren must be empty");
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
    const auto initialUploads = queue.uploadFrameStats();
    require(initialUploads.submissionFence == completedFence && initialUploads.recordedBytes > 0 &&
                initialUploads.acceptedNodes == 5 && initialUploads.retriedNodes == 0,
            "Upload metrics must describe the batch recorded at the frame fence");
    // Frame 2: collects Frame 1 readback and publishes GPU PageMissRequest back to game thread!
    renderFrame(42);
    const auto idleUploads = queue.uploadFrameStats();
    require(idleUploads.submissionFence == completedFence && idleUploads.recordedBytes == 0 &&
                idleUploads.acceptedNodes == 0,
            "Idle recording must not reuse upload counts from the prior frame");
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
        const auto failedUpload = queue.uploadFrameStats();
        require(failedUpload.submissionFence == fFail && failedUpload.recordedBytes == 0 &&
                    failedUpload.acceptedNodes == 0 && failedUpload.retriedNodes == 1,
                "Rejected replacement must count as a retry, not a recorded upload");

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

#include "recording_stress.hpp"

void testIndexedBatchBoundary() {
    using namespace horizon::lod::v2;
    V2TransferQueue queue;
    queue.setActive(true);
    queue.setEpoch(7);
    NodeQuadMesh first{};
    first.key.x = 1;
    NodeQuadMesh second{};
    second.key.x = 2;
    require(queue.tryEnqueueNode(7, first), "Queue initial page");
    require(queue.enqueueBatch(7, {{first.key, first}, {second.key, second}}), "Queue atomic replacement");
    first.revision = 3;
    require(queue.tryEnqueueNode(7, first), "Queue newer page after atomic boundary");
    auto drained = queue.drainForFrame(7, 0, 0, 1, 1);
    require(drained.updates.size() == 1 && drained.updates.front().mesh->revision == 0,
            "A later replacement cannot cross the intervening batch");
    require(queue.removeNode(7, first.key) && queue.pendingCount() == 3,
            "Draining an older occurrence must preserve the newest key index");
    drained = queue.drainForFrame(7, 0, 0, 1, 1);
    require(drained.updates.size() == 2, "Parent and children must remain indivisible");
    drained = queue.drainForFrame(7, 0, 0);
    require(drained.updates.size() == 1 && !drained.updates.front().data(), "Newest removal wins");

    for (int i = 0; i < 256; ++i) {
        first.key.x = i;
        require(queue.tryEnqueueNode(7, first), "Fill the contiguous queue");
    }
    drained = queue.drainForFrame(7, 0, 0, 128, 128);
    require(drained.updates.size() == 128, "Drain half the queue");
    second.key.x = 300;
    require(queue.tryEnqueueNode(7, second), "Append after reclaiming a consumed prefix");
    first.key.x = 150;
    require(queue.removeNode(7, first.key) && queue.pendingCount() == 129, "Compaction must relocate live indices");
    drained = queue.drainForFrame(7, 0, 0, 256, 256);
    require(drained.updates[22].key.x == 150 && !drained.updates[22].data(), "Removal replaced the correct slot");

    auto page = std::make_shared<NodeQuadMesh>(first);
    V2NodeUpdate update{.key = first.key, .page = page, .palette = {70000}};
    require(queue.tryEnqueueUpdate(7, std::move(update)), "Accept immutable worker page");
    drained = queue.drainForFrame(7, 0, 0);
    require(drained.updates.front().data() == page.get() && drained.updates.front().palette.front() == 70000,
            "Draining must retain the worker geometry and its full-width palette");
}

void benchmarkBridgeCpu() {
    using horizon::rd::probe::HookActivity;
    using Clock = std::chrono::steady_clock;
    for (unsigned workers : {1u, 4u, 8u}) {
        const auto start = Clock::now();
        std::vector<std::jthread> threads;
        for (unsigned i = 0; i < workers; ++i) threads.emplace_back([] {
            for (unsigned j = 0; j < 500000; ++j) {
                HookActivity outer, nested;
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
        });
        threads.clear();
        require(HookActivity::active == 0, "All recording threads must leave before detach");
        std::cout << "P2 activity " << workers << " " << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << '\n';
    }
    horizon::rd::live::V2TransferQueue queue;
    queue.setActive(true);
    queue.setEpoch(1);
    auto start = Clock::now();
    for (int pass = 0; pass < 2; ++pass) for (int x = 0; x < 4096; ++x) {
        horizon::lod::v2::NodeQuadMesh mesh{};
        mesh.key.x = x;
        require(queue.tryEnqueueNode(1,std::move(mesh)), "4096 distinct pages must coalesce in place");
    }
    std::cout << "P2 queue " << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << '\n';
    require(queue.pendingCount()==4096,"One pending update per key");
    start = Clock::now();
    CommandListSummary list{};
    PassSummary pass{};
    pass.depth.identity=7;
    pass.clearDepth=1.f;
    list.passes.push_back(pass);
    std::array<const CommandListSummary*,1> lists{&list};
    SplicePlannerScratch scratch;
    for (unsigned i=0;i<100000;++i) require(!planSplice({lists},1280,720,true,false,false,&scratch),"A depth clear alone cannot splice");
    std::cout << "P2 planner " << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << '\n';
}

namespace {

void testPredictionOverlapPolicy() {
    using namespace horizon::lod::v2;
    using horizon::render::v2::detail::realNodeBlocksPrediction;

    const NodeKey parent{0x77, 0, 3, -2, -1, 2};
    const auto child = childOf(parent, 5);
    const auto deepChild = childOf(childOf(child, 6), 7);
    const auto sibling = childOf(parent, 2);
    require(realNodeBlocksPrediction(child, child), "Real key must block a same-key prediction");
    require(realNodeBlocksPrediction(child, parent), "Real parent must block a predicted child");
    require(realNodeBlocksPrediction(parent, child), "Real child must block a predicted parent");
    require(realNodeBlocksPrediction(deepChild, parent) && realNodeBlocksPrediction(parent, deepChild),
            "Overlap crosses missing levels and rounds negative coordinates down");
    require(!realNodeBlocksPrediction(child, sibling) && !realNodeBlocksPrediction(deepChild, sibling),
            "Adjacent octants sharing a parent must not block each other");

    NodeQuadMesh knownAir{};
    knownAir.key = deepChild;
    knownAir.knownEmpty = true;
    require(!knownAir.hasGeometry() && realNodeBlocksPrediction(parent, knownAir.key),
            "Known-empty real child must block the predicted parent without geometry");

    auto other = deepChild;
    ++other.dimension;
    require(!realNodeBlocksPrediction(parent, other), "Keys in different dimensions must not overlap");
    other = deepChild;
    ++other.worldHash;
    require(!realNodeBlocksPrediction(parent, other), "Keys in different worlds must not overlap");
}

} // namespace

int main() {
    try {
        testPredictionOverlapPolicy();
        if (GetEnvironmentVariableW(L"LLLAYER_WO_LL6_TESTS", nullptr, 0)) {
            UINT adapter = 0;
            do {
                GpuHarness gpu(adapter);
                renderer_overhaul::run(gpu);
            } while (adapter != UINT_MAX);
            return 0;
        }
        if (GetEnvironmentVariableW(L"LLLAYER_MESH_INDIRECT", nullptr, 0)) {
            UINT adapter = 0;
            do {
                GpuHarness gpu(adapter);
                mesh_indirect::run(gpu);
                testTexturedRidges(gpu, false);
                gpu.checkDebugClean();
            } while (adapter != UINT_MAX);
            return 0;
        }
        if (GetEnvironmentVariableW(L"LLLAYER_P2_HOOKS",nullptr,0)) {
            for (unsigned n : {4u, 8u}) recording_stress::run(n, 20000);
            return 0;
        }
        if (GetEnvironmentVariableW(L"LLLAYER_P2_BENCH",nullptr,0)) { benchmarkBridgeCpu(); return 0; }
        if (GetEnvironmentVariableW(L"LLLAYER_P1_BENCH",nullptr,0)) {
            UINT adapter = 0;
            GpuHarness gpu(adapter);
            testTexturedRidges(gpu,true);
            return 0;
        }
        {
            const auto matrix = storeMatrix(XMMatrixRotationY(0.43f) * XMMatrixPerspectiveFovLH(1.1f,1.6f,2048.f,0.1f));
            const std::array<double,3> previous{1e10,300.,-1e10}, current{1e10+0.25,299.,-1e10+3.};
            const auto actual = horizon::render::v2::historyProjection(matrix,current,previous);
            XMFLOAT4X4 stored;
            std::memcpy(&stored,matrix.data(),sizeof(stored));
            const auto expected = storeMatrix(XMMatrixTranslation(.25f,-1.f,3.f)*XMLoadFloat4x4(&stored));
            for (unsigned i = 0; i < 16; ++i)
                require(std::abs(actual[i]-expected[i]) < 1e-5f,"Temporal reprojection uses current minus previous eye");
        }
        testVoxyCameraHistory();
        testMaintenancePanel();
        testPanelQualitySettings();
        testTrackerLifetime();
        testResourceBarrierFilter();
        testIndexedBatchBoundary();
        testArkeListCache();
        recording_stress::run(4, 512, true);
        testSplicePlannerAllModes();
        {
            // 3LR 只接管 Z 范围；X/Y 映射（含宿主可能写入的亚像素偏移）必须原样保留，
            // 否则近远景会相对原版地形错开。
            horizon::rd::live::Matrix4 scene{};
            scene[0] = 1.732F; scene[5] = 2.309F;
            scene[8] = 0.125F; scene[9] = -0.0625F;      // 非对称视锥/倾斜
            scene[12] = 0.00195F; scene[13] = -0.00098F; // 亚像素偏移
            scene[11] = 1.0F; scene[10] = -1.0F / 1023.0F; scene[14] = 1024.0F / 1023.0F;
            const auto lod = horizon::rd::live::makeLodProjReverseZ(scene, 1.0F, 8192.0F);
            for (const auto index : {0, 1, 4, 5, 8, 9, 12, 13}) {
                require(lod[index] == scene[index], "LOD projection must preserve the host X/Y mapping");
            }
            const auto ndcZ = [&](float z) { return (z * lod[10] + lod[14]) / (z * lod[11]); };
            require(std::abs(ndcZ(1.0F) - 1.0F) < 1e-4F && std::abs(ndcZ(8192.0F)) < 1e-4F,
                    "LOD projection must map its own near plane to 1 and far plane to 0");
            auto rh = scene;
            rh[11] = -1.0F; rh[10] = 0;  rh[14] = 0;
            const auto lodRh = horizon::rd::live::makeLodProjReverseZ(rh, 1.0F, 8192.0F);
            require(lodRh[11] == -1.0F && lodRh[10] > 0.0F &&
                    std::abs((-8192.0F * lodRh[10] + lodRh[14]) / (-8192.0F * lodRh[11])) < 1e-4F,
                    "Right-handed projections keep their w sign and still map far to 0");
            std::cout << "PASS LOD projection preserves host X/Y mapping and only replaces depth range\n";
        }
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
