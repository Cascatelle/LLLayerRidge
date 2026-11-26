#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/scheduler.hpp"
#include "rd_bridge/probe/frame_probe.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <numbers>
#include <source_location>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace {

using namespace horizon::lod;

void check(bool value, std::string_view description,
           std::source_location location = std::source_location::current()) {
    if (!value) {
        throw std::runtime_error(std::string{location.file_name()} + ":" +
                                 std::to_string(location.line()) + " " + std::string{description});
    }
}

SubChunkSnapshot airSection(std::int32_t x, std::int32_t z, std::int16_t y = 0) {
    SubChunkSnapshot snapshot;
    snapshot.chunkX = x;
    snapshot.chunkZ = z;
    snapshot.sectionY = y;
    snapshot.mainLayer.fill(kAirMaterialId);
    snapshot.materialPalette.insert(snapshot.materialPalette.end(), {"minecraft:stone", "minecraft:water"});
    snapshot.skyLight.fill(15);
    return snapshot;
}

constexpr std::size_t column(std::size_t x, std::size_t z) { return z * kTileCols + x; }

void testIngest() {
    const ColorLut colors;
    const auto key = lod0KeyForChunk(37, 0, -1, -1);
    check(key.tileX == -1 && key.tileZ == -1, "negative chunk addresses floor into the correct tile");
    std::vector<SubChunkSnapshot> sections;
    for (std::int16_t y = -4; y <= 0; ++y) {
        sections.push_back(airSection(-1, -1, y));
    }
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // -64
    sections[2].mainLayer[SubChunkSnapshot::blockIndex(0, 15, 0)] = 1; // -17
    sections[3].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // -16
    sections[3].mainLayer[SubChunkSnapshot::blockIndex(0, 15, 0)] = 1; // -1
    sections[4].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // 0
    sections[3].extraLayer.emplace();
    (*sections[3].extraLayer)[SubChunkSnapshot::blockIndex(0, 15, 0)] = 2;
    sections[4].extraLayer.emplace();
    (*sections[4].extraLayer)[SubChunkSnapshot::blockIndex(0, 1, 0)] = 2;
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(2, 0, 0)] = kUnknownMaterialId;
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(2, 1, 0)] = 1;
    for (std::int16_t y = -4; y <= 0; ++y) {
        auto placeholder = airSection(-2, -1, y);
        placeholder.isPlaceholder = true;
        sections.push_back(std::move(placeholder));
    }
    const auto tile = ingestTile(key, sections, 10, 3, colors, SectionRange{-4, 0});
    const auto spans = tile.columnSpans(column(16, 16));
    check(tile.revision == 3 && tile.worldEpoch == 10, "tile revision and world epoch");
    check(tile.coverage[column(16, 16)] == ColumnCoverage::Occupied, "complete occupied column");
    check(spans.size() == 5, "three solid and two separate water intervals");
    check(spans[0].y0 == -64 && spans[0].y1 == -63, "bottom negative section height");
    check(spans[1].y0 == -17 && spans[1].y1 == -15, "interval merges over the -17/-16 boundary");
    check(spans[2].y0 == -1 && spans[2].y1 == 0 &&
          spans[2].flags == static_cast<std::uint8_t>(SpanFlags::Water), "waterlogged voxel preserves the extra layer");
    check(spans[3].y0 == -1 && spans[3].y1 == 1 &&
          spans[3].flags == static_cast<std::uint8_t>(SpanFlags::Opaque), "water leaves the supporting step intact");
    check(spans[4].y0 == 1 && spans[4].y1 == 2, "water above the step");
    check(tile.coverage[column(17, 16)] == ColumnCoverage::KnownAir, "known air");
    check(tile.coverage[column(18, 16)] == ColumnCoverage::Unknown &&
          tile.columnSpans(column(18, 16)).size() == 1, "unknown voxel retains known solid evidence");
    check(tile.coverage[column(0, 16)] == ColumnCoverage::Unknown &&
          tile.columnSpans(column(0, 16)).empty(), "air-filled placeholder stays unknown");
    check(tile.coverage[column(0, 0)] == ColumnCoverage::Unknown, "missing sub-chunk stays unknown");
    const auto mesh = buildTileMesh(tile, colors);
    check(mesh.statistics.water.top == 1, "open water is rendered and contained water is clipped");
}

