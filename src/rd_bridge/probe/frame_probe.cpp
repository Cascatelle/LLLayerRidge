#include "frame_probe.hpp"

#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace horizon::rd::probe {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

template <class T, std::size_t Capacity>
class Ring {
public:
    // Return true when this record displaced the oldest record.
    bool push(T record, std::size_t limit = Capacity) noexcept {
        const bool full = size_ == limit;
        if (full) {
            pop();
        }
        (*this)[size_] = std::move(record);
        ++size_;
        return full;
    }

    T& operator[](std::size_t offset) noexcept {
        return records_[(head_ + offset) % Capacity];
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    void erase(std::size_t offset) noexcept {
        for (auto i = offset; i + 1 < size_; ++i) {
            (*this)[i] = std::move((*this)[i + 1]);
        }
        (*this)[--size_] = {};
    }

    T pop() noexcept {
        auto result = std::exchange(records_[head_], T{});
        head_ = (head_ + 1) % Capacity;
        --size_;
        return result;
    }

private:
    std::array<T, Capacity> records_{};
    std::size_t head_{};
    std::size_t size_{};
};

template <class T, std::size_t Capacity>
void drain(Ring<T, Capacity>& ring, std::vector<T>& records) {
    while (ring.size() != 0) {
        records.emplace_back(ring.pop());
    }
}

struct Capture {
    std::string id;
    std::string reason;
    std::filesystem::path directory;
    bool enablePixTrigger{};
    SampleStamp requestedAt;
    ModEnvironmentSnapshot environment;
    std::uint64_t droppedRecords{};
    std::uint64_t evictedRecords{};
    std::vector<CameraFrameSample> frames;
    std::optional<FrameProbe::CompletedLodDraw> completedDraw;
    std::vector<HookEventSample> events;
    std::vector<std::unique_ptr<SampledSubChunk>> subChunks;
};

SubChunkProbeReport ingestSubChunks(Capture& capture) {
    struct TileBatch {
        std::vector<lod::SubChunkSnapshot> snapshots;
        std::uint64_t revision{};
    };
    std::unordered_map<lod::TileKey, TileBatch> batches;
    SubChunkProbeReport report;
    for (auto& record : capture.subChunks) {
        const auto& stats = record->stats;
        if (stats.worldEpoch != capture.requestedAt.worldEpoch) {
            continue;
        }
        const auto& snapshot = record->snapshot;
        ++report.total;
        report.negativeY += snapshot.sectionY < 0;
        report.waterExtraLayer += stats.extraWaterBlocks != 0;
        report.placeholders += snapshot.isPlaceholder;
        report.knownAir += stats.knownAir;
        report.samples.push_back({snapshot.chunkX, snapshot.chunkZ, snapshot.sectionY, snapshot.isPlaceholder, stats});

        auto key = lod::lod0KeyForChunk(static_cast<std::uint64_t>(stats.worldEpoch), stats.dimensionId,
                                        snapshot.chunkX, snapshot.chunkZ);
        auto& batch = batches[key];
        batch.revision = std::max(batch.revision, stats.revision);
        batch.snapshots.push_back(std::move(record->snapshot));
    }

    const lod::ColorLut colors;
    report.tileCount = batches.size();
    for (const auto& [key, batch] : batches) {
        const auto tile = lod::ingestTile(key, batch.snapshots, capture.requestedAt.worldEpoch, batch.revision, colors);
        const auto mesh = lod::buildTileMesh(tile, colors);
        report.totalSpans += tile.spans.size();
        report.opaqueQuads += mesh.statistics.opaque.total();
        report.waterQuads += mesh.statistics.water.total();
        report.estimatedVertexBytes += (mesh.opaqueVertices.size() + mesh.waterVertices.size()) * sizeof(lod::LodVertex);
        report.estimatedIndexBytes += (mesh.opaqueIndices.size() + mesh.waterIndices.size()) * sizeof(std::uint32_t);
    }
    return report;
}

template <class T>
Json nullable(const std::optional<T>& value) {
    return value ? Json(*value) : Json(nullptr);
}

Json stampJson(const SampleStamp& sample) {
    return {{"qpc", sample.qpc}, {"threadId", sample.threadId}, {"worldEpoch", sample.worldEpoch}};
}

Json cameraJson(const std::optional<CameraParameters>& sample) {
    if (!sample) {
        return nullptr;
    }
    const auto& camera = *sample;
    return {{"fov", camera.fov}, {"aspectRatio", camera.aspectRatio}, {"cameraForward", camera.cameraForward},
            {"cameraUp", camera.cameraUp}, {"worldOrigin", camera.worldOrigin}, {"view", camera.view},
            {"proj", camera.proj}, {"itemInHandView", nullable(camera.itemInHandView)},
            {"itemInHandProj", nullable(camera.itemInHandProj)}};
}

Json viewJson(const ViewSample& view) {
    return {{"cameraPos", view.cameraPos}, {"cameraTargetPos", view.cameraTargetPos}, {"fogColor", view.fogColor},
            {"skyColor", view.skyColor}, {"skyZenithColor", view.skyZenithColor}, {"skyHorizonColor", view.skyHorizonColor},
            {"sunriseColor", view.sunriseColor}, {"renderDistance", view.renderDistance},
            {"skyBrightnessScalar", view.skyBrightnessScalar}, {"cameraAboveClouds", view.cameraAboveClouds},
            {"cameraUnderLiquid", view.cameraUnderLiquid}, {"drawClouds", view.drawClouds},
            {"isFancyRendering", view.isFancyRendering}, {"drawSky", view.drawSky}, {"drawSkyObjects", view.drawSkyObjects},
            {"isShadowPass", view.isShadowPass}, {"isEndDimension", view.isEndDimension}, {"timeOfDay", view.timeOfDay},
            {"sunAngleOne", view.sunAngleOne}, {"fogLevel", view.fogLevel}, {"ambientBrightness", view.ambientBrightness},
            {"skyDarken", view.skyDarken}};
}

Json frameJson(const CameraFrameSample& frame) {
    auto json = stampJson(frame.stamp);
    json["frameSeq"] = frame.frameSeq;
    json["camera"] = cameraJson(frame.camera);
    json["clearBufferColor"] = frame.clearBufferColor;
    json["mainViewIndex"] = nullable(frame.mainViewIndex);
    auto views = Json::array();
    for (const auto& view : frame.views) {
        views.push_back(viewJson(view));
    }
    json["views"] = std::move(views);
    return json;
}

Json eventJson(const HookEventSample& event) {
    constexpr std::array names{"setupCamera", "setupFog", "renderLevel", "onWillChangeDimension"};
    auto json = stampJson(event.stamp);
    json["event"] = names[static_cast<std::size_t>(event.event)];
    json["frameSeq"] = nullable(event.frameSeq);
    json["camera"] = cameraJson(event.camera);
    json["cameraSetupArgument"] = nullable(event.cameraSetupArgument);
    json["skyIntensityOverride"] = nullable(event.skyIntensityOverride);
    json["underwaterVisionClarity"] = nullable(event.underwaterVisionClarity);
    return json;
}

Json subChunksJson(const SubChunkProbeReport& report) {
    auto samples = Json::array();
    for (const auto& sample : report.samples) {
        const auto& stats = sample.stats;
        samples.push_back({{"chunkX", sample.chunkX}, {"chunkZ", sample.chunkZ}, {"sectionY", sample.sectionY},
            {"isPlaceholder", sample.isPlaceholder}, {"dimensionId", stats.dimensionId}, {"worldEpoch", stats.worldEpoch},
            {"revision", stats.revision}, {"subChunkState", stats.subChunkState},
            {"renderTrackingVersion", stats.renderTrackingVersion},
            {"mainAirBlocks", stats.mainAirBlocks}, {"unknownBlocks", stats.unknownBlocks},
            {"mainWaterBlocks", stats.mainWaterBlocks}, {"extraWaterBlocks", stats.extraWaterBlocks},
            {"initialized", stats.initialized}, {"hasMainLayer", stats.hasMainLayer}, {"hasExtraLayer", stats.hasExtraLayer},
            {"hasSkyLight", stats.hasSkyLight}, {"hasBlockLight", stats.hasBlockLight},
            {"hasMaxSkyLight", stats.hasMaxSkyLight}, {"knownAir", stats.knownAir}});
    }
    return {{"total", report.total}, {"negativeY", report.negativeY}, {"waterExtraLayer", report.waterExtraLayer},
            {"placeholders", report.placeholders}, {"knownAir", report.knownAir}, {"tileCount", report.tileCount},
            {"totalSpans", report.totalSpans}, {"opaqueQuads", report.opaqueQuads}, {"waterQuads", report.waterQuads},
            {"estimatedVertexBytes", report.estimatedVertexBytes}, {"estimatedIndexBytes", report.estimatedIndexBytes},
            {"samples", std::move(samples)}};
}

Json environmentJson(const ModEnvironmentSnapshot& environment) {
    return {{"arkeInstalled", environment.arkeInstalled}, {"arkeEnabled", environment.arkeEnabled},
            {"arkeDllLoaded", environment.arkeDllLoaded}, {"arkeVersion", environment.arkeVersion},
            {"lamiumInstalled", environment.lamiumInstalled}, {"lamiumEnabled", environment.lamiumEnabled},
            {"ysmInstalled", environment.ysmInstalled}, {"ysmEnabled", environment.ysmEnabled}};
}

void writeCapture(Capture& capture) {
    std::filesystem::create_directories(capture.directory);
    const auto output = capture.directory / (capture.id + "_cpu.json");
    const auto pixPath = capture.directory / (capture.id + ".wpix");
    if (std::filesystem::exists(output) || std::filesystem::exists(pixPath)) {
        throw std::runtime_error("Capture files already exist");
    }

    capture.environment.arkeDllLoaded = GetModuleHandleW(L"arke.dll") != nullptr;
    const char* gpuStatus = "gpu_capture_unavailable";
    std::optional<HRESULT> pixResult;
    std::optional<SampleStamp> pixCalledAt;
    if (capture.enablePixTrigger) {
        using PixCapture = HRESULT(WINAPI*)(PCWSTR, UINT32);
        if (const auto module = GetModuleHandleW(L"WinPixGpuCapturer.dll")) {
            auto entry = GetProcAddress(module, "PIXGpuCaptureNextFrames");
            if (entry == nullptr) {
                // PIX's inline pix3_win.h wrapper resolves this export with the same signature.
                entry = GetProcAddress(module, "CaptureNextFrame");
            }
            const auto captureNext = std::bit_cast<PixCapture>(entry);
            if (captureNext != nullptr) {
                pixCalledAt = stamp(capture.requestedAt.worldEpoch);
                pixResult = captureNext(pixPath.c_str(), 1);
                gpuStatus = SUCCEEDED(*pixResult) ? "pix_requested" : "pix_request_failed";
            }
        }
    }

    auto frames = Json::array();
    std::ranges::sort(capture.frames, {}, &CameraFrameSample::frameSeq);
    for (const auto& frame : capture.frames) {
        frames.push_back(frameJson(frame));
    }
    auto events = Json::array();
    std::stable_sort(capture.events.begin(), capture.events.end(), [](const auto& a, const auto& b) {
        return a.stamp.qpc < b.stamp.qpc;
    });
    for (const auto& event : capture.events) {
        events.push_back(eventJson(event));
    }

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    Json json{{"schemaVersion", 1}, {"captureId", capture.id}, {"reason", capture.reason},
              {"requestedAt", stampJson(capture.requestedAt)}, {"qpcFrequency", frequency.QuadPart},
              {"captureComplete", capture.droppedRecords == 0}, {"droppedRecords", capture.droppedRecords},
              {"evictedRecords", capture.evictedRecords},
              {"enablePixTrigger", capture.enablePixTrigger}, {"gpuCaptureStatus", gpuStatus},
              {"pixCalledAt", pixCalledAt ? stampJson(*pixCalledAt) : Json(nullptr)},
              {"pixHresult", nullable(pixResult)}, {"environment", environmentJson(capture.environment)},
              {"cameraFrames", std::move(frames)}, {"hookEvents", std::move(events)},
              {"subChunkProbe", subChunksJson(ingestSubChunks(capture))}};

    if (const auto& draw = capture.completedDraw) {
        json["completedLodDraw"] = {{"fence", draw->fence}, {"worldEpoch", draw->epoch},
            {"depthCameraQpc", draw->depthCameraQpc}, {"latestCameraQpc", draw->latestCameraQpc},
            {"eye", draw->eye}, {"drawnNodes", draw->drawnNodes}, {"selectedNodesByLod", draw->selectedNodesByLod}};
        if (draw->watchedNode) {
            json["completedLodDraw"]["watchedNode"] = {{"key", *draw->watchedNode},
                {"resident", draw->watchedResident}, {"selected", draw->watchedSelected},
                {"requiredChildMask", draw->watchedChildMasks[0]}, {"readyChildMask", draw->watchedChildMasks[1]},
                {"residentChildMask", draw->watchedChildMasks[2]}, {"selectedChildMask", draw->watchedChildMasks[3]},
                {"selectedDeeperOctantMask", draw->watchedChildMasks[4]}};
            constexpr std::array reasons{"undetermined", "known_empty", "outside_radius", "ancestor_coarse",
                "yield_to_children", "waiting_for_fine", "ancestor_fallback", "outside_frustum", "hi_z", "no_quads"};
            const auto code = draw->watchedSkipReason;
            json["completedLodDraw"]["watchedNode"]["decision"] = draw->watchedSelected ? "selected" :
                !draw->watchedResident ? "not_resident" : code < reasons.size() ? reasons[code] : "undetermined";
        }
        if (draw->selectedKeyFingerprint) {
            json["completedLodDraw"]["selectedKeyFingerprint"] = *draw->selectedKeyFingerprint;
        }
    }

    auto temporary = output;
    temporary += ".tmp";
    try {
        std::ofstream stream;
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        stream.open(temporary, std::ios::binary | std::ios::trunc);
        stream << json.dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
        stream.close();
        std::filesystem::rename(temporary, output);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

} // namespace

struct FrameProbe::Impl {
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic_bool running{};
    bool processing{};
    std::thread worker;
    ErrorHandler onError;
    std::filesystem::path triggerFile;
    std::atomic_bool triggerPending{};
    std::atomic<std::int64_t> epoch{};
    std::atomic<std::uint64_t> droppedRecords{};
    std::uint64_t evictedRecords{};
    std::size_t subChunkLimit{};
    ModEnvironmentSnapshot environment;
    Ring<CameraFrameSample, kFrameCapacity> frames;
    Ring<HookEventSample, kHookEventCapacity> events;
    Ring<std::unique_ptr<SampledSubChunk>, kSubChunkCapacity> subChunks;
    std::optional<Capture> pending;
    std::uint64_t captureSeq{};
    std::chrono::system_clock::time_point lastCaptureTime{};

    template <class T, std::size_t Capacity>
    void record(Ring<T, Capacity>& ring, T sample) noexcept {
        if (!running.load(std::memory_order_relaxed)) return;
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock) {
            ++droppedRecords;
        } else if (running && ring.push(std::move(sample))) {
            ++evictedRecords;
        }
    }

    void reportError(std::string_view message) const noexcept {
        try {
            if (onError) {
                onError(message);
            }
        } catch (...) {
            // Logging must not terminate the worker.
        }
    }

    void pollTrigger() {
        if (triggerFile.empty() || triggerPending.load()) {
            return;
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(triggerFile, error))) {
            return;
        }
        if (std::filesystem::remove(triggerFile, error)) {
            triggerPending.store(true);
        } else if (error) {
            reportError(error.message());
        }
    }

