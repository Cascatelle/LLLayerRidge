#include "snapshot_adapter.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#define LL_MEMORY_OPERATORS
#include "ll/api/memory/MemoryOperators.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/mod/ModManagerRegistry.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/multiplayer/ClientLevel.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/client/renderer/game/PlayerRenderingParameters.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/minecraft_renderer/objects/FrameRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderData.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionType.h"

#include <Windows.h>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace horizon::mc::v26_60_9 {
namespace {

namespace probe = rd::probe;
using Json = nlohmann::json;
using Registry = ll::mod::ModManagerRegistry;
using ModEvent = Registry::ModCallbackType;

struct Config {
    int hotkeyVk = VK_F8;
    bool enableSubChunkProbe = true;
    bool enablePixTrigger = true;
    bool enableD3d12TopologyProbe = false;
    std::size_t maxSampledSubChunksPerCapture = probe::kSubChunkCapacity;
    std::uint64_t autoCaptureOnceAfterFrames = 0;
};

std::uint64_t readUnsigned(const Json& json, const char* key, std::uint64_t fallback) {
    const auto entry = json.find(key);
    if (entry == json.end()) {
        return fallback;
    }
    if (entry->is_number_unsigned()) {
        return entry->get<std::uint64_t>();
    }
    if (entry->is_number_integer()) {
        const auto value = entry->get<std::int64_t>();
        if (value >= 0) {
            return static_cast<std::uint64_t>(value);
        }
    }
    throw std::invalid_argument(std::string(key) + " must be a non-negative integer");
}

Config loadConfig(const std::filesystem::path& path) {
    Json json = Json::object();
    const bool exists = std::filesystem::exists(path);
    if (exists) {
        std::ifstream stream(path, std::ios::binary);
        stream >> json;
        if (!json.is_object()) {
            throw std::invalid_argument("config.json must contain a JSON object");
        }
    }
    Config config;
    config.hotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(readUnsigned(json, "hotkeyVk", VK_F8), 1, 254));
    config.enableSubChunkProbe = json.value("enableSubChunkProbe", config.enableSubChunkProbe);
    config.enablePixTrigger = json.value("enablePixTrigger", config.enablePixTrigger);
    config.enableD3d12TopologyProbe = json.value("enableD3d12TopologyProbe", config.enableD3d12TopologyProbe);
    config.maxSampledSubChunksPerCapture = static_cast<std::size_t>(std::min<std::uint64_t>(
        readUnsigned(json, "maxSampledSubChunksPerCapture", probe::kSubChunkCapacity), probe::kSubChunkCapacity));
    config.autoCaptureOnceAfterFrames = readUnsigned(json, "autoCaptureOnceAfterFrames", 0);

    const auto original = json;
    json["hotkeyVk"] = config.hotkeyVk;
    json["enableSubChunkProbe"] = config.enableSubChunkProbe;
    json["enablePixTrigger"] = config.enablePixTrigger;
    json["enableD3d12TopologyProbe"] = config.enableD3d12TopologyProbe;
    json["maxSampledSubChunksPerCapture"] = config.maxSampledSubChunksPerCapture;
    json["autoCaptureOnceAfterFrames"] = config.autoCaptureOnceAfterFrames;
    if (!exists || json != original) {
        std::filesystem::create_directories(path.parent_path());
        auto temporary = path;
        temporary += ".tmp";
        try {
            std::ofstream stream;
            stream.exceptions(std::ios::badbit | std::ios::failbit);
            stream.open(temporary, std::ios::binary | std::ios::trunc);
            stream << json.dump(2) << '\n';
            stream.close();
            std::filesystem::rename(temporary, path);
        } catch (...) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            throw;
        }
    }
    return config;
}