void testDownsample() {
    const ColorLut colors;
    const TileKey key{37, 0, 1, -1, 0};
    std::array<LodTile, 4> fine;
    std::array<const LodTile*, 4> children{};
    for (std::size_t c = 0; c < fine.size(); ++c) {
        const auto x = -4 + 2 * static_cast<int>(c % 2);
        const auto z = 2 * static_cast<int>(c / 2);
        auto snap = airSection(x, z);
        if (c == 0) {
            for (std::size_t y : {0U, 1U, 4U, 8U, 9U}) {
                snap.mainLayer[SubChunkSnapshot::blockIndex(0, y, 0)] = 1;
            }
            snap.mainLayer[SubChunkSnapshot::blockIndex(1, 3, 1)] = 2;
            snap.mainLayer[SubChunkSnapshot::blockIndex(4, 0, 0)] = kUnknownMaterialId;
        } else if (c == 1) {
            std::swap(snap.materialPalette[1], snap.materialPalette[2]);
            snap.mainLayer[SubChunkSnapshot::blockIndex(0, 2, 0)] = 2;
        }
        fine[c] = ingestTile(lod0KeyForChunk(37, 0, x, z), std::span{&snap, 1}, 5, 1, colors);
        children[c] = &fine[c];
    }
    const auto tile = downsampleTile(key, children, 5, 2);
    const auto spans = tile.columnSpans(column(0, 0));
    check(spans.size() == 4, "endpoint sweep preserves a bridge, an isolated run and water");
    check(spans[0].y0 == 0 && spans[0].y1 == 2 && spans[3].y0 == 8 && spans[3].y1 == 10,
          "base and overhang are separated by open intervals");
    check(spans[1].flags == static_cast<std::uint8_t>(SpanFlags::Water) &&
          tile.materialPalette[spans[1].materialId] == "minecraft:water", "water stays separate");
    check(tile.coverage[column(1, 0)] == ColumnCoverage::KnownAir, "four known-air fine columns");
    check(tile.coverage[column(2, 0)] == ColumnCoverage::Unknown, "one unknown contributor propagates");
    const auto otherChild = tile.columnSpans(column(16, 0));
    check(otherChild.size() == 1 && otherChild[0].y0 == 2 &&
          tile.materialPalette[otherChild[0].materialId] == "minecraft:stone", "quadrant and palette remapping");
    const auto far = downsampleTile(key, children, 5, 3, {3});
    const auto simplified = far.columnSpans(0);
    check(simplified.size() == 3 && simplified[2].y0 == 8 && simplified[2].y1 == 10,
          "far budget keeps the top surface and removes the thin isolated run");
    children[3] = nullptr;
    const auto incomplete = downsampleTile(key, children, 5, 4);
    check(incomplete.coverage[column(16, 16)] == ColumnCoverage::Unknown, "missing child quadrant stays unknown");
    auto tallerWindow = airSection(-2, 0);
    fine[1] = ingestTile(fine[1].key, std::span{&tallerWindow, 1}, 5, 2, colors, SectionRange{-1, 0});
    const auto mixedWindows = downsampleTile(key, children, 5, 5);
    check(mixedWindows.sampledSections == SectionRange{-1, 0} &&
          mixedWindows.coverage[column(1, 0)] == ColumnCoverage::Unknown,
          "a smaller sampling window cannot mark the expanded parent column as known air");
}