    void run() {
        auto nextPoll = Clock::now();
        for (;;) {
            std::optional<Capture> job;
            bool poll{};
            {
                std::unique_lock lock(mutex);
                const auto ready = [this] { return pending || !running; };
                if (triggerFile.empty()) {
                    wake.wait(lock, ready);
                } else {
                    wake.wait_until(lock, nextPoll, ready);
                }
                if (!running && !pending) {
                    break;
                }
                if (pending) {
                    job.emplace(std::move(*pending));
                    pending.reset();
                    processing = true;
                }
                poll = running && !triggerFile.empty() && Clock::now() >= nextPoll;
            }

            if (poll) {
                nextPoll = Clock::now() + 100ms;
                try {
                    pollTrigger();
                } catch (const std::exception& error) {
                    reportError(error.what());
                }
            }
            if (job) {
                try {
                    writeCapture(*job);
                } catch (const std::exception& error) {
                    reportError(error.what());
                } catch (...) {
                    reportError(job->id);
                }
                job.reset();
                std::lock_guard lock(mutex);
                processing = false;
            }
        }
    }
};

SampleStamp stamp(std::int64_t worldEpoch) noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return {counter.QuadPart, GetCurrentThreadId(), worldEpoch};
}

FrameProbe::FrameProbe() : impl_(std::make_unique<Impl>()) {}
FrameProbe::~FrameProbe() { stop(); }

