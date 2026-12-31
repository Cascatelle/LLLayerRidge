#include "rd_bridge/probe/d3d12_capture.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"
#include "rd_bridge/probe/frame_probe.hpp"
#include "rd_bridge/probe/hook_filter.hpp"

#include "lod_render_d3d12/src/composite_constants.hpp"
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace {

namespace probe = horizon::rd::probe;
using namespace probe::d3d12;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::unordered_set<void*> installed;
bool invalidHookCall{};

int trackHook(void* target, void* detour, void** origin, bool) {
    if (!target || !detour || !origin || !installed.insert(target).second) {
        invalidHookCall = true;
        return -1;
    }
    *origin = target;
    return 0;
}

bool trackUnhook(void* target, void*, bool) { return installed.erase(target) == 1; }

void testHeadlessDiscovery() {
    probe::D3d12TopologyProbe probe;
    probe.start({trackHook, trackUnhook}, {});
    check(!invalidHookCall && installed.size() >= 4, "factory discovery and per-address hook deduplication");
    if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
        check(installed.size() >= 20, "headless D3D12 device, resource, queue and command-list discovery");
    }
    check(probe.readyForCapture() && probe.requestCapture("headless", {}), "initial capture request accepted");
    check(!probe.readyForCapture() && !probe.requestCapture("duplicate", {}), "only one outstanding request");
    check(probe.stop() && installed.empty(), "all hook registrations were removed");
}