void testGreedyMeshing() {
    ColorLut colors;
    auto snap = airSection(0, 0);
    for (std::size_t z = 0; z < kSectionSize; ++z) {
        for (std::size_t x = 0; x < kSectionSize; ++x) {
            snap.mainLayer[SubChunkSnapshot::blockIndex(x, 0, z)] = 1;
        }
    }
    const auto tile = ingestTile({37, 0, 0, 0, 0}, std::span{&snap, 1}, 0, 1, colors);
    const auto mesh = buildTileMesh(tile, colors);
    check(mesh.statistics.rawOpaque.top == 256 && mesh.statistics.opaque.top == 1,
          "16x16 horizontal plane merges to one top quad");
    check(mesh.statistics.opaque.total() == 6 && mesh.opaqueVertices.size() == 24 &&
          mesh.opaqueIndices.size() == 36, "flat patch becomes a six-quad cuboid");
    check(std::ranges::all_of(mesh.opaqueIndices, [&](auto i) { return i < mesh.opaqueVertices.size(); }),
          "all generated indices reference existing vertices");
    for (std::size_t i = 0; i < mesh.opaqueIndices.size(); i += 3) {
        const auto& a = mesh.opaqueVertices[mesh.opaqueIndices[i]];
        const auto& b = mesh.opaqueVertices[mesh.opaqueIndices[i + 1]];
        const auto& c = mesh.opaqueVertices[mesh.opaqueIndices[i + 2]];
        const std::array ab{b.x - a.x, b.y - a.y, b.z - a.z};
        const std::array ac{c.x - a.x, c.y - a.y, c.z - a.z};
        const std::array cross{ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2],
                               ab[0] * ac[1] - ab[1] * ac[0]};
        check(cross[0] * a.normal[0] + cross[1] * a.normal[1] + cross[2] * a.normal[2] > 0,
              "triangle winding agrees with face normal");
    }
    colors.replaceOverrides({{"minecraft:stone", {{1.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 0.0F}}}});
    check(buildTileMesh(tile, colors).opaqueVertices.front().rgba[0] == 255, "resource override refreshes mesh color");
}

void testCameraRelative() {
    const auto center = computeTileOriginRelative(0, 0, 0.1234567, -27.75, -0.2345678);
    for (std::int64_t origin : {100000, -100000}) {
        const auto shift = static_cast<double>(origin);
        const auto far = computeTileOriginRelative(origin, origin, shift + 0.1234567, -27.75, shift - 0.2345678);
        for (std::size_t axis = 0; axis < center.size(); ++axis) {
            check(std::abs(far[axis] - center[axis]) < 1.0e-4F, "camera-relative offset is translation invariant");
        }
    }
}

void testScheduler() {
    LodScheduler scheduler;
    check(scheduler.wantsSplit(2.0, false) && !scheduler.wantsSplit(1.99, false), "2.0 px split threshold");
    check(scheduler.wantsSplit(1.26, true) && !scheduler.wantsSplit(1.25, true), "1.25 px merge threshold");
    check(std::abs(projectedErrorPixels(1.0, 250.0, 1000.0, std::numbers::pi / 2.0) - 2.0) < 1.0e-9,
          "screen-space geometric projection");
    TileSlot slot;
    check(!slot.advance(TileSlotState::Empty, TileSlotState::GpuReady), "slot rejects skipped upload states");
    check(slot.advance(TileSlotState::Empty, TileSlotState::Queued) &&
          slot.advance(TileSlotState::Queued, TileSlotState::CpuReady) &&
          slot.advance(TileSlotState::CpuReady, TileSlotState::UploadPending) &&
          slot.advance(TileSlotState::UploadPending, TileSlotState::GpuReady), "ordered tile slot transitions");

    const std::array roots{TileKey{1, 0, 2, 0, 0}, TileKey{1, 0, 2, 1, 0}};
    const TileKey edge{1, 0, 1, 1, 0};
    std::unordered_map<TileKey, TileSlotState> states;
    states[roots[0]] = states[roots[1]] = TileSlotState::GpuReady;
    const auto state = [&](const TileKey& key) {
        const auto found = states.find(key);
        return found == states.end() ? TileSlotState::Empty : found->second;
    };
    double screenError = 2.0;
    const auto error = [&](const TileKey& key) { return key == roots[0] || key == edge ? screenError : 0.0; };
    auto selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2 && selection.requested.size() == 4, "missing children keep parent visible");
    for (const auto& child : selection.requested) {
        states[child] = TileSlotState::GpuReady;
    }
    states[edge] = TileSlotState::UploadPending;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2, "three GPU-ready children cannot replace the parent");
    states[edge] = TileSlotState::GpuReady;
    screenError = 1.5;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 5 && std::ranges::find(selection.visible, roots[0]) == selection.visible.end(),
          "all four children replace parent inside the hysteresis band");
    screenError = 2.0;
    selection = scheduler.select(roots, error, state);
    check(selection.requested.size() == 8, "requests both the deeper children and the coarse neighbor's children");
    for (const auto& child : selection.requested) {
        if (child.lod == 0) {
            states[child] = TileSlotState::GpuReady;
        }
    }
    selection = scheduler.select(roots, error, state);
    check(std::ranges::find(selection.visible, edge) != selection.visible.end(), "coarse neighbor prevents a two-level seam");
    for (const auto& child : selection.requested) {
        states[child] = TileSlotState::GpuReady;
    }
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 11 && std::ranges::find(selection.visible, edge) == selection.visible.end() &&
          std::ranges::find(selection.visible, roots[1]) == selection.visible.end(),
          "coarse neighbor refines before the deeper edge tile");
    screenError = 1.25;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2, "merge restores ready parents");
}