void FrameProbe::start(std::filesystem::path triggerFile, std::size_t subChunkLimit, ErrorHandler onError) {
    auto& state = *impl_;
    std::lock_guard lock(state.mutex);
    if (state.running) {
        return;
    }
    state.triggerFile = std::move(triggerFile);
    state.onError = std::move(onError);
    state.subChunkLimit = std::min(subChunkLimit, kSubChunkCapacity);
    state.droppedRecords = 0;
    state.evictedRecords = 0;
    state.triggerPending = false;
    state.worker = std::thread([&state] { state.run(); });
    state.running = true;
}

void FrameProbe::stop() {
    auto& state = *impl_;
    {
        std::lock_guard lock(state.mutex);
        state.running = false;
    }
    state.wake.notify_one();
    if (state.worker.joinable()) {
        state.worker.join();
    }
    std::lock_guard lock(state.mutex);
    state.frames = {};
    state.events = {};
    state.subChunks = {};
    state.onError = {};
}

void FrameProbe::setEnvironment(ModEnvironmentSnapshot environment) {
    std::lock_guard lock(impl_->mutex);
    impl_->environment = std::move(environment);
}

std::int64_t FrameProbe::worldEpoch() const noexcept { return impl_->epoch.load(); }
std::int64_t FrameProbe::advanceWorldEpoch() noexcept { return ++impl_->epoch; }
bool FrameProbe::fileTriggerPending() const noexcept { return impl_->triggerPending.load(); }
void FrameProbe::acknowledgeFileTrigger() noexcept { impl_->triggerPending.store(false); }