void testCaptureJson() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("horizon-d3d12-test-" + std::to_string(probe::stamp(0).qpc));
    check(std::filesystem::create_directory(directory), "create capture fixture directory");
    struct Scratch {
        const std::filesystem::path& path;
        ~Scratch() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } scratch{directory};

    Capture capture;
    capture.id = "test_topology";
    capture.directory = directory;
    capture.modules = {{0x1000, 0x2000, "Minecraft.Windows.exe"}, {0x2000, 0x3000, "arke.dll"}};
    const auto game = capture.moduleAt(0x1000);
    const auto arke = capture.moduleAt(0x2FFF);
    check(game != 0 && arke != 0 && game != arke && capture.moduleAt(0x3000) == 0,
        "module attribution uses half-open address ranges");
    capture.hooks["OMSetRenderTargets"] = {1, std::nullopt, "installed"};
    capture.hooks["BeginRenderPass"] = {0, -5, "hook_failed"};

    Resource color;
    color.ptr = 0x300;
    color.creator = 0x1100;
    color.desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2560, 1382, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
        {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    color.bufferIndex = 0;
    color.swapChain = 0x200;
    color.name = "game back buffer";
    const ResourceRef colorRef{color.ptr, 1};
    capture.resources.emplace(colorRef.id, color);
    capture.swapChains.push_back({0x200, 0x400, 2560, 1382, color.desc.Format, {colorRef}});

    Resource depth;
    depth.ptr = 0x301;
    depth.creator = 0x2200;
    depth.desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1, DXGI_FORMAT_R32_TYPELESS,
        {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    depth.name = "shadow depth";
    depth.attachment = true;
    const ResourceRef depthRef{depth.ptr, 2};
    capture.resources.emplace(depthRef.id, depth);
    const View dsv{0xAB, depthRef, DXGI_FORMAT_D32_FLOAT, true};

    auto& recording = *capture.recording(0x100, {11, game});
    recording.list->resetQpc = 11;
    recording.bindings.rtvs[0] = {0xAA, colorRef, DXGI_FORMAT_R8G8B8A8_UNORM, true};
    recording.bindings.count = 1;
    recording.bindings.dsv = dsv;
    auto* clear = capture.pass(recording, Kind::ClearOnly, {12, game}, {.dsv = dsv});
    clear->clears.push_back({{12, game}, dsv, true, D3D12_CLEAR_FLAG_DEPTH, 0.0F});
    capture.draw(recording, {13, game}, true, 3, 2);
    capture.draw(recording, {14, game}, true, 4, 1);
    capture.draw(recording, {15, game}, false, 3, 1);
    capture.draw(recording, {16, arke}, true, 7, 1);
    recording.bindings = {};
    capture.draw(recording, {17, arke}, false, 2, 1);
    auto* compute = capture.pass(recording, Kind::Compute, {18, arke}, {});
    ++compute->dispatchCount;
    auto* native = capture.pass(recording, Kind::RenderPass, {19, arke}, {.dsv = dsv});
    recording.native = true;
    native->nativeDepthStencil = std::array{Access{D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR,
        D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE}, Access{}};
    native->clears.push_back({{19, arke}, dsv, true, D3D12_CLEAR_FLAG_DEPTH, 1.0F});
    native->barriers.push_back({{19, arke}, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE,
        depthRef, {}, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ});
    capture.draw(recording, {20, game}, false, 3, 1);
    native->nativeEndQpc = 21;
    recording.list->closeQpc = 22;

    auto& first = capture.frames[0];
    auto& second = capture.frames[1];
    first.start = {{10, game}, 0x200, 0, "Present"};
    first.end = second.start = {{25, game}, 0x200, 1, "Present"};
    second.end = {{30, arke}, 0x200, 2, "Present1"};
    first.submissions.push_back({{24, game}, 7, 0x400, D3D12_COMMAND_LIST_TYPE_DIRECT, 2,
        {{0x222, {}}, {0x100, recording.list}}});
    second.submissions.push_back({{28, arke}, 8, 0x400, D3D12_COMMAND_LIST_TYPE_DIRECT, 1,
        {{0x100, recording.list}}});

    writeCapture(capture);
    const auto file = directory / "test_topology_gpu.json";
    nlohmann::json json;
    std::ifstream(file) >> json;
    check(!std::filesystem::exists(directory / "test_topology_gpu.json.tmp"), "published JSON has no staging file");
    check(json.at("schemaVersion") == 1 && json.at("captureId") == capture.id &&
        json.at("hookStatus").at("OMSetRenderTargets").at("hooked") == true &&
        json.at("hookStatus").at("BeginRenderPass").at("errorCode") == -5, "capture identity and hook diagnostics");
    check(json.at("resourcesSummary").size() == 2 &&
        json.at("resourcesSummary").at(1).at("creatorCallerModule") == "arke.dll" &&
        json.at("swapChains").at(0).at("backBuffers").at(0).at("width") == 2560, "resource and swap-chain metadata");
    const auto& frames = json.at("frames");
    check(frames.size() == 2 && frames.at(0).at("presentEndQpc") == frames.at(1).at("presentStartQpc") &&
        json.at("frameBoundary").at("qpc") == 25, "two consecutive Present intervals");
    const auto& lists = frames.at(0).at("submissions").at(0).at("commandLists");
    const auto& passes = lists.at(1).at("passes");
    check(lists.at(0).at("recordingObserved") == false && passes.size() == 6, "execution order and pass grouping");
    check(passes.at(0).at("clears").at(0).at("depth") == 0.0F &&
        passes.at(1).at("drawIndexedCount") == 2 && passes.at(1).at("totalIndexCount") == 10 &&
        passes.at(1).at("totalVertexCount") == 3 && passes.at(1).at("dsv").at("viewFormat") == "DXGI_FORMAT_D32_FLOAT",
        "clears, grouped draw totals and typed view formats");
    check(passes.at(2).at("callerModule") == "arke.dll" && passes.at(3).at("dsv").is_null() &&
        passes.at(4).at("dispatchCount") == 1, "module, binding and compute pass changes");
    check(passes.at(5).at("kind") == "render_pass" && passes.at(5).at("drawInstancedCount") == 1 &&
        passes.at(5).at("clears").at(0).at("depth") == 1.0F &&
        passes.at(5).at("barriers").at(0).at("afterState") == "DEPTH_READ" &&
        passes.at(5).at("callsByModule").at(0).at("callerModule") == "Minecraft.Windows.exe",
        "native render pass, depth transition and cross-module draw attribution");
    const auto& replay = frames.at(1).at("submissions").at(0).at("commandLists").at(0);
    check(replay.at("reusesRecording") == true && replay.at("recordingId") == lists.at(1).at("recordingId"),
        "replayed command lists reference their original pass summary");
}

void testCompositeSunConstants() {
    using namespace horizon::render;
    using namespace horizon::render::v2;
    CompositeConstants c{};
    FrameViewContext frame{};
    frame.view = {0,0,-1,0, 0,1,0,0, 1,0,0,0, 347,933,-56,1};
    frame.sunDirection = {1,1,0};
    for (auto mode : {RenderMode::VanillaClassicDx12, RenderMode::VanillaDeferredHdr, RenderMode::VanillaRayTracedComposite}) {
        setCompositeSun(c, frame, mode, SunShadowQuality::High);
        check(c.shadowSteps == 12 && c.sunDirInView[3] == 1 &&
              std::abs(c.sunDirInView[1] - 0.7071F) < 0.001F && std::abs(c.sunDirInView[2] + 0.7071F) < 0.001F,
              "sun direction must rotate as a vector, independent of camera translation");
        setCompositeSun(c, frame, mode, SunShadowQuality::Ultra);
        check(c.shadowSteps == 20 && c.shadowFlags == 1, "Ultra uses a jittered 20-step march");
        setCompositeSun(c, frame, mode, SunShadowQuality::Low);
        check(c.shadowSteps == 6 && !c.shadowFlags, "low quality uses six taps");
        setCompositeSun(c, frame, mode, SunShadowQuality::Off);
        check(!c.shadowSteps && c.sunDirInView[3] == 0, "off must disable ray marching");
    }
    for (auto mode : {RenderMode::ArkeShaderpack, RenderMode::ArkeL1Composite}) {
        setCompositeSun(c, frame, mode, SunShadowQuality::Ultra);
        check(!c.shadowSteps && !c.shadowFlags, "native contact shadow must not enter Arke");
    }
    frame.rain = 0.5F;
    setCompositeSun(c, frame, RenderMode::VanillaDeferredHdr, SunShadowQuality::Low);
    check(c.sunDirInView[3] == 0.25F, "rain attenuates sun");
    frame.rain = 1;
    setCompositeSun(c, frame, RenderMode::VanillaDeferredHdr, SunShadowQuality::Low);
    check(!c.shadowSteps, "full rain must disable tracing");
    frame.rain = 0;
    frame.sunDirection = {0,-1,0};
    setCompositeSun(c, frame, RenderMode::VanillaDeferredHdr, SunShadowQuality::High);
    check(!c.shadowSteps && c.sunDirInView[3] == 0, "no sun below the horizon or in Nether/End");
}

void testLiveAttachmentFiltering() {
    const auto neverAttachment = [](const D3D12_RESOURCE_DESC&) { return false; };
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_DESC desc{};
    void* out = nullptr;
    const auto args = std::tuple{&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                 static_cast<const D3D12_CLEAR_VALUE*>(nullptr), __uuidof(ID3D12Resource), &out};
    check(std::apply([&](auto... values) {
        return probe::observeHook<&ID3D12Device::CreateCommittedResource, true>(neverAttachment, values...) &&
               !probe::observeHook<&ID3D12Device::CreateCommittedResource, false>(neverAttachment, values...);
    }, args), "Live creation must see non-attachments to retire recycled addresses");
    check(probe::isArkeAttachmentLabel(L"colortex21 alt") && !probe::isArkeAttachmentLabel(nullptr) &&
          !probe::isArkeAttachmentLabel(L"colortex21 unrelated"), "Arke attachment labels match exact supported names");
    probe::AttachmentFilter filter;
    constexpr std::uintptr_t first = 0x80000000;
    check(!filter.maybe(first), "Empty filter must reject an unrelated resource pointer");
    for (std::uintptr_t i = 0; i < 8192; ++i) filter.insert(first + 64 * i);
    for (std::uintptr_t i = 0; i < 8192; ++i)
        check(filter.maybe(first + 64 * i), "Pointer filter must retain every tracked attachment");
    filter.clear();
    check(!filter.maybe(first), "Device metadata reset clears old filter entries");
}

} // namespace

int main() {
    try {
        testCompositeSunConstants();
        testHeadlessDiscovery();
        testCaptureJson();
        testLiveAttachmentFiltering();
        std::cout << "d3d12_probe_tests: 4 suites passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