void testFrameProbe() {
    namespace probe = horizon::rd::probe;
    using namespace std::chrono_literals;

    const auto now = probe::stamp(0);
    const auto dir = std::filesystem::temp_directory_path() /
        ("horizon-m0-test-" + std::to_string(now.qpc) + "-" + std::to_string(now.threadId));
    check(std::filesystem::create_directory(dir), "create unique probe test directory");
    struct ScratchDirectory {
        const std::filesystem::path& path;
        ~ScratchDirectory() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } scratch{dir};

    probe::FrameProbe monitor;
    auto capture = [&](std::string_view reason, bool pix) {
        std::string id;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (id.empty() && std::chrono::steady_clock::now() < deadline) {
            id = monitor.requestCapture(reason, dir, pix);
            if (id.empty()) {
                std::this_thread::sleep_for(5ms);
            }
        }
        check(!id.empty(), "capture request accepted");
        monitor.stop(); // The worker must write an accepted capture before returning from stop().
        std::ifstream input(dir / (id + "_cpu.json"));
        nlohmann::json json;
        input >> json;
        check(json.at("captureId") == id && json.at("reason").get_ref<const std::string&>() == reason,
              "JSON capture identity");
        check(json.at("gpuCaptureStatus") == "gpu_capture_unavailable", "CPU capture works without PIX");
        return json;
    };

    monitor.start();
    const auto empty = capture("clean", false);
    check(empty.at("captureComplete") == true && empty.at("cameraFrames").empty(), "clean capture");

    const auto triggerFile = dir / "trigger_capture";
    {
        std::ofstream trigger(triggerFile);
        check(trigger.good(), "fixture trigger created");
    }
    monitor.start(triggerFile);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!monitor.fileTriggerPending() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    check(monitor.fileTriggerPending() && !std::filesystem::exists(triggerFile), "worker consumed one trigger file");
    monitor.acknowledgeFileTrigger();
    check(!monitor.fileTriggerPending(), "render side can acknowledge the file trigger");
    monitor.stop();
    monitor.start();
    // Let the worker enter its indefinite wait so the next records exercise eviction without polling contention.
    std::this_thread::sleep_for(10ms);

    probe::ModEnvironmentSnapshot environment;
    environment.arkeInstalled = true;
    environment.arkeEnabled = true;
    environment.arkeVersion = "1.2.3";
    monitor.setEnvironment(environment);
    const auto epoch = monitor.advanceWorldEpoch();
    for (std::uint64_t i = 1; i <= 64; ++i) {
        probe::CameraFrameSample frame;
        frame.frameSeq = i;
        frame.stamp = {static_cast<std::int64_t>(i), now.threadId, epoch};
        frame.mainViewIndex = 0;
        frame.views.push_back({.drawClouds = true});
        monitor.recordFrame(std::move(frame));
    }
    for (std::int64_t i = 256; i != 0; --i) {
        probe::HookEventSample event;
        event.stamp = {i, now.threadId, epoch};
        event.event = probe::HookEvent::SetupFog;
        event.skyIntensityOverride = 0.25F;
        monitor.recordEvent(std::move(event));
    }
    constexpr auto lastChunk = static_cast<std::int32_t>(probe::kSubChunkCapacity + 1);
    for (std::int32_t x = 0; x <= lastChunk; ++x) {
        auto sample = std::make_unique<probe::SampledSubChunk>();
        sample->snapshot = airSection(x, 0, -1);
        sample->stats.worldEpoch = epoch;
        sample->stats.revision = 1;
        sample->stats.initialized = true;
        sample->stats.hasMainLayer = true;
        sample->stats.knownAir = x != lastChunk;
        if (x == lastChunk) {
            sample->snapshot.mainLayer[SubChunkSnapshot::blockIndex(1, 0, 1)] = 1;
            sample->snapshot.extraLayer.emplace();
            (*sample->snapshot.extraLayer)[SubChunkSnapshot::blockIndex(3, 0, 1)] = 2;
            sample->stats.extraWaterBlocks = 1;
        }
        monitor.recordSubChunk(std::move(sample));
    }
    for (const auto x : {lastChunk, lastChunk + 1}) {
        auto placeholder = std::make_unique<probe::SampledSubChunk>();
        placeholder->snapshot = airSection(x, 0, -1);
        placeholder->snapshot.isPlaceholder = true;
        placeholder->stats.worldEpoch = epoch;
        monitor.recordSubChunk(std::move(placeholder));
    }

    const auto json = capture("trigger_file", true);
    check(json.at("captureId") > empty.at("captureId"), "IDs increase across capture and restart");
    check(json.at("captureComplete") == true && json.at("droppedRecords") == 0 &&
          json.at("evictedRecords") == 32 + 128 + 2, "normal ring rotation is disclosed as eviction");
    check(json.at("environment").at("arkeVersion") == "1.2.3", "environment snapshot preserved");
    const auto& frames = json.at("cameraFrames");
    check(frames.size() == probe::kFrameCapacity && frames.front().at("frameSeq") > 1 &&
          frames.back().at("views").at(0).at("drawClouds") == true, "latest frame window and view fields");
    const auto& events = json.at("hookEvents");
    check(events.size() == probe::kHookEventCapacity && events.front().at("qpc") < events.back().at("qpc") &&
          events.front().at("skyIntensityOverride") == 0.25F, "hook window sorted by entry QPC");
    const auto& report = json.at("subChunkProbe");
    check(report.at("total") == probe::kSubChunkCapacity && report.at("samples").size() == probe::kSubChunkCapacity &&
          report.at("negativeY") == probe::kSubChunkCapacity && report.at("waterExtraLayer") == 1 &&
          report.at("knownAir") == probe::kSubChunkCapacity - 1 && report.at("placeholders") == 0,
          "bounded terrain report retains populated samples over placeholders");
    check(report.at("totalSpans") == 2 && report.at("opaqueQuads") > 0 && report.at("waterQuads") > 0 &&
          report.at("estimatedVertexBytes") > 0 && report.at("estimatedIndexBytes") > 0, "real ingest and mesh sizes");
    monitor.start();
    monitor.recordDrop();
    const auto dropped = capture("explicit_drop", false);
    check(dropped.at("captureComplete") == false && dropped.at("droppedRecords") == 1 &&
          dropped.at("evictedRecords") == 0, "actual recording drops mark a capture incomplete");
}

} // namespace

int main() {
    try {
        testIngest();
        testDownsample();
        testGreedyMeshing();
        testCameraRelative();
        testScheduler();
        testFrameProbe();
        std::cout << "lod_core_tests: 6 suites passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