void FrameProbe::recordFrame(CameraFrameSample sample) noexcept {
    impl_->record(impl_->frames, std::move(sample));
}
void FrameProbe::recordEvent(HookEventSample sample) noexcept {
    impl_->record(impl_->events, std::move(sample));
}
void FrameProbe::recordDrop() noexcept { ++impl_->droppedRecords; }

void FrameProbe::recordSubChunk(std::unique_ptr<SampledSubChunk> sample) noexcept {
    if (!sample) {
        return;
    }
    auto& state = *impl_;
    std::unique_lock lock(state.mutex, std::try_to_lock);
    if (!lock) {
        recordDrop();
        return;
    }
    if (!state.running || state.subChunkLimit == 0 || sample->stats.worldEpoch != worldEpoch()) {
        return;
    }
    auto& ring = state.subChunks;
    while (ring.size() != 0 && ring[0]->stats.worldEpoch != sample->stats.worldEpoch) {
        ring.pop();
    }
    const auto populated = [](const SampledSubChunk& record) {
        return record.stats.initialized && record.stats.hasMainLayer && !record.snapshot.isPlaceholder;
    };
    const bool incomingPopulated = populated(*sample);
    std::optional<std::size_t> firstUnpopulated;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        auto& existing = ring[i];
        const bool existingPopulated = populated(*existing);
        if (!existingPopulated && !firstUnpopulated) {
            firstUnpopulated = i;
        }
        if (existing->stats.dimensionId == sample->stats.dimensionId &&
            existing->snapshot.chunkX == sample->snapshot.chunkX &&
            existing->snapshot.chunkZ == sample->snapshot.chunkZ &&
            existing->snapshot.sectionY == sample->snapshot.sectionY) {
            if (incomingPopulated || !existingPopulated) {
                existing = std::move(sample);
            }
            return;
        }
    }
    if (ring.size() == state.subChunkLimit && firstUnpopulated) {
        ring.erase(*firstUnpopulated);
        ++state.evictedRecords;
    } else if (ring.size() == state.subChunkLimit && !incomingPopulated) {
        return; // Prefer populated sections when the sample budget is full.
    }
    if (ring.push(std::move(sample), state.subChunkLimit)) {
        ++state.evictedRecords;
    }
}