std::string utf8Path(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

bool isTrackedMod(std::string_view name) noexcept {
    return name == "arke" || name == "Lamium" || name == "YsmBedrock";
}

void updateEnvironment(probe::ModEnvironmentSnapshot& environment, std::string_view name,
                       ModEvent event = ModEvent::All) {
    const auto mod = Registry::getInstance().getMod(name);
    const bool installed = event != ModEvent::Unload && (mod || event != ModEvent::All);
    // 26.60.9 invokes listeners before applying the new enabled state.
    const bool enabled = installed && (event == ModEvent::Enable ||
        (event == ModEvent::All && mod && mod->isEnabled()));
    if (name == "arke") {
        environment.arkeInstalled = installed;
        environment.arkeEnabled = enabled;
        environment.arkeDllLoaded = GetModuleHandleW(L"arke.dll") != nullptr;
        if (installed && mod && mod->getManifest().version) {
            environment.arkeVersion = mod->getManifest().version->to_string();
        } else if (!installed || event == ModEvent::Load) {
            environment.arkeVersion.clear();
        }
    } else if (name == "Lamium") {
        environment.lamiumInstalled = installed;
        environment.lamiumEnabled = enabled;
    } else {
        environment.ysmInstalled = installed;
        environment.ysmEnabled = enabled;
    }
}

template <class Vector>
probe::Float3 copyVec3(const Vector& value) noexcept {
    return {value.x, value.y, value.z};
}

probe::Float4 copyColor(const mce::Color& color) noexcept {
    return {color.r, color.g, color.b, color.a};
}

probe::Matrix copyMatrix(const glm::mat4x4& matrix) noexcept {
    probe::Matrix copy{};
    std::copy_n(glm::value_ptr(matrix), copy.size(), copy.begin());
    return copy;
}

probe::CameraParameters copyCamera(const LevelRendererPlayer& player) noexcept {
    const auto& rendering = *player.mRenderingParameters;
    probe::CameraParameters camera;
    camera.fov = player.mFov;
    camera.aspectRatio = rendering.mAspectRatio;
    camera.cameraForward = copyVec3(*player.mCameraForward);
    camera.cameraUp = copyVec3(*player.mCameraUp);
    camera.worldOrigin = copyVec3(*rendering.mWorldOrigin);
    camera.view = copyMatrix(*rendering.mView);
    camera.proj = copyMatrix(*rendering.mProjection);
    if (const auto& itemView = *rendering.mItemInHandView) {
        camera.itemInHandView = copyMatrix(*itemView);
    }
    if (const auto& itemProj = *rendering.mItemInHandProjection) {
        camera.itemInHandProj = copyMatrix(*itemProj);
    }
    return camera;
}

probe::ViewSample copyView(const ViewRenderObject& object) noexcept {
    const auto& view = *object.mViewData;
    const auto& sky = *object.mSkyState;
    return {
        .cameraPos = copyVec3(*view.mCameraPos),
        .cameraTargetPos = copyVec3(*view.mCameraTargetPos),
        .fogColor = copyColor(*view.mFogColor),
        .skyColor = copyColor(*view.mSkyColor),
        .skyZenithColor = copyColor(*view.mSkyZenithColor),
        .skyHorizonColor = copyColor(*view.mSkyHorizonColor),
        .sunriseColor = copyColor(*view.mSunriseColor),
        .renderDistance = view.mRenderDistance,
        .skyBrightnessScalar = view.mSkyBrightnessScalar,
        .cameraAboveClouds = view.mCameraAboveClouds,
        .cameraUnderLiquid = view.mCameraUnderLiquid,
        .drawClouds = view.mDrawClouds,
        .isFancyRendering = view.mIsFancyRendering,
        .drawSky = view.mDrawSky,
        .drawSkyObjects = view.mDrawSkyObjects,
        .isShadowPass = view.mIsShadowPass,
        .isEndDimension = view.mIsEndDimension,
        .timeOfDay = sky.mTimeOfDay,
        .sunAngleOne = sky.mSunAngleOne,
        .fogLevel = sky.mFogLevel,
        .ambientBrightness = sky.mAmbientBrightness,
        .skyDarken = sky.mSkyDarken,
    };
}

struct HookRegistrations;

class HorizonMod {
public:
    static HorizonMod& instance() {
        static HorizonMod mod;
        return mod;
    }

    bool load() noexcept;
    bool enable() noexcept;
    bool disable() noexcept;
    bool unload() noexcept;

    [[nodiscard]] std::optional<probe::SampleStamp> setupCameraStamp() noexcept;
    void onRenderLevel(const LevelRenderer& renderer, const FrameRenderObject& frame) noexcept;
    void onSetupCamera(probe::SampleStamp stamp, const LevelRendererPlayer& player, float argument) noexcept;
    void onSetupFog(float intensity, float clarity) noexcept;
    void onWillChangeDimension() noexcept;
    void onAreaChanged(BlockSource& source, const BlockPos& min, const BlockPos& max) noexcept;

private:
    enum class Trigger { None, Hotkey, File, Automatic };
    template <class Fn>
    void observe(Fn&& fn) noexcept {
        std::shared_lock lock(callbackMutex_, std::try_to_lock);
        if (!lock || !enabled_) {
            return;
        }
        try {
            fn();
        } catch (...) {
            probe_->recordDrop();
        }
    }

    void refreshEnvironment(std::string_view name, ModEvent event);
    void pollCapture(std::uint64_t frame, const LevelRenderer& renderer, const std::optional<probe::Float3>& camera);
    void sampleNearby(const LevelRenderer& renderer, const probe::Float3& camera, std::int64_t epoch);
    void sampleArea(BlockSource& source, const BlockPos& min, const BlockPos& max, std::int64_t epoch);

    // LeviLamina owns lifecycle calls. Keep worker joins and registrar destruction out of DLL detach.
    probe::FrameProbe* probe_{};
    probe::D3d12TopologyProbe* d3d12Probe_{};
    HookRegistrations* hooks_{};
    Config config_;
    std::filesystem::path captureDir_;
    std::filesystem::path triggerFile_;
    std::array<Registry::CallbackId, 4> subscriptions_{};
    std::mutex environmentMutex_;
    probe::ModEnvironmentSnapshot environment_;
    std::shared_mutex callbackMutex_;
    bool enabled_{};
    std::atomic<std::uint64_t> frameSeq_{};
    std::atomic<std::uint64_t> nextSampleFrame_{};
    std::atomic_flag sampling_ = ATOMIC_FLAG_INIT;
    std::atomic<std::uint64_t> revision_{};

    std::mutex triggerMutex_;
    Trigger armed_{Trigger::None};
    std::uint64_t armedAt_{};
    bool keyDown_{};
    bool hotkeyPending_{};
    bool autoCaptured_{};
    bool liveSampled_{};
};

LL_TYPE_INSTANCE_HOOK(RenderLevelHook, ll::memory::HookPriority::High, LevelRenderer,
                      &LevelRenderer::renderLevel, void, ScreenContext& screen, const FrameRenderObject& frame) {
    HorizonMod::instance().onRenderLevel(*this, frame);
    origin(screen, frame);
}

LL_TYPE_INSTANCE_HOOK(SetupCameraHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::setupCamera, void, mce::Camera& camera, float argument) {
    auto& mod = HorizonMod::instance();
    const auto stamp = mod.setupCameraStamp();
    origin(camera, argument);
    if (stamp) {
        mod.onSetupCamera(*stamp, *this, argument);
    }
}

LL_TYPE_INSTANCE_HOOK(SetupFogHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::$setupFog, void, ScreenContext& screen, float skyIntensityOverride) {
    HorizonMod::instance().onSetupFog(skyIntensityOverride, mUnderwaterVisionClarity);
    origin(screen, skyIntensityOverride);
}

LL_TYPE_INSTANCE_HOOK(DimensionHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::$onWillChangeDimension, void, Player& player) {
    HorizonMod::instance().onWillChangeDimension();
    origin(player);
}

LL_TYPE_INSTANCE_HOOK(AreaChangedHook, ll::memory::HookPriority::Normal, RenderChunkCoordinator,
                      &RenderChunkCoordinator::$onAreaChanged, void,
                      BlockSource& source, const BlockPos& min, const BlockPos& max) {
    origin(source, min, max);
    HorizonMod::instance().onAreaChanged(source, min, max);
}

using CameraHooks = ll::memory::HookRegistrar<RenderLevelHook, SetupCameraHook, SetupFogHook, DimensionHook>;
using ChunkHook = ll::memory::HookRegistrar<AreaChangedHook>;

struct HookRegistrations {
    explicit HookRegistrations(bool sampleChunks) {
        if (sampleChunks) {
            chunk.emplace();
        }
    }

    CameraHooks camera;
    std::optional<ChunkHook> chunk;
};

bool HorizonMod::load() noexcept {
    const auto mod = ll::mod::NativeMod::current();
    if (!mod) {
        return false;
    }
    try {
        config_ = loadConfig(mod->getConfigDir() / "config.json");
        const auto dataDir = std::filesystem::absolute(mod->getDataDir());
        captureDir_ = dataDir / "captures";
        triggerFile_ = dataDir / "trigger_capture";
        if (probe_ == nullptr) {
            probe_ = new probe::FrameProbe;
        }
        if (config_.enableD3d12TopologyProbe) {
            d3d12Probe_ = new probe::D3d12TopologyProbe;
            d3d12Probe_->start({
                .hook = [](void* target, void* detour, void** origin, bool suspendThreads) {
                    return ll::memory::hook(target, detour, origin, ll::memory::HookPriority::Normal, suspendThreads);
                },
                .unhook = [](void* target, void* detour, bool suspendThreads) {
                    return ll::memory::unhook(target, detour, suspendThreads);
                },
            }, [mod](std::string_view message) { mod->getLogger().error("M0 GPU capture: {}", message); });
        }
        return true;
    } catch (const std::exception& error) {
        if (d3d12Probe_ && d3d12Probe_->stop()) delete std::exchange(d3d12Probe_, nullptr);
        mod->getLogger().error("M0 configuration failed: {}", error.what());
        return false;
    }
}

bool HorizonMod::enable() noexcept {
    const auto mod = ll::mod::NativeMod::current();
    if (!mod || probe_ == nullptr) {
        return false;
    }
    auto& logger = mod->getLogger();
    try {
        std::filesystem::create_directories(captureDir_);
        frameSeq_ = 0;
        nextSampleFrame_ = 0;
        armed_ = Trigger::None;
        keyDown_ = hotkeyPending_ = autoCaptured_ = false;
        static_cast<void>(probe_->advanceWorldEpoch());

        for (const auto name : {"arke", "Lamium", "YsmBedrock"}) {
            refreshEnvironment(name, ModEvent::All);
        }
        auto& registry = Registry::getInstance();
        const auto listener = [this](ModEvent event) {
            return [this, event](std::string_view name) {
                if (isTrackedMod(name)) {
                    try {
                        refreshEnvironment(name, event);
                    } catch (...) {
                        probe_->recordDrop();
                    }
                }
            };
        };
        subscriptions_[0] = registry.executeOnModEnable(listener(ModEvent::Enable), mod);
        subscriptions_[1] = registry.executeOnModDisable(listener(ModEvent::Disable), mod);
        subscriptions_[2] = registry.executeOnModLoad(listener(ModEvent::Load), mod);
        subscriptions_[3] = registry.executeOnModUnload(listener(ModEvent::Unload), mod);

        const auto sampleLimit = config_.enableSubChunkProbe ? config_.maxSampledSubChunksPerCapture : 0;
        probe_->start(triggerFile_, sampleLimit, [&logger](std::string_view message) {
            logger.error("M0 capture: {}", message);
        });
        {
            std::unique_lock lock(callbackMutex_);
            hooks_ = new HookRegistrations(sampleLimit != 0);
            enabled_ = true;
        }

        std::lock_guard lock(environmentMutex_);
        logger.info("HorizonBedrock M0 | LeviLamina 26.60.9 client | Arke installed={} enabled={} DLL={} version={} | "
                    "hotkey={} | topologyProbe={} | captures={} | trigger={}",
                    environment_.arkeInstalled, environment_.arkeEnabled, environment_.arkeDllLoaded,
                    environment_.arkeVersion, config_.hotkeyVk == VK_F8 ? "F8" : std::to_string(config_.hotkeyVk),
                    d3d12Probe_ != nullptr, utf8Path(captureDir_), utf8Path(triggerFile_));
        if (d3d12Probe_) {
            logger.info("HorizonBedrock M0 GPU probe enable diag: {}", d3d12Probe_->diagnostics());
        }
        return true;
    } catch (const std::exception& error) {
        disable();
        logger.error("M0 enable failed: {}", error.what());
        return false;
    }
}

bool HorizonMod::disable() noexcept {
    {
        std::unique_lock lock(callbackMutex_);
        enabled_ = false;
        delete std::exchange(hooks_, nullptr);
    }
    auto& registry = Registry::getInstance();
    for (auto& id : subscriptions_) {
        if (id != 0) {
            registry.eraseOnModCallback(id);
            id = 0;
        }
    }
    if (probe_ != nullptr) {
        probe_->stop();
    }
    return true;
}

bool HorizonMod::unload() noexcept {
    disable();
    if (d3d12Probe_) {
        if (!d3d12Probe_->stop()) return false;
        delete std::exchange(d3d12Probe_, nullptr);
    }
    delete std::exchange(probe_, nullptr);
    return true;
}

void HorizonMod::refreshEnvironment(std::string_view name, ModEvent event) {
    std::lock_guard lock(environmentMutex_);
    updateEnvironment(environment_, name, event);
    probe_->setEnvironment(environment_);
}

std::optional<probe::SampleStamp> HorizonMod::setupCameraStamp() noexcept {
    std::shared_lock lock(callbackMutex_, std::try_to_lock);
    if (!lock || !enabled_) {
        return std::nullopt;
    }
    return probe::stamp(probe_->worldEpoch());
}

void HorizonMod::onRenderLevel(const LevelRenderer& renderer, const FrameRenderObject& frame) noexcept {
    observe([&] {
        probe::CameraFrameSample sample;
        sample.stamp = probe::stamp(probe_->worldEpoch());
        const auto frameSeq = ++frameSeq_;
        sample.frameSeq = frameSeq;
        probe_->recordEvent({.stamp = sample.stamp, .event = probe::HookEvent::RenderLevel, .frameSeq = frameSeq});
        sample.clearBufferColor = copyColor(*renderer.mClearBufferColor);
        if (const auto& player = renderer.mLevelRendererPlayer) {
            sample.camera = copyCamera(*player);
        }
        const auto& views = *frame.mViews;
        sample.views.reserve(views.size());
        for (const auto& view : views) {
            auto copy = copyView(view);
            if (!sample.mainViewIndex && !copy.isShadowPass) {
                sample.mainViewIndex = sample.views.size();
            }
            sample.views.push_back(copy);
        }
        const auto camera = sample.mainViewIndex
            ? std::optional(sample.views[*sample.mainViewIndex].cameraPos) : std::nullopt;
        probe_->recordFrame(std::move(sample));
        pollCapture(frameSeq, renderer, camera);
    });
}

void HorizonMod::onSetupCamera(probe::SampleStamp stamp, const LevelRendererPlayer& player, float argument) noexcept {
    observe([&] {
        probe_->recordEvent({.stamp = stamp, .event = probe::HookEvent::SetupCamera,
                            .camera = copyCamera(player), .cameraSetupArgument = argument});
    });
}

void HorizonMod::onSetupFog(float intensity, float clarity) noexcept {
    observe([&] {
        probe_->recordEvent({.stamp = probe::stamp(probe_->worldEpoch()), .event = probe::HookEvent::SetupFog,
                            .skyIntensityOverride = intensity, .underwaterVisionClarity = clarity});
    });
}

void HorizonMod::onWillChangeDimension() noexcept {
    observe([&] {
        const auto epoch = probe_->advanceWorldEpoch();
        nextSampleFrame_ = 0;
        probe_->recordEvent({.stamp = probe::stamp(epoch), .event = probe::HookEvent::WillChangeDimension});
    });
}

void HorizonMod::pollCapture(std::uint64_t frame, const LevelRenderer& renderer,
                             const std::optional<probe::Float3>& camera) {
    std::unique_lock lock(triggerMutex_, std::try_to_lock);
    if (!lock) {
        return;
    }
    const bool down = (GetAsyncKeyState(config_.hotkeyVk) & 0x8000) != 0;
    if (down && !keyDown_) {
        DWORD foregroundProcess{};
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        hotkeyPending_ = hotkeyPending_ || foregroundProcess == GetCurrentProcessId();
    }
    keyDown_ = down;

    if (armed_ == Trigger::None) {
        if (probe_->fileTriggerPending()) {
            armed_ = Trigger::File;
        } else if (hotkeyPending_) {
            armed_ = Trigger::Hotkey;
            hotkeyPending_ = false;
        } else if (!autoCaptured_ && config_.autoCaptureOnceAfterFrames != 0 &&
                   frame >= config_.autoCaptureOnceAfterFrames) {
            armed_ = Trigger::Automatic;
        } else {
            return;
        }
        armedAt_ = frame;
        liveSampled_ = false;
        if (config_.enableSubChunkProbe && config_.maxSampledSubChunksPerCapture != 0) {
            nextSampleFrame_ = 0;
            return; // Give a subsequent area-change callback a chance to add terrain.
        }
    }
    if (frame < armedAt_) {
        return;
    }
    if (d3d12Probe_ && !d3d12Probe_->readyForCapture()) return;
    if (!liveSampled_ && camera && config_.enableSubChunkProbe && config_.maxSampledSubChunksPerCapture != 0) {
        if (sampling_.test_and_set()) return;
        struct ReleaseSampling {
            std::atomic_flag& flag;
            ~ReleaseSampling() { flag.clear(); }
        } release{sampling_};
        liveSampled_ = true;
        sampleNearby(renderer, *camera, probe_->worldEpoch());
    }

    const auto reason = armed_ == Trigger::File ? "trigger_file" :
                        armed_ == Trigger::Hotkey ? "hotkey" : "auto_after_frames";
    const auto captureId = probe_->requestCapture(reason, captureDir_, config_.enablePixTrigger);
    if (captureId.empty()) {
        return;
    }
    if (d3d12Probe_) {
        ll::mod::NativeMod::current()->getLogger().info("HorizonBedrock M0 GPU probe capture diag: {}", d3d12Probe_->diagnostics());
        if (!d3d12Probe_->requestCapture(captureId, captureDir_)) {
            ll::mod::NativeMod::current()->getLogger().error("M0 GPU capture request rejected: {}", captureId);
        }
    }
    if (armed_ == Trigger::File) {
        probe_->acknowledgeFileTrigger();
    }
    if (armed_ == Trigger::Automatic) {
        autoCaptured_ = true;
    }
    armed_ = Trigger::None;
}

void HorizonMod::onAreaChanged(BlockSource& source, const BlockPos& min, const BlockPos& max) noexcept {
    observe([&] {
        const auto frame = frameSeq_.load();
        if (frame < nextSampleFrame_.load() || sampling_.test_and_set()) {
            return;
        }
        struct ReleaseSampling {
            std::atomic_flag& flag;
            ~ReleaseSampling() { flag.clear(); }
        } release{sampling_};
        auto next = nextSampleFrame_.load();
        if (frame >= next && nextSampleFrame_.compare_exchange_strong(next, frame + 60)) {
            sampleArea(source, min, max, probe_->worldEpoch());
        }
    });
}

void HorizonMod::sampleNearby(const LevelRenderer& renderer, const probe::Float3& camera, std::int64_t epoch) {
    if (!std::ranges::all_of(camera, [](float coord) { return std::isfinite(coord) && std::abs(coord) < 1.0e9F; })) {
        return;
    }
    const auto* player = renderer.mClientInstance.getLocalPlayer();
    if (!player) return;
    auto& level = renderer.mLevel;
    const auto dimensionId = player->getDimensionId();
    const auto dimension = level.getDimension(dimensionId).lock();
    if (!dimension) return;
    auto& region = dimension->getBlockSourceFromMainChunkSource();
    const auto sectionOf = [](float coord) { return static_cast<int>(std::floor(coord / 16.0F)); };
    const auto x = sectionOf(camera[0]);
    const auto y = sectionOf(camera[1]);
    const auto z = sectionOf(camera[2]);

    struct Candidate {
        LevelChunk* chunk;
        int section;
        int distanceFromCamera;
        int radius;
    };
    std::vector<std::shared_ptr<LevelChunk>> loaded;
    loaded.reserve(49);
    std::array<std::vector<Candidate>, 3> candidates; // extra layer, camera vicinity, negative Y
    const auto populated = [](const SubChunk& section) {
        return section.mIsInitialized && section.mBlocksReadPtr[0] != nullptr &&
            section.mSubChunkState != SubChunk::SubChunkState::NeedsRequest && !section.isPlaceHolderSubChunk();
    };
    const auto scan = [&](int dx, int dz, int radius) {
        const ChunkPos position{x + dx, z + dz};
        const auto* visible = region.getChunk(position);
        if (!visible) return;
        auto chunk = region.mChunkSource.getAvailableChunk(position);
        if (chunk.get() != visible) return;
        auto* ptr = chunk.get();
        loaded.push_back(std::move(chunk)); // Hold the observed chunk through selection and snapshotting.
        for (auto& section : *ptr->mSubChunks) {
            std::lock_guard lock(*section.mWriteLock);
            if (!populated(section)) continue;
            const int sectionY = section.mAbsoluteIndex;
            const auto group = section.mBlocksReadPtr[1] != nullptr ? 0 : sectionY < 0 ? 2 : 1;
            candidates[group].push_back({ptr, sectionY, std::abs(sectionY - y), radius});
        }
    };
    scan(0, 0, 0);
    for (int radius = 1; radius <= 3; ++radius) {
        for (int dx = -radius; dx < radius; ++dx) scan(dx, -radius, radius);
        for (int dz = -radius; dz < radius; ++dz) scan(radius, dz, radius);
        for (int dx = radius; dx > -radius; --dx) scan(dx, radius, radius);
        for (int dz = radius; dz > -radius; --dz) scan(-radius, dz, radius);
    }

    for (auto& group : candidates) {
        std::stable_sort(group.begin(), group.end(), [](const Candidate& a, const Candidate& b) {
            return std::tie(a.distanceFromCamera, a.radius) < std::tie(b.distanceFromCamera, b.radius);
        });
    }
    const std::int32_t dimensionValue = dimensionId;
    const auto limit = config_.maxSampledSubChunksPerCapture;
    std::size_t copied{};
    const auto rows = std::max({candidates[0].size(), candidates[1].size(), candidates[2].size()});
    for (std::size_t row = 0; row < rows && copied < limit; ++row) {
        for (const auto& group : candidates) {
            if (epoch != probe_->worldEpoch() || copied == limit) return;
            if (row >= group.size()) continue;
            const auto& candidate = group[row];
            auto* section = candidate.chunk->getSubChunk(static_cast<short>(candidate.section));
            if (!section) continue;
            std::lock_guard lock(*section->mWriteLock);
            if (section->mAbsoluteIndex != candidate.section || !populated(*section)) continue;
            auto sample = std::make_unique<probe::SampledSubChunk>();
            captureSubChunkSnapshot(*candidate.chunk, *section, dimensionValue, epoch, ++revision_, sample->snapshot, sample->stats);
            probe_->recordSubChunk(std::move(sample));
            ++copied;
        }
    }
}

void HorizonMod::sampleArea(BlockSource& source, const BlockPos& min, const BlockPos& max, std::int64_t epoch) {
    const int minHeight = source.getMinHeight();
    const int maxHeight = source.getMaxHeight();
    if (maxHeight <= minHeight) {
        return;
    }
    const int firstSection = std::max(-128, minHeight >> 4);
    const int lastSection = std::min(127, (maxHeight - 1) >> 4);
    if (firstSection > lastSection) {
        return;
    }

    const ChunkPos first(min);
    const ChunkPos last(max);
    // Each callback searches a limited part of the notified rectangle.
    std::array<LevelChunk*, 4> chunks{};
    std::size_t candidates{};
    std::size_t loaded{};
    for (int z = first.z; z <= last.z && candidates < chunks.size(); ++z) {
        for (int x = first.x; x <= last.x && candidates < chunks.size(); ++x) {
            ++candidates;
            if (auto* chunk = source.getChunk(ChunkPos{x, z}); chunk && !chunk->mSubChunks->empty()) {
                chunks[loaded++] = chunk;
            }
        }
    }
    if (loaded == 0) {
        return;
    }

    const std::int32_t dimension = source.getDimensionId();
    const auto limit = config_.maxSampledSubChunksPerCapture;
    std::size_t copied{};
    auto sampleSection = [&](int section, std::size_t quota) {
        for (std::size_t i = 0; i < loaded && copied < quota && epoch == probe_->worldEpoch(); ++i) {
            auto& chunk = *chunks[i];
            const auto sectionOffset = static_cast<std::size_t>(section - firstSection);
            if (sectionOffset >= chunk.mSubChunks->size()) {
                continue;
            }
            auto* subChunk = chunk.getSubChunk(static_cast<short>(section));
            if (subChunk == nullptr) {
                continue;
            }
            std::lock_guard lock(*subChunk->mWriteLock);
            if (subChunk->mAbsoluteIndex != section) continue;
            auto sample = std::make_unique<probe::SampledSubChunk>();
            captureSubChunkSnapshot(chunk, *subChunk, dimension, epoch, ++revision_, sample->snapshot, sample->stats);
            probe_->recordSubChunk(std::move(sample));
            ++copied;
        }
    };

    // Reserve some room for the affected above-zero terrain when both ranges exist.
    const auto negativeLimit = lastSection < 0 ? limit : (limit + 1) / 2;
    for (int section = firstSection; section <= std::min(-1, lastSection) && copied < negativeLimit; ++section) {
        sampleSection(section, negativeLimit);
    }
    if (lastSection >= 0) {
        const int firstNonNegative = std::max(0, firstSection);
        const int affected = std::clamp(min.y >> 4, firstNonNegative, lastSection);
        for (int section = affected; section <= lastSection && copied < limit; ++section) {
            sampleSection(section, limit);
        }
        for (int section = affected - 1; section >= firstNonNegative && copied < limit; --section) {
            sampleSection(section, limit);
        }
    }
}

} // namespace
} // namespace horizon::mc::v26_60_9

using horizon::mc::v26_60_9::HorizonMod;

LL_REGISTER_MOD(HorizonMod, HorizonMod::instance())