std::string FrameProbe::requestCapture(std::string_view reason, const std::filesystem::path& captureDir,
                                       bool enablePixTrigger, std::optional<CompletedLodDraw> completedDraw) {
    auto& state = *impl_;
    std::unique_lock lock(state.mutex, std::try_to_lock);
    if (!lock || !state.running || state.pending || state.processing) {
        return {};
    }

    Capture job;
    state.lastCaptureTime = std::max(state.lastCaptureTime, std::chrono::system_clock::now());
    const auto seconds = std::chrono::floor<std::chrono::seconds>(state.lastCaptureTime);
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(state.lastCaptureTime - seconds);
    job.id = std::format("m0_{:%Y%m%d_%H%M%S}_{:03}_{}_{:04}", seconds, milliseconds.count(),
                         GetCurrentProcessId(), ++state.captureSeq);
    auto id = job.id;
    job.reason = reason;
    job.directory = captureDir;
    job.enablePixTrigger = enablePixTrigger;
    job.requestedAt = stamp(worldEpoch());
    job.environment = state.environment;
    job.completedDraw = std::move(completedDraw);
    job.frames.reserve(state.frames.size());
    job.events.reserve(state.events.size());
    job.subChunks.reserve(state.subChunks.size());
    drain(state.frames, job.frames);
    drain(state.events, job.events);
    drain(state.subChunks, job.subChunks);
    job.droppedRecords = state.droppedRecords.exchange(0);
    job.evictedRecords = std::exchange(state.evictedRecords, 0);
    state.pending.emplace(std::move(job));
    lock.unlock();
    state.wake.notify_one();
    return id;
}

} // namespace horizon::rd::probe
