#include "rd_bridge/probe/hook_activity.hpp"
#include "ll/api/thread/GlobalThreadPauser.h"
#include <Windows.h>
#include <TlHelp32.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;
#include "mc/world/level/Tick.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/storage/LevelData.h"
#include "settings_menu.hpp"
#include "cache_panel.hpp"
#include "mc/client/options/IOptionRegistry.h"
#include "pre_generation.hpp"
#include "mc/server/ServerLevel.h"
#include "mc/client/gui/GuiData.h"
#include "snapshot_adapter.hpp"
#include "native_model_baker.hpp"
#include "section_read_lock.hpp"
#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_storage/tile_database.hpp"
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#define LL_MEMORY_OPERATORS
#include "ll/api/memory/MemoryOperators.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/mod/ModManagerRegistry.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/deps/core/utility/FilePathManager.h"
#include "mc/network/GameConnectionInfo.h"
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
#include "mc/world/Minecraft.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSeed64.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/ChunkState.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionType.h"
#include "mc/world/level/storage/DBStorage.h"
#include "mc/world/level/storage/LevelStorage.h"

#include <Windows.h>
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat4x4.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <mutex>
#include <numbers>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace horizon::mc::v26_60_9 {
namespace {

namespace probe = rd::probe;

void applyVoxelRadius(rd::live::D3d12RenderBridge& bridge,unsigned radius) {
    auto pass=bridge.v2PassOptions();
    pass.maxRadiusBlocks=radius*16.0F;
    bridge.setV2PassOptions(pass);
    auto settings=bridge.settings();
    settings.lodFar=std::max(settings.lodFar,pass.maxRadiusBlocks*1.5F);
    bridge.updateSettings(settings);
}
using Json = nlohmann::json;
using Registry = ll::mod::ModManagerRegistry;
using ModEvent = Registry::ModCallbackType;

struct Config {
    int hotkeyVk = VK_F8;
    bool enableSubChunkProbe = false; // Continuous sampling is diagnostic only.
    bool enableM0CaptureHotkey = false;
    bool enablePixTrigger = true;
    bool enableD3d12TopologyProbe = false;
    bool enableLodBridge = true;
    bool enableLiveLod = true;
    bool enableSingleplayerPreImport = true;
    bool extendVanillaFog = true;
    unsigned lodRadiusChunks = 128;
    int reloadConfigHotkeyVk = VK_F10;
    int toggleLodHotkeyVk = VK_F9;
    std::string pocMode = "off"; // "off", "occlusion_ring", "sqlite_preview"
    std::string pocWorldDbPath;
    float lodNear = 1.0F;
    float lodFar = 8192.0F;
    float lodFogStart = 280.0F;
    float lodFogEnd = 2400.0F;
    float hdrRadianceScale = rd::live::BridgeSettings{}.hdrRadianceScale;
    std::size_t maxSampledSubChunksPerCapture = probe::kSubChunkCapacity;
    std::uint64_t autoCaptureOnceAfterFrames = 0;
};

bool hasSpecialFog(const LevelRendererPlayer& player) {
    return player.mFogWasUnderwaterLastCheck || player.mFogWasUnderLavaLastCheck ||
        player.mFogWasUnderPowderSnowLastCheck || !(player.mMobEffectFogLevel <= 0.001F);
}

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

void saveRadius(const std::filesystem::path& path, unsigned radius) {
    Json settings = Json::object();
    if (std::filesystem::exists(path)) {
        std::ifstream input(path, std::ios::binary);
        input >> settings;
        if (!settings.is_object()) throw std::invalid_argument("Expected a config object");
    }
    settings["lodRadiusChunks"] = radius;
    auto temporary = path;
    temporary += L".radius.tmp";
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output << settings.dump(2) << '\n';
    output.close();
    if (!output || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        std::filesystem::remove(temporary,ignored);
        throw std::runtime_error("Could not save config.json");
    }
}

Config loadConfig(const std::filesystem::path& path, bool reload = false) {
    Json json = Json::object();
    const bool exists = std::filesystem::exists(path);
    if (reload && !exists) throw std::invalid_argument("config.json missing during reload");
    if (exists) {
        std::ifstream stream(path, std::ios::binary);
        stream >> json;
        if (!json.is_object()) {
            throw std::invalid_argument("config.json must contain a JSON object");
        }
    }
    Config config;
    config.enableM0CaptureHotkey = json.value("enableM0CaptureHotkey", false);
    config.hotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(readUnsigned(json, "hotkeyVk", VK_F8), 1, 254));
    config.enableSubChunkProbe = json.value("enableSubChunkProbe", config.enableSubChunkProbe);
    config.enablePixTrigger = json.value("enablePixTrigger", config.enablePixTrigger);
    config.enableD3d12TopologyProbe = json.value("enableD3d12TopologyProbe", config.enableD3d12TopologyProbe);
    config.enableLodBridge = json.value("enableLodBridge", config.enableLodBridge);
    config.enableLiveLod = json.value("enableLiveLod", config.enableLiveLod);
    config.enableSingleplayerPreImport = json.value("enableSingleplayerPreImport", config.enableSingleplayerPreImport);
    config.extendVanillaFog = json.value("extendVanillaFog", config.extendVanillaFog);
    config.lodRadiusChunks = static_cast<unsigned>(std::clamp<std::uint64_t>(
        readUnsigned(json, "lodRadiusChunks", config.lodRadiusChunks), 16, 4096));
    config.reloadConfigHotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(readUnsigned(json, "reloadConfigHotkeyVk", VK_F10), 1, 254));
    config.toggleLodHotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(
        readUnsigned(json, "toggleLodHotkeyVk", VK_F9), 1, 254));
    config.pocMode = json.value("pocMode", config.pocMode);
    if (config.pocMode != "off" && config.pocMode != "occlusion_ring" && config.pocMode != "sqlite_preview")
        throw std::invalid_argument("Unknown pocMode in config.json");
    config.pocWorldDbPath = json.value("pocWorldDbPath", config.pocWorldDbPath);
    config.lodNear = std::clamp(json.value("lodNear", config.lodNear), 0.1F, 128.0F);
    config.lodFar = std::clamp(json.value("lodFar", config.lodFar), 256.0F, 65536.0F);
    config.lodFogStart = std::max(0.0F, json.value("lodFogStart", config.lodFogStart));
    config.lodFogEnd = std::max(config.lodFogStart + 64.0F, json.value("lodFogEnd", config.lodFogEnd));
    config.hdrRadianceScale = std::clamp(json.value("hdrRadianceScale", config.hdrRadianceScale), 0.005F, 4.0F);
    config.maxSampledSubChunksPerCapture = static_cast<std::size_t>(std::min<std::uint64_t>(
        readUnsigned(json, "maxSampledSubChunksPerCapture", probe::kSubChunkCapacity), probe::kSubChunkCapacity));
    config.autoCaptureOnceAfterFrames = readUnsigned(json, "autoCaptureOnceAfterFrames", 0);

    const auto original = json;
    json["enableM0CaptureHotkey"] = config.enableM0CaptureHotkey;
    json["hotkeyVk"] = config.hotkeyVk;
    json["enableSubChunkProbe"] = config.enableSubChunkProbe;
    json["enablePixTrigger"] = config.enablePixTrigger;
    json["enableD3d12TopologyProbe"] = config.enableD3d12TopologyProbe;
    json["enableLodBridge"] = config.enableLodBridge;
    json["enableLiveLod"] = config.enableLiveLod;
    json["enableSingleplayerPreImport"] = config.enableSingleplayerPreImport;
    json["extendVanillaFog"] = config.extendVanillaFog;
    json["lodRadiusChunks"] = config.lodRadiusChunks;
    json["reloadConfigHotkeyVk"] = config.reloadConfigHotkeyVk;
    json["toggleLodHotkeyVk"] = config.toggleLodHotkeyVk;
    json["pocMode"] = config.pocMode;
    json["pocWorldDbPath"] = config.pocWorldDbPath;
    json["lodNear"] = config.lodNear;
    json["lodFar"] = config.lodFar;
    json["lodFogStart"] = config.lodFogStart;
    json["lodFogEnd"] = config.lodFogEnd;
    json["hdrRadianceScale"] = config.hdrRadianceScale;
    json["maxSampledSubChunksPerCapture"] = config.maxSampledSubChunksPerCapture;
    json["autoCaptureOnceAfterFrames"] = config.autoCaptureOnceAfterFrames;
    if (!reload && (!exists || json != original)) {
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

struct ScannedChunk {
    const LevelChunk* instance{};
    std::bitset<256> copied;
    std::array<std::uint8_t, 256> version{};
};

struct LiveScan {
    std::chrono::steady_clock::time_point warmUntil{};
    std::size_t visibilityCursor{};
    std::int64_t epoch{};
    lod_engine::ChunkCoord center{};
    int radius{};
    std::vector<lod_engine::ChunkCoord> spiral;
    std::size_t cursor{}, section{};
    std::unordered_map<lod_engine::ChunkCoord, ScannedChunk, lod_engine::ChunkCoordHash> sampled;
    lod_engine::LoadedChunks loaded, lastPublished;
};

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
    void restoreFog(LevelRendererPlayer& player) noexcept;
    float terrainFogExtension(const LevelRendererPlayer& player, const FrameRenderObject& frame) noexcept;
    void onSetupFog(LevelRendererPlayer& player, float intensity) noexcept;
    void onWillChangeDimension() noexcept;
    void onAreaChanged(BlockSource& source, const BlockPos& min, const BlockPos& max) noexcept;
    void onSubChunkLoaded(ClientLevel& level, ChunkSource& source, LevelChunk& chunk, short y) noexcept;
    void onLeaveGame(ClientLevel& level) noexcept;
    void onServerTick(Level& level, std::chrono::steady_clock::duration hostWork) noexcept {
        observe([&] {
            if (!engine_) return;
            const auto epoch = liveEpoch_.load();
            {
                std::lock_guard target(targetMutex_);
                if (!acceptingGeneration_) { generation_.retire(&level); return; }
                if (epoch && generationEpoch_ == epoch && !generationServer_ && !generationSavePath_.empty() &&
                    level.hasLevelStorage() && level.getLevelStorage().getFullPath().value == generationSavePath_)
                    generationServer_ = &level;
            }
            generation_.tick(level,epoch,*engine_,revision_,hostWork);
        });
    }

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
    void startPocLoaderIfNeeded(std::int64_t epoch, std::int32_t dimId, const probe::Float3& camera, float renderDistance);
    void stopPocLoader() noexcept;
    void closeLiveWorld() noexcept;
    void updateLiveWorld(const LevelRenderer& renderer, const probe::ViewSample& view, rd::live::CameraState& camera);
    void scanLiveChunks(BlockSource& source, const lod_engine::Camera& camera);
    bool submitSection(const LevelChunk& chunk, const SubChunk& section, std::int64_t epoch, std::int32_t dim, const LightNeighbors& neighbors, bool& contended);
    void submitChangedSection(LevelChunk& chunk, short y, std::int64_t epoch, std::int32_t dim, const LightNeighbors& neighbors);
    void deferSection(std::int64_t epoch, const ChunkPos& pos, short y);
    void retryChangedSections(BlockSource& source, const lod_engine::Camera& camera);

    // LeviLamina owns lifecycle calls. Keep worker joins and registrar destruction out of DLL detach.
    probe::FrameProbe* probe_{};
    probe::D3d12TopologyProbe* d3d12Probe_{};
    rd::live::D3d12RenderBridge* renderBridge_{};
    lod_engine::LodEngine* engine_{};
    HookRegistrations* hooks_{};
    Config config_;
    std::filesystem::path configPath_;
    std::atomic_bool reloadRequested_{}, liveEnabled_{}, extendFog_{};
    std::atomic_uint radiusChunks_{128};
    unsigned openedRadius_{};
    bool reloadDown_{};
    std::atomic<std::int64_t> refreshScanEpoch_{};
    std::atomic<std::int64_t> missedEditEpoch_{};
    PreGeneration generation_;
    std::mutex targetMutex_;
    Level* generationServer_{};
    bool acceptingGeneration_{true}; // protected by targetMutex_
    std::string generationSavePath_;
    ChunkPos generationCenter_{0,0};
    unsigned generationSide_{};
    std::int64_t generationEpoch_{};
    int generationDimension_{};
    std::chrono::steady_clock::time_point nextGenerationHud_{};
    ui::GenerationState lastGenerationState_{};
    std::chrono::steady_clock::time_point nextReload_{};
    void applyLiveConfig(const Config& config) {
        if (renderBridge_) renderBridge_->updateSettings({config.lodNear, config.lodFar,
            config.lodFogStart, config.lodFogEnd, config.hdrRadianceScale});
        radiusChunks_ = config.lodRadiusChunks;
        extendFog_ = config.extendVanillaFog;
        liveEnabled_ = config.enableLiveLod;
    }
    std::filesystem::path captureDir_;
    std::filesystem::path triggerFile_;
    std::filesystem::path worldsDir_;
    std::array<Registry::CallbackId, 4> subscriptions_{};
    std::mutex environmentMutex_;
    probe::ModEnvironmentSnapshot environment_;
    std::shared_mutex callbackMutex_;
    bool enabled_{};
    std::chrono::steady_clock::time_point nextEngineRetry_{};
    std::int64_t deferredOpenEpoch_{};
    std::int32_t deferredOpenDimension_{};
    std::chrono::steady_clock::time_point retryOpenAt_{};
    std::atomic<std::uint64_t> frameSeq_{};
    std::atomic<std::uint64_t> nextSampleFrame_{};
    std::atomic_flag sampling_ = ATOMIC_FLAG_INIT;
    std::atomic<std::uint64_t> revision_{};
    std::atomic<const ClientLevel*> liveLevel_{};
    std::atomic<std::weak_ptr<Bedrock::EnableNonOwnerReferences::ControlBlock>> leavingWorld_;
    std::atomic<std::int64_t> liveEpoch_{};
    std::atomic<std::int32_t> liveDimension_{};
    bool liveTransparentLeaves_{true};
    std::atomic_bool showLive_{true};
    bool toggleDown_{};
    std::chrono::steady_clock::time_point nextToggle_{};
    LiveScan scan_;
    struct DeferredSection {
        std::int64_t epoch;
        ChunkPos chunk;
        short y;
        unsigned attempts;
        std::uint64_t readyFrame;
    };
    std::mutex retryMutex_;
    std::deque<DeferredSection> retrySections_;
    std::jthread statusThread_;
    struct FogEdit {
        LevelRendererPlayer* player;
        float start, end, editedStart, editedEnd;
        glm::vec2 control, editedControl;
    };
    std::optional<FogEdit> fogEdit_;
    std::mutex pocMutex_;
    std::int64_t pocStartedEpoch_{};
    std::jthread pocThread_;
    std::vector<std::jthread> retiredPocThreads_;

    std::mutex triggerMutex_;
    Trigger armed_{Trigger::None};
    std::uint64_t armedAt_{};
    bool keyDown_{};
    bool hotkeyPending_{};
    bool autoCaptured_{};
    bool liveSampled_{};
    std::string pendingGpuCapture_;
    std::atomic_bool captureDiagnostics_{};
};

LL_TYPE_INSTANCE_HOOK(RenderLevelHook, ll::memory::HookPriority::High, LevelRenderer,
                      &LevelRenderer::renderLevel, void, ScreenContext& screen, const FrameRenderObject& frame) {
    probe::HookActivity activity;
    HorizonMod::instance().onRenderLevel(*this, frame);
    // The prepared terrain pass reads the resolved biome fog, after setupFog has run.
    // Only its distance is borrowed for this call, including on an exceptional return.
    struct FogScope {
        FogDistanceSetting* setting{};
        float start{}, end{}, offset{};
        ~FogScope() {
            if (!setting) return;
            if (setting->mStart == start + offset) setting->mStart = start;
            if (setting->mEnd == end + offset) setting->mEnd = end;
        }
    } fog;
    if (auto& player = mLevelRendererPlayer) {
        const auto offset = HorizonMod::instance().terrainFogExtension(*player, frame);
        if (offset > 0) {
            auto& setting = *player->mCurrentDistanceFog;
            fog.setting = &setting;
            fog.start = setting.mStart;
            fog.end = setting.mEnd;
            fog.offset = offset;
            setting.mStart += offset;
            setting.mEnd += offset;
        }
    }
    origin(screen, frame);
}

LL_TYPE_INSTANCE_HOOK(SetupCameraHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::setupCamera, void, mce::Camera& camera, float argument) {
    probe::HookActivity activity;
    auto& mod = HorizonMod::instance();
    const auto stamp = mod.setupCameraStamp();
    origin(camera, argument);
    if (stamp) {
        mod.onSetupCamera(*stamp, *this, argument);
    }
}

LL_TYPE_INSTANCE_HOOK(SetupFogHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::$setupFog, void, ScreenContext& screen, float skyIntensityOverride) {
    probe::HookActivity activity;
    auto& mod = HorizonMod::instance();
    mod.restoreFog(*this);
    origin(screen, skyIntensityOverride);
    mod.onSetupFog(*this, skyIntensityOverride);
}

LL_TYPE_INSTANCE_HOOK(DimensionHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::$onWillChangeDimension, void, Player& player) {
    probe::HookActivity activity;
    HorizonMod::instance().onWillChangeDimension();
    origin(player);
}

LL_TYPE_INSTANCE_HOOK(AreaChangedHook, ll::memory::HookPriority::Normal, RenderChunkCoordinator,
                      &RenderChunkCoordinator::$onAreaChanged, void,
                      BlockSource& source, const BlockPos& min, const BlockPos& max) {
    probe::HookActivity activity;
    origin(source, min, max);
    HorizonMod::instance().onAreaChanged(source, min, max);
}

LL_TYPE_INSTANCE_HOOK(SubChunkLoadedHook, ll::memory::HookPriority::Normal, ClientLevel,
                      &ClientLevel::$onSubChunkLoaded, void,
                      ChunkSource& source, LevelChunk& chunk, short y, bool visibilityChanged) {
    probe::HookActivity activity;
    origin(source, chunk, y, visibilityChanged);
    HorizonMod::instance().onSubChunkLoaded(*this, source, chunk, y);
}

LL_TYPE_INSTANCE_HOOK(LeaveGameHook, ll::memory::HookPriority::Normal, ClientLevel,
                      &ClientLevel::$startLeaveGame, void) {
    probe::HookActivity activity;
    HorizonMod::instance().onLeaveGame(*this);
    origin();
}

LL_TYPE_INSTANCE_HOOK(ServerTickHook, ll::memory::HookPriority::Normal, ServerLevel,
                      &ServerLevel::$_subTick, void) {
    probe::HookActivity activity;
    const auto start = std::chrono::steady_clock::now();
    origin();
    HorizonMod::instance().onServerTick(*this,std::chrono::steady_clock::now()-start);
}

// LeviLamina pauses the host while patching. A blocked Present or render callback
// must finish forwarding before any of its trampolines are retired.
bool noThreadInModule() noexcept {
    // Check the entry/return instructions immediately outside the RAII counter,
    // too. The caller holds the loader's process-wide thread pause.
    const auto base = reinterpret_cast<std::uintptr_t>(&__ImageBase);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + __ImageBase.e_lfanew);
    const auto end = base + nt->OptionalHeader.SizeOfImage;
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    THREADENTRY32 entry{sizeof(THREADENTRY32)};
    bool idle = Thread32First(snapshot,&entry) != FALSE;
    while (idle) {
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId()) {
            const auto thread = OpenThread(THREAD_GET_CONTEXT | SYNCHRONIZE,FALSE,entry.th32ThreadID);
            if (!thread) { idle = GetLastError() == ERROR_INVALID_PARAMETER; }
            else {
                CONTEXT registers{};
                registers.ContextFlags = CONTEXT_CONTROL;
                idle = GetThreadContext(thread,&registers) ? (registers.Rip < base || registers.Rip >= end) :
                    WaitForSingleObject(thread,0) == WAIT_OBJECT_0;
                CloseHandle(thread);
            }
        }
        if (!idle || !Thread32Next(snapshot,&entry)) break;
    }
    idle = idle && GetLastError() == ERROR_NO_MORE_FILES;
    CloseHandle(snapshot);
    return idle;
}

bool detachWhenIdle(void* context, void (*detach)(void*)) {
    for (unsigned attempt=0; attempt<180; ++attempt) {
        if (!probe::HookActivity::active.load()) {
            ll::thread::GlobalThreadPauser pause;
            if (!probe::HookActivity::active.load() && noThreadInModule()) {
                detach(context);
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

struct HookRegistrations {
    using Remove = bool (*)(bool);
    std::vector<Remove> installed;
    template<class Hook> void add() {
        if (std::ranges::find(installed,&Hook::unhook) != installed.end()) return;
        if (Hook::hook(true) != 0) throw std::runtime_error("Could not register game hook");
        installed.push_back(&Hook::unhook);
    }
    void install(bool sample, bool live) {
        installed.reserve(8);
        add<RenderLevelHook>(); add<SetupCameraHook>(); add<SetupFogHook>(); add<DimensionHook>();
        if (sample) add<AreaChangedHook>();
        if (live) { add<SubChunkLoadedHook>(); add<LeaveGameHook>(); add<ServerTickHook>(); }
    }
    bool stop() {
        return installed.empty() || (detachWhenIdle(this,[](void* context) {
            auto& callbacks = static_cast<HookRegistrations*>(context)->installed;
            for (auto i=callbacks.size(); i>0; --i)
                if (callbacks[i-1](false)) callbacks.erase(callbacks.begin()+i-1);
        }) && installed.empty());
    }
};

bool HorizonMod::load() noexcept {
    const auto mod = ll::mod::NativeMod::current();
    if (!mod) {
        return false;
    }
    try {
        configPath_ = mod->getConfigDir() / "config.json";
        try {
            config_ = loadConfig(configPath_);
        } catch (const std::exception& e) {
            mod->getLogger().warn("Using default HorizonBedrock settings for this launch: {}", e.what());
            config_ = Config{};
        }
        applyLiveConfig(config_);
        const auto dataDir = std::filesystem::absolute(mod->getDataDir());
        captureDir_ = dataDir / "captures";
        triggerFile_ = dataDir / "trigger_capture";
        worldsDir_ = dataDir / "worlds";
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
                .detachWhenIdle = &detachWhenIdle,
            }, [mod](std::string_view message) { mod->getLogger().error("HorizonBedrock GPU capture: {}", message); });
        }
        if (config_.enableLodBridge) {
            renderBridge_ = new rd::live::D3d12RenderBridge;
            rd::live::BridgeSettings settings{};
            settings.lodNear = config_.lodNear;
            settings.lodFar = config_.lodFar;
            settings.lodFogStart = config_.lodFogStart;
            settings.lodFogEnd = config_.lodFogEnd;
            settings.hdrRadianceScale = config_.hdrRadianceScale;
            renderBridge_->start({
                .hook = [](void* target, void* detour, void** origin, bool suspendThreads) {
                    return ll::memory::hook(target, detour, origin, ll::memory::HookPriority::Low, suspendThreads);
                },
                .unhook = [](void* target, void* detour, bool suspendThreads) {
                    return ll::memory::unhook(target, detour, suspendThreads);
                },
                .detachWhenIdle = &detachWhenIdle,
            }, settings, [mod](std::string_view message) { mod->getLogger().error("LOD bridge: {}", message); });
        }
        return true;
    } catch (const std::exception& error) {
        if (renderBridge_ && renderBridge_->stop()) delete std::exchange(renderBridge_, nullptr);
        if (d3d12Probe_ && d3d12Probe_->stop()) delete std::exchange(d3d12Probe_, nullptr);
        mod->getLogger().error("HorizonBedrock configuration failed: {}", error.what());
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
        pendingGpuCapture_.clear();
        captureDiagnostics_ = false;
        toggleDown_ = false;
        showLive_ = true;
        leavingWorld_.store({});
        scan_ = {};
        retrySections_.clear();
        fogEdit_.reset();
        const auto epoch = probe_->advanceWorldEpoch();
        if (renderBridge_) {
            renderBridge_->setWorldEpoch(epoch);
            renderBridge_->setActive(true);
        }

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

        const auto sampleLimit = config_.maxSampledSubChunksPerCapture;
        probe_->start(triggerFile_, sampleLimit, [&logger](std::string_view message) {
            logger.error("HorizonBedrock capture: {}", message);
        });
        if (renderBridge_ && config_.pocMode == "off") {
            renderBridge_->setV2Enabled(true);
            engine_ = new lod_engine::LodEngine(
                [bridge = renderBridge_](auto epochValue, auto changes) {
                    return bridge->enqueueTileUpdates(epochValue, std::move(changes));
                }, [&logger](std::string_view error) { logger.error("HorizonBedrock: {}", error); },
                [] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); });
        }
        if (engine_ || d3d12Probe_ || renderBridge_) {
            statusThread_ = std::jthread([this, &logger](std::stop_token stop) {
                std::mutex mutex;
                std::condition_variable_any timer;
                std::unique_lock lock(mutex);
                const auto cacheRoot=worldsDir_/"v2";
                horizon::ui::SettingsMenu menu({cacheRoot,
                    [this] { return engine_ ? engine_->currentCache() : std::filesystem::path{}; },
                    [this,cacheRoot](const std::string& source, const std::string& target) {
                        if (!engine_) throw std::runtime_error("LOD engine unavailable");
                        return engine_->manageCache(cacheRoot / target, !source.empty(), [root = cacheRoot, source, target] {
                            if (source.empty()) horizon::lod_storage::deleteCache(root, target);
                            else horizon::lod_storage::copyCache(root, source, target);
                        });
                    }});
                bool shown = true;
                unsigned ticks = 0;
                bool f7Down = false;
                auto nextStatus = std::chrono::steady_clock::now();
                while (!stop.stop_requested()) {
                    timer.wait_for(lock, stop, std::chrono::milliseconds(12), [] { return false; });
                    if (stop.stop_requested()) break;
                    const auto keys = GetAsyncKeyState(VK_F7);
                    const bool down = (keys & 0x8000) != 0;
                    if (engine_ && !f7Down && down) {
                        const auto owner = GetForegroundWindow();
                        DWORD process{};
                        GetWindowThreadProcessId(owner, &process);
                        if (owner && process == GetCurrentProcessId()) menu.show(owner, radiusChunks_.load(),liveEpoch_.load());
                    }
                    f7Down = down;
                    const auto now = std::chrono::steady_clock::now();
                    if (now < nextStatus) continue;
                    nextStatus = now + std::chrono::milliseconds(250);
                    while (auto action = menu.takeAction()) {
                        if (action->command != ui::MenuCommand::Save && action->epoch != liveEpoch_.load()) continue;
                        if (action->command == ui::MenuCommand::Stop) {
                            generation_.cancel();
                            continue;
                        }
                        if (action->command == ui::MenuCommand::Save || action->radius != radiusChunks_.load()) {
                            try {
                                saveRadius(configPath_, action->radius);
                                radiusChunks_.store(action->radius);
                                menu.saveResult(action->radius,true);
                                logger.info("HorizonBedrock menu applied radius={} chunks", action->radius);
                            } catch (const std::exception& e) {
                                menu.saveResult(radiusChunks_.load(),false);
                                logger.error("HorizonBedrock menu save failed: {}", e.what());
                                continue;
                            }
                        }
                        if (action->command == ui::MenuCommand::Generate && engine_) {
                            std::lock_guard target(targetMutex_);
                            if (!acceptingGeneration_) continue;
                            const auto epoch = liveEpoch_.load();
                            if (epoch != action->epoch) continue;
                            if (epoch) {
                                engine_->refreshNearby(epoch,action->radius);
                                refreshScanEpoch_.store(epoch);
                            }
                            generation_.request(generationEpoch_ == epoch ? generationServer_ : nullptr, epoch,
                                generationDimension_,generationCenter_,action->radius,generationSide_);
                        }
                    }
                    menu.setProgress(generation_.progress(),liveEpoch_.load());
                    if (reloadRequested_.exchange(false)) {
                        try {
                            const auto next = loadConfig(configPath_, true);
                            applyLiveConfig(next);
                            menu.syncRadius(next.lodRadiusChunks);
                            logger.info("HorizonBedrock reloaded config: live={} radius={} extendFog={} fog={}/{} hdr={}",
                                next.enableLiveLod, next.lodRadiusChunks, next.extendVanillaFog,
                                next.lodFogStart, next.lodFogEnd, next.hdrRadianceScale);
                        } catch (const std::exception& e) {
                            logger.error("HorizonBedrock config reload failed: {}", e.what());
                        }
                    }
                    if (captureDiagnostics_.exchange(false)) {
                        if (d3d12Probe_) logger.info("HorizonBedrock GPU probe capture diag: {}", d3d12Probe_->diagnostics());
                        if (renderBridge_) {
                            const auto bridge = renderBridge_->diagnostics();
                            logger.info("HorizonBedrock LOD bridge capture diag: pocMode={} | {}", config_.pocMode, bridge);
                            if (engine_) {
                                const auto stats = engine_->stats();
                                logger.info("HorizonBedrock capture diag: storedTiles={} importedLod0={} "
                                    "activeGpuTiles={} loadedChunks={} | {}", stats.storedTiles, stats.importedTiles,
                                    renderBridge_->uploadedV2NodeCount(), stats.loadedChunks, bridge);
                            }
                        }
                    }
                    if (!engine_) continue;
                    const auto current = showLive_.load();
                    if (current != shown) {
                        shown = current;
                        logger.info("HorizonBedrock LOD display {}", shown ? "enabled" : "disabled");
                    }
                    const auto stats = engine_->stats();
                    if (++ticks % 40 == 0 && stats.worldEpoch != 0) {
                        logger.info("HorizonBedrock epoch={} storedTiles={} importedLod0={} queueDepth={} "
                            "droppedSnapshots={} activeGpuTiles={}", stats.worldEpoch, stats.storedTiles,
                            stats.importedTiles, stats.queuedSnapshots, stats.droppedSnapshots,
                            renderBridge_->uploadedV2NodeCount());
                    }
                }
            });
        }
        {
            std::unique_lock lock(callbackMutex_);
            if (!hooks_) hooks_ = new HookRegistrations;
            hooks_->install(sampleLimit != 0 || engine_, engine_ != nullptr);
            enabled_ = true;
        }

        std::lock_guard lock(environmentMutex_);
        logger.info("HorizonBedrock " HORIZON_VERSION " | LeviLamina 26.60.9 client | Arke installed={} enabled={} DLL={} version={} | "
                    "hotkey={} | topologyProbe={} | captures={} | trigger={}",
                    environment_.arkeInstalled, environment_.arkeEnabled, environment_.arkeDllLoaded,
                    environment_.arkeVersion, config_.hotkeyVk == VK_F8 ? "F8" : std::to_string(config_.hotkeyVk),
                    d3d12Probe_ != nullptr, utf8Path(captureDir_), utf8Path(triggerFile_));
        if (d3d12Probe_) {
            logger.info("HorizonBedrock GPU probe enable diag: {}", d3d12Probe_->diagnostics());
        }
        if (renderBridge_) {
            logger.info("HorizonBedrock LOD bridge enable diag: pocMode={} | {}", config_.pocMode, renderBridge_->diagnostics());
        }
        return true;
    } catch (const std::exception& error) {
        disable();
        logger.error("HorizonBedrock enable failed: {}", error.what());
        return false;
    }
}

bool HorizonMod::disable() noexcept {
    {
        std::lock_guard target(targetMutex_);
        acceptingGeneration_ = false;
    }
    for (unsigned tries = 0; ; ++tries) {
        std::unique_lock lock(callbackMutex_);
        const auto server = ll::service::getLevel();
        Level* owner;
        { std::lock_guard target(targetMutex_); owner = server ? &*server : generationServer_; }
        if (generation_.retire(owner)) { generation_.clear(); break; }
        if (tries == 100) {
            std::lock_guard target(targetMutex_);
            acceptingGeneration_ = true;
            return false;
        }
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (statusThread_.joinable()) {
        statusThread_.request_stop();
        statusThread_.join();
    }
    if (renderBridge_) {
        renderBridge_->setActive(false);
    }
    {
        std::unique_lock lock(callbackMutex_);
        enabled_ = false;
    }
    stopPocLoader();
    closeLiveWorld();
    delete std::exchange(engine_, nullptr);
    { std::lock_guard target(targetMutex_); acceptingGeneration_ = true; }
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
    if (!disable()) return false;
    if (renderBridge_) {
        if (!renderBridge_->stop()) return false;
        delete std::exchange(renderBridge_, nullptr);
    }
    if (d3d12Probe_) {
        if (!d3d12Probe_->stop()) return false;
        delete std::exchange(d3d12Probe_, nullptr);
    }
    if (hooks_ && !hooks_->stop()) return false;
    delete std::exchange(hooks_, nullptr);
    delete std::exchange(probe_, nullptr);
    return detachWhenIdle(nullptr, [](void*) {});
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

        const bool reloadDown = (GetAsyncKeyState(config_.reloadConfigHotkeyVk) & 0x8000) != 0;
        const auto now = std::chrono::steady_clock::now();
        if (reloadDown && !reloadDown_ && now >= nextReload_) {
            DWORD process{};
            GetWindowThreadProcessId(GetForegroundWindow(), &process);
            if (process == GetCurrentProcessId()) {
                nextReload_ = now + std::chrono::milliseconds(250);
                reloadRequested_ = true;
            }
        }
        reloadDown_ = reloadDown;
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
        if (renderBridge_ && sample.camera && sample.mainViewIndex) {
            const auto& mainView = sample.views[*sample.mainViewIndex];
            const auto& player = *renderer.mLevelRendererPlayer;
            const auto& rendering = *player.mRenderingParameters;
            rd::live::CameraState cs{};
            cs.view = sample.camera->view;
            cs.proj = sample.camera->proj;
            cs.invProj = copyMatrix(glm::inverse(*rendering.mProjection));
            cs.cameraPosDouble = {
                -static_cast<double>(sample.camera->worldOrigin[0]),
                -static_cast<double>(sample.camera->worldOrigin[1]),
                -static_cast<double>(sample.camera->worldOrigin[2]),
            };
            // Convert Bedrock sRGB fogColor to linear RGB for LodRendererD3D12
            const auto toLin = [](float c) {
                c = std::clamp(c,0.0F,1.0F);
                return c <= 0.04045F ? c / 12.92F : std::pow((c + 0.055F) / 1.055F,2.4F);
            };
            cs.fogColor = {toLin(mainView.fogColor[0]), toLin(mainView.fogColor[1]), toLin(mainView.fogColor[2])};
            cs.skyHorizonColor = {toLin(mainView.skyHorizonColor[0]), toLin(mainView.skyHorizonColor[1]), toLin(mainView.skyHorizonColor[2])};
            cs.renderDistance = mainView.renderDistance;
            cs.inLevel = true;
            cs.worldEpoch = sample.stamp.worldEpoch;
            cs.qpc = sample.stamp.qpc;
            const bool restricted = mainView.cameraUnderLiquid || hasSpecialFog(player);
            if (restricted) renderBridge_->suspendDrawing();
            if (engine_) updateLiveWorld(renderer, mainView, cs);
            if (restricted) cs.drawLod = false;
            renderBridge_->publishCamera(cs);

            if (config_.pocMode != "off") {
                std::int32_t dimId = 0;
                if (const auto* lp = renderer.mClientInstance.getLocalPlayer()) {
                    dimId = lp->getDimensionId();
                }
                startPocLoaderIfNeeded(sample.stamp.worldEpoch, dimId, mainView.cameraPos, mainView.renderDistance);
            }
        } else if (renderBridge_) {
            renderBridge_->publishCamera({.worldEpoch = sample.stamp.worldEpoch, .drawLod = false});
        }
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

float HorizonMod::terrainFogExtension(const LevelRendererPlayer& player, const FrameRenderObject& frame) noexcept {
    float offset{};
    observe([&] {
        if (!extendFog_ || !liveEnabled_ || !showLive_ || !liveEpoch_ || liveDimension_ != 0 || !renderBridge_ ||
            !renderBridge_->needsContinuousSurface() || !renderBridge_->usingVanillaPipeline() ||
            !renderBridge_->uploadedV2NodeCount() || hasSpecialFog(player)) return;
        const auto& setting = *player.mCurrentDistanceFog;
        if (!std::isfinite(setting.mStart) || !std::isfinite(setting.mEnd) || setting.mEnd < setting.mStart) return;
        for (const auto& view : *frame.mViews) {
            const auto& data = *view.mViewData;
            if (data.mIsShadowPass) continue;
            if (!data.mCameraUnderLiquid && std::isfinite(data.mRenderDistance) && data.mRenderDistance > 0) {
                const auto blocks = std::clamp(radiusChunks_.load() * 16.0F - data.mRenderDistance,
                                               0.0F, std::min(160.0F, 2.0F * data.mRenderDistance));
                offset = setting.mType == FogDistanceSetting::DistanceType::Render ? blocks / data.mRenderDistance : blocks;
            }
            break;
        }
    });
    return offset;
}

void HorizonMod::restoreFog(LevelRendererPlayer& player) noexcept {
    observe([&] {
        if (!fogEdit_ || fogEdit_->player != &player) return;
        const auto fog = *fogEdit_;
        fogEdit_.reset();
        if (player.mBaseFogStart == fog.editedStart) player.mBaseFogStart = fog.start;
        if (player.mBaseFogEnd == fog.editedEnd) player.mBaseFogEnd = fog.end;
        if (*player.mFogControl == fog.editedControl) *player.mFogControl = fog.control;
    });
}

void HorizonMod::onSetupFog(LevelRendererPlayer& player, float intensity) noexcept {
    observe([&] {
        probe_->recordEvent({.stamp = probe::stamp(probe_->worldEpoch()), .event = probe::HookEvent::SetupFog,
                            .skyIntensityOverride = intensity, .underwaterVisionClarity = player.mUnderwaterVisionClarity});
        if (hasSpecialFog(player)) {
            if (renderBridge_) renderBridge_->suspendDrawing();
            return;
        }
        if (!extendFog_ || !liveEnabled_ || !engine_ || !showLive_ || !liveEpoch_ || !renderBridge_->usingVanillaPipeline() ||
            !renderBridge_->uploadedV2NodeCount()) return;
        const float start = player.mBaseFogStart;
        const float end = player.mBaseFogEnd;
        const float renderDistance = player.mRenderDistance;
        const auto control = *player.mFogControl;
        if (!std::isfinite(start) || !std::isfinite(end) || !std::isfinite(control.x) ||
            !std::isfinite(control.y) || end <= start || !(renderDistance > 0.0F)) return;
        const auto extension = std::clamp(radiusChunks_.load() * 16.0F - renderDistance, 0.0F, 96.0F);
        if (extension == 0) return;
        const auto offset = end <= 2.0F ? extension / renderDistance : extension;
        const auto controlOffset = control.y <= 2.0F ? extension / renderDistance : extension;
        const auto edited = control + glm::vec2(controlOffset);
        fogEdit_ = FogEdit{&player, start, end, start + offset, end + offset, control, edited};
        player.mBaseFogStart = fogEdit_->editedStart;
        player.mBaseFogEnd = fogEdit_->editedEnd;
        *player.mFogControl = edited;
    });
}

void HorizonMod::onWillChangeDimension() noexcept {
    observe([&] {
        closeLiveWorld();
        if (std::unique_lock lock(pocMutex_, std::try_to_lock); lock) pocThread_.request_stop();
        const auto epoch = probe_->advanceWorldEpoch();
        if (renderBridge_) {
            renderBridge_->setWorldEpoch(epoch);
        }
        nextSampleFrame_ = 0;
        probe_->recordEvent({.stamp = probe::stamp(epoch), .event = probe::HookEvent::WillChangeDimension});
    });
}

void HorizonMod::closeLiveWorld() noexcept {
    liveEpoch_ = 0;
    { std::lock_guard lock(targetMutex_); generationEpoch_ = 0; generationServer_ = nullptr; generationSavePath_.clear(); generation_.clear(); }
    liveLevel_ = nullptr;
    if (engine_) engine_->closeWorld();
}

void HorizonMod::onLeaveGame(ClientLevel& level) noexcept {
    observe([&] {
        leavingWorld_.store(static_cast<const ILevel&>(level).mControlBlock);
        closeLiveWorld();
        const auto epoch = probe_->advanceWorldEpoch();
        renderBridge_->setWorldEpoch(epoch);
    });
}

void HorizonMod::updateLiveWorld(const LevelRenderer& renderer, const probe::ViewSample& view,
                                 rd::live::CameraState& camera) {
    if (!liveEnabled_) {
        if (liveEpoch_) {
            closeLiveWorld();
            renderBridge_->setWorldEpoch(probe_->advanceWorldEpoch());
        }
        camera.drawLod = false;
        camera.inLevel = false;
        return;
    }
    const unsigned radius = radiusChunks_.load();
    auto& level = renderer.mLevel;
    const auto* player = renderer.mClientInstance.getLocalPlayer();
    const auto leaving = leavingWorld_.load().lock();
    if (!player || (leaving && leaving == static_cast<const ILevel&>(level).mControlBlock) ||
        !std::ranges::all_of(view.cameraPos, [](float value) { return std::isfinite(value) && std::abs(value) < 1.0e9F; })) {
        camera.inLevel = false;
        return;
    }
    const auto dimId = player->getDimensionId();
    const std::int32_t dim = dimId;
    const auto epoch = probe_->worldEpoch();
    const auto dimension = level.getDimension(dimId).lock();
    if (!dimension) {
        camera.inLevel = false;
        return;
    }
    auto& region = dimension->getBlockSourceFromMainChunkSource();
    const bool failedSession = liveEpoch_ && engine_->stats().failedWorldEpoch == liveEpoch_.load();
    if (failedSession && liveLevel_ == &level && liveDimension_ == dim) {
        const auto now = std::chrono::steady_clock::now();
        if (now < nextEngineRetry_) { camera.inLevel = false; return; }
        nextEngineRetry_ = now + std::chrono::seconds(5);
    }
    const bool reusedCache = liveEpoch_ && engine_->cacheReopenEpoch() == liveEpoch_.load();
    const bool transparentLeaves = renderer.mClientInstance.getOptions().getTransparentLeaves();
    if (reusedCache || failedSession || liveLevel_ != &level || liveDimension_ != dim || liveEpoch_ != epoch || liveTransparentLeaves_ != transparentLeaves) {
        if (deferredOpenEpoch_ == epoch && deferredOpenDimension_ == dim &&
            std::chrono::steady_clock::now() < retryOpenAt_) { camera.inLevel = false; return; }
        const auto oldEpoch = liveEpoch_.load();
        const auto newEpoch = oldEpoch == epoch ? probe_->advanceWorldEpoch() : epoch;
        closeLiveWorld();
        renderBridge_->setWorldEpoch(newEpoch);
        const auto levelId = level.getLevelId();
        const auto hash = lod_engine::hashWorldIdentity(levelId, level.getLevelSeed64().mValue);
        lod_engine::WorldSessionConfig session;
        session.log = [](std::string_view message) {
            if (const auto mod = ll::mod::NativeMod::current()) mod->getLogger().info("HorizonBedrock {}", message);
        };
        session.worldEpoch = newEpoch;
        session.worldHash = hash;
        session.dimension = dim;
        session.transparentLeaves = transparentLeaves;

        std::string savePath;
        if (auto dbStorage = ll::service::getDBStorage()) {
            savePath = dbStorage->getFullPath().value;
        }
        if (savePath.empty()) {
            if (auto srvLevel = ll::service::getLevel(); srvLevel && srvLevel->hasLevelStorage()) {
                savePath = srvLevel->getLevelStorage().getFullPath().value;
            }
        }
        if (savePath.empty()) {
            if (auto mc = ll::service::getMinecraft(false)) {
                if (auto* integrated = mc->getLevel(); integrated && integrated->hasLevelStorage()) {
                    savePath = integrated->getLevelStorage().getFullPath().value;
                }
            }
        }
        if (savePath.empty()) {
            const auto server = renderer.mClientInstance.getServerData();
            if (server.operator->()) {
                if (auto* integrated = server->getLevel(); integrated && integrated->hasLevelStorage()) {
                    savePath = integrated->getLevelStorage().getFullPath().value;
                }
            }
        }
        if (savePath.empty() && level.hasLevelStorage()) {
            savePath = level.getLevelStorage().getFullPath().value;
        }
        if (!savePath.empty()) {
            session.singleplayerWorldDir = std::filesystem::path(std::u8string_view{
                reinterpret_cast<const char8_t*>(savePath.data()), savePath.size()});
        }
        // A level ID and seed can coincide across cloned saves and unrelated servers.
        // Legacy caches have no verifiable owner. Keep them intact and build from this source.
        std::string location;
        if (session.singleplayerWorldDir) {
            std::error_code ec;
            auto folder = std::filesystem::weakly_canonical(*session.singleplayerWorldDir,ec);
            if (ec) folder = session.singleplayerWorldDir->lexically_normal();
            if (folder.filename() == L"db") folder = folder.parent_path();
            auto wide = folder.native();
            if (!wide.empty()) CharLowerBuffW(wide.data(),static_cast<DWORD>(wide.size()));
            auto path = std::filesystem::path(wide).generic_u8string();
            location = "save/" + std::string(path.begin(),path.end());
        } else if (const auto connection = renderer.mClientInstance.getGameConnectionInfo()) {
            auto host = *connection->mUnresolvedUrl;
            if (host.empty()) host = *connection->mHostIpAddress;
            for (char& ch : host) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (!host.empty() && host != "0.0.0.0" && host != "::")
                location = std::format("server/{}/{}",connection->mPort,host);
        }
        session.dbPath = location.empty() ? std::filesystem::path(":memory:") :
            worldsDir_ / "v2" / std::format("{:016x}-{:016x}.mdb",hash,lod_engine::hashWorldIdentity(location,hash));
        session.nodeOutput = [bridge = renderBridge_, initialized = false](
            std::int64_t epoch, lod::v2::NodeKey key, const lod::v2::VoxelNode* node,
            const lod::v2::NodeNeighbors& neighbors, const lod::ColorLut& colors) mutable {
            if (!initialized) {
                bridge->resetV2StyleTable();
                bridge->setV2TextureAtlas(colors.atlas());
                initialized = true;
            }
            return bridge->deliverV2VoxelNode(epoch, key, node, neighbors, colors);
        };
        session.nodeRequests = [bridge = renderBridge_](std::int64_t epoch) {
            return bridge->takeV2RequestedChildren(epoch);
        };
        if (!location.empty()) {
            session.cacheIdentity = horizon::lod_storage::CacheIdentity{*level.getLevelData().mLevelName, location,
                static_cast<std::int64_t>(level.getLevelSeed64().mValue), static_cast<int>(level.getLevelData().getGenerator())};
        }
        if (!session.singleplayerWorldDir) {
            const auto paths = renderer.mClientInstance.getMinecraftGame_DEPRECATED().getFilePathManager();
            const auto& worlds = paths->mWorlds->value;
            if (!worlds.empty()) session.clientDataDir = std::filesystem::u8path(worlds).parent_path();
        }
        session.vanillaPackDir = worldsDir_.parent_path().parent_path().parent_path().parent_path() /
            "data" / "resource_packs" / "vanilla";
        session.lodRadiusChunks = radius;
        session.enableSingleplayerPreImport = config_.enableSingleplayerPreImport;
        const int first = region.getMinHeight() >> 4;
        const int last = (region.getMaxHeight() - 1) >> 4;
        if (first <= last && first >= -128 && last <= 127) {
            session.sectionRange = lod::SectionRange{static_cast<std::int16_t>(first), static_cast<std::int16_t>(last)};
        }
        session.nativeModels = bakeNativeBlockModels(region,BlockPos{static_cast<int>(std::floor(view.cameraPos[0])),
            static_cast<int>(std::floor(view.cameraPos[1])),static_cast<int>(std::floor(view.cameraPos[2]))},session.log);
        if (!engine_->openWorld(session)) {
            deferredOpenEpoch_ = newEpoch;
            deferredOpenDimension_ = dim;
            retryOpenAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            camera.inLevel = false;
            return;
        }
        applyVoxelRadius(*renderBridge_,radius);
        openedRadius_ = radius;
        deferredOpenEpoch_ = 0;
        liveDimension_ = dim;
        liveTransparentLeaves_ = transparentLeaves;
        liveLevel_ = &level;
        liveEpoch_ = newEpoch;
        const auto server = ll::service::getLevel();
        std::lock_guard target(targetMutex_);
        generationServer_ = session.singleplayerWorldDir && server ? &*server : nullptr;
        generationSavePath_ = savePath;
        generationEpoch_ = newEpoch;
        generationDimension_ = dim;
        nextGenerationHud_ = {};
        lastGenerationState_ = ui::GenerationState::Idle;
    }
    {
        std::lock_guard target(targetMutex_);
        generationCenter_ = ChunkPos(player->getPosition());
        const float sign = std::copysign(1.0F,camera.proj[11]);
        const float x = camera.view[2]*sign, z = camera.view[10]*sign;
        if (std::max(std::abs(x),std::abs(z)) > 0.05F)
            generationSide_ = std::abs(x) > std::abs(z) ? (x > 0 ? 1u : 3u) : (z > 0 ? 2u : 0u);
    }
    const auto hudTime = std::chrono::steady_clock::now();
    const auto prog = generation_.progress();
    if (hudTime >= nextGenerationHud_ || prog.state != lastGenerationState_) {
        nextGenerationHud_ = hudTime + std::chrono::milliseconds(1500);
        if (prog.state == ui::GenerationState::Running || (prog.state != lastGenerationState_ &&
                (prog.state == ui::GenerationState::Complete || prog.state == ui::GenerationState::Failed ||
                 prog.state == ui::GenerationState::Cancelled))) {
            const auto label = prog.state == ui::GenerationState::Complete ? "远景生成完成" :
                prog.state == ui::GenerationState::Failed ? "远景生成停滞" :
                prog.state == ui::GenerationState::Cancelled ? "已停止生成" : "远景生成";
            const auto percent = prog.total ? std::uint64_t{prog.completed} * 100 / prog.total : 0;
            const auto gui = renderer.mClientInstance.getGuiData();
            if (gui.operator->()) gui->setActionBarMessage(
                std::format("{}  {} / {} 区块  {}%",label,prog.completed,prog.total,percent),std::nullopt);
        }
        lastGenerationState_ = prog.state;
    }
    if (openedRadius_ != radius && engine_->setRadius(liveEpoch_, radius)) {
        applyVoxelRadius(*renderBridge_,radius);
        openedRadius_ = radius;
    }
    camera.worldEpoch = liveEpoch_;
    if (camera.worldEpoch != probe_->worldEpoch()) {
        camera.inLevel = false;
        return;
    }
    const bool down = (GetAsyncKeyState(config_.toggleLodHotkeyVk) & 0x8000) != 0;
    const auto now = std::chrono::steady_clock::now();
    if (down && !toggleDown_ && now >= nextToggle_) {
        DWORD foreground{};
        GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
        if (foreground == GetCurrentProcessId()) {
            showLive_ = !showLive_.load();
            nextToggle_ = now + std::chrono::milliseconds(250);
        }
    }
    toggleDown_ = down;
    camera.liveRadiusBlocks = radius * 16.0F;
    camera.displayBrightness = renderer.mClientInstance.getOptions().getGamma();
    camera.drawLod = showLive_;
    camera.animationTick = static_cast<std::uint32_t>(level.getCurrentTick().tickID);
    if (dim == 1 || dim == 2) {
        camera.sunDirection = {0.0F, -1.0F, 0.0F};
        camera.skyLightScale = dim == 1 ? 0.32F : 0.48F;
        camera.ambientLight = dim == 1 ? 0.48F : 0.43F;
        // Keep the host biome fog where available. Provide a dimension color for black or invalid sky samples.
        if (!std::ranges::all_of(camera.fogColor, [](float v) { return std::isfinite(v); }) ||
            *std::ranges::max_element(camera.fogColor) < 0.002F)
            camera.fogColor = dim == 1 ? std::array{0.12F,0.026F,0.017F} : std::array{0.044F,0.027F,0.068F};
        if (!std::ranges::all_of(camera.skyHorizonColor, [](float v) { return std::isfinite(v); }) ||
            *std::ranges::max_element(camera.skyHorizonColor) < 0.002F) camera.skyHorizonColor = camera.fogColor;
    } else if (std::isfinite(view.sunAngleOne)) {
        const auto height = std::cos(view.sunAngleOne);
        const auto horizontal = std::sin(view.sunAngleOne);
        camera.sunDirection = {-0.97F * horizontal, height, -0.24F * horizontal};
        const auto daylight = std::clamp(height * 1.6F + 0.18F, 0.0F, 1.0F);
        const auto brightness = std::isfinite(view.skyBrightnessScalar) ?
            std::clamp(view.skyBrightnessScalar, 0.0F, 1.0F) : 1.0F;
        const auto* weather = dim == 0 ? dimension->mWeather.get() : nullptr;
        camera.rain = weather && std::isfinite(weather->mRainLevel) ? std::clamp(float(weather->mRainLevel), 0.0F, 1.0F) : 0.0F;
        if (dim == 0) {
            camera.rainTarget = weather ? float(weather->mTargetRainLevel) : 0.0F;
            const auto savedRain = level.getLevelData().mRainLevel;
            camera.savedRain = std::isfinite(savedRain) ? std::clamp(savedRain, 0.0F, 1.0F) : 0.0F;
            if (camera.rain == 0.0F) camera.rain = camera.savedRain;
        }
        camera.skyLightScale = std::clamp(0.042F + 0.958F * daylight * brightness, 0.042F, 1.0F);
        camera.ambientLight = dim == 0 ? 0.0085F + 0.1715F * camera.skyLightScale : 0.18F;
    }
    const auto projectionScale = std::abs(camera.proj[5]);
    const lod_engine::Camera lodCamera{camera.worldEpoch, dim, view.cameraPos[0],
        view.cameraPos[1], view.cameraPos[2], view.renderDistance,
        std::isfinite(projectionScale) ? std::round(projectionScale * 16.0F) / 16.0F : 0.0F, renderBridge_->needsContinuousSurface(),
        projectionScale > 3.0F ? std::round(camera.view[2] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F : 0.0F,
        projectionScale > 3.0F ? std::round(camera.view[10] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F : 0.0F,
        std::abs(camera.proj[0]) > 0.0001F ? projectionScale / std::abs(camera.proj[0]) : 1.78F,
        projectionScale > 3.0F ? std::round(camera.view[6] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F : 0.0F,
        region.getMinHeight(), region.getMaxHeight()};
    static_cast<void>(engine_->updateCamera(lodCamera));
    if (const auto epoch = renderBridge_->takeReuploadEpoch()) engine_->reuploadVisibleTiles(epoch);
    retryChangedSections(region, lodCamera);
    scanLiveChunks(region, lodCamera);
}

bool HorizonMod::submitSection(const LevelChunk& chunk, const SubChunk& section, std::int64_t epoch, std::int32_t dim, const LightNeighbors& neighbors, bool& contended) {
    contended = false;
    if (!section.mIsInitialized || section.mSubChunkState == SubChunk::SubChunkState::NeedsRequest) return false;
    const auto revision = ++revision_;
    lod::SubChunkSnapshot snapshot;
    SubChunkCopyStats stats;
    captureSubChunkSnapshot(chunk, section, dim, epoch, revision, snapshot, stats, neighbors);
    contended = stats.borderLightContended;
    if (contended || snapshot.isPlaceholder || stats.unknownBlocks == lod::kSectionBlockCount) return false;
    return engine_->submitSubChunk(epoch, dim, revision, std::move(snapshot));
}

void HorizonMod::submitChangedSection(LevelChunk& chunk, short y, std::int64_t epoch, std::int32_t dim, const LightNeighbors& neighbors) {
    auto* section = chunk.getSubChunk(y);
    if (!section) return;
    bool contended{};
    {
        SectionReadLock lock(*section->mWriteLock);
        if (lock && (section->mAbsoluteIndex != y || submitSection(chunk, *section, epoch, dim, neighbors, contended))) return;
    }
    deferSection(epoch,*chunk.mPosition,y);
}

void HorizonMod::deferSection(std::int64_t epoch, const ChunkPos& pos, short y) {
    std::lock_guard lock(retryMutex_);
    if (std::ranges::any_of(retrySections_, [&](const auto& e) {
        return e.epoch == epoch && e.y == y && e.chunk.x == pos.x && e.chunk.z == pos.z;
    })) return;
    if (retrySections_.size() == 256) {
        missedEditEpoch_ = retrySections_.front().epoch;
        retrySections_.pop_front();
    }
    retrySections_.push_back({epoch, pos, y, 12,frameSeq_.load()});
}

void HorizonMod::retryChangedSections(BlockSource& source, const lod_engine::Camera& camera) {
    std::array<DeferredSection, 4> work;
    std::size_t count{};
    {
        std::unique_lock lock(retryMutex_, std::try_to_lock);
        if (!lock) return;
        const auto frame = frameSeq_.load();
        for (auto it = retrySections_.begin(); it != retrySections_.end() && count < work.size();) {
            if (it->readyFrame > frame) { ++it; continue; }
            work[count++] = *it;
            it = retrySections_.erase(it);
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        auto& entry = work[i];
        if (entry.epoch != camera.epoch) continue;
        const auto* visible = source.getChunk(entry.chunk);
        auto chunk = visible ? source.mChunkSource.getAvailableChunk(entry.chunk) : nullptr;
        if (!visible || chunk.get() != visible) continue;
        auto* section = chunk->getSubChunk(entry.y);
        if (!section) continue;
        const auto neighbors = lightNeighbors(source.mChunkSource,entry.chunk);
        bool contended{};
        {
            SectionReadLock lock(*section->mWriteLock);
            if (!lock) contended = true;
            else if (section->mAbsoluteIndex != entry.y || submitSection(*chunk, *section, camera.epoch,
                         camera.dimension, neighbors, contended)) continue;
        }
        if (--entry.attempts != 0) {
            entry.readyFrame = frameSeq_.load() + (contended ? std::min(16u,2u*(12-entry.attempts)) : 1u);
            if (std::unique_lock lock(retryMutex_, std::try_to_lock); lock && retrySections_.size() < 256) {
                retrySections_.push_back(entry);
                continue;
            }
        }
        missedEditEpoch_ = entry.epoch;
    }
}

void HorizonMod::onSubChunkLoaded(ClientLevel& level, ChunkSource& source, LevelChunk& chunk, short y) noexcept {
    observe([&] {
        const auto epoch = liveEpoch_.load();
        if (!epoch || !engine_ || liveLevel_ != &level) return;
        const std::int32_t dim = chunk.mDimension.getDimensionId();
        if (dim != liveDimension_) return;
        submitChangedSection(chunk, y, epoch, dim, lightNeighbors(source,*chunk.mPosition));
    });
}

void HorizonMod::scanLiveChunks(BlockSource& source, const lod_engine::Camera& camera) {
    const lod_engine::ChunkCoord center{static_cast<int>(std::floor(camera.x / 16)),
        static_cast<int>(std::floor(camera.z / 16))};
    const auto renderDistance = std::isfinite(camera.vanillaRenderDistanceBlocks) ?
        std::clamp(camera.vanillaRenderDistanceBlocks, 32.0F, 1536.0F) : 128.0F;
    const auto radius = static_cast<int>(std::ceil(renderDistance / 16.0F));
    auto& scan = scan_;
    if (refreshScanEpoch_.exchange(0) == camera.epoch || scan.epoch != camera.epoch) {
        scan = {};
        scan.epoch = camera.epoch;
        scan.warmUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
    const auto distance = [](auto a, auto b) { return std::max(std::abs(a.x - b.x), std::abs(a.z - b.z)); };
    const auto moved = distance(center, scan.center);
    if (scan.spiral.empty() || radius != scan.radius || moved >= 4) {
        scan.center = center;
        scan.radius = radius;
        scan.visibilityCursor = scan.cursor = scan.section = 0;
        scan.spiral.clear();
        std::erase_if(scan.sampled, [&](const auto& item) { return distance(item.first, center) > radius; });
        std::erase_if(scan.loaded, [&](const auto& coord) { return distance(coord, center) > radius; });
        scan.spiral.reserve(static_cast<std::size_t>((2 * radius + 1) * (2 * radius + 1)));
        const auto add = [&](int x, int z) { scan.spiral.push_back({center.x + x, center.z + z}); };
        add(0, 0);
        for (int ring = 1; ring <= radius; ++ring) {
            for (int x = -ring; x < ring; ++x) add(x, -ring);
            for (int z = -ring; z < ring; ++z) add(ring, z);
            for (int x = ring; x > -ring; --x) add(x, ring);
            for (int z = ring; z > -ring; --z) add(-ring, z);
        }
    }
    const bool warming = std::chrono::steady_clock::now() < scan.warmUntil;
    if (warming) {
        for (std::size_t n = 0; n < std::min<std::size_t>(128, scan.spiral.size()); ++n) {
            const auto coord = scan.spiral[scan.visibilityCursor];
            scan.visibilityCursor = (scan.visibilityCursor + 1) % scan.spiral.size();
            const ChunkPos position{coord.x, coord.z};
            const auto* visible = source.getChunk(position);
            auto chunk = visible ? source.mChunkSource.getAvailableChunk(position) : nullptr;
            if (!chunk || chunk.get() != visible) scan.loaded.erase(coord);
            else if (chunk->mLoadState->load() == ChunkState::Loaded) scan.loaded.insert(coord);
        }
    }
    unsigned copied{}, inspected{};
    // Uniform sky/stone sections are cheap. Admit more of them during flight while
    // keeping snapshot work on the frame thread bounded for dense, lit terrain.
    const auto sampleUntil = std::chrono::steady_clock::now() + std::chrono::microseconds(1500);
    const auto hasBudget = [&] {
        return copied < 48 && inspected < 96 && std::chrono::steady_clock::now() < sampleUntil;
    };
    for (unsigned visited = 0; visited < 16 && hasBudget(); ++visited) {
        const auto coord = scan.spiral[scan.cursor];
        const ChunkPos position{coord.x, coord.z};
        const auto* visible = source.getChunk(position);
        auto chunk = visible ? source.mChunkSource.getAvailableChunk(position) : nullptr;
        if (!visible || chunk.get() != visible) {
            scan.loaded.erase(coord);
            scan.sampled.erase(coord);
        } else {
            auto& history = scan.sampled[coord];
            if (history.instance != visible) {
                history = {};
                history.instance = visible;
                scan.section = 0;
            }
            std::optional<LightNeighbors> neighbors;
            auto& sections = *chunk->mSubChunks;
            while (scan.section < sections.size() && hasBudget()) {
                auto& section = sections[scan.section++];
                ++inspected;
                if (!neighbors) {
                    {
                        SectionReadLock lock(*section.mWriteLock);
                        if (!lock) continue;
                        const auto index = static_cast<std::size_t>(section.mAbsoluteIndex + 128);
                        if (history.copied[index] && history.version[index] == section.mRenderChunkTrackingVersionNumber) continue;
                    }
                    // ChunkSource can acquire its own mutex. Resolve neighbors outside every section lock.
                    neighbors = lightNeighbors(source.mChunkSource,position);
                }
                bool contended{};
                short y{};
                {
                    SectionReadLock lock(*section.mWriteLock);
                    if (!lock) continue;
                    y = section.mAbsoluteIndex;
                    const auto index = static_cast<std::size_t>(y + 128);
                    const auto version = static_cast<std::uint8_t>(section.mRenderChunkTrackingVersionNumber);
                    if (history.copied[index] && history.version[index] == version) continue;
                    if (submitSection(*chunk,section,camera.epoch,camera.dimension,*neighbors,contended)) {
                        history.copied.set(index);
                        history.version[index] = version;
                        ++copied;
                    }
                }
                if (contended) deferSection(camera.epoch,position,y);
            }
            if (chunk->mLoadState->load() == ChunkState::Loaded || history.copied.any()) scan.loaded.insert(coord);
            else scan.loaded.erase(coord);
            if (scan.section < sections.size()) break;
        }
        scan.section = 0;
        scan.cursor = (scan.cursor + 1) % scan.spiral.size();
        if (!scan.cursor) {
            if (missedEditEpoch_.exchange(0) == camera.epoch) scan.sampled.clear();
            break;
        }
    }
    if ((warming || frameSeq_.load() % 16 == 0) && scan.lastPublished != scan.loaded) {
        auto next = scan.loaded;
        if (engine_->updateLoadedChunks(camera.epoch, std::move(next))) scan.lastPublished = scan.loaded;
    }
}

void HorizonMod::pollCapture(std::uint64_t frame, const LevelRenderer& renderer,
                             const std::optional<probe::Float3>& camera) {
    std::unique_lock lock(triggerMutex_, std::try_to_lock);
    if (!lock) {
        return;
    }
    const bool down = config_.enableM0CaptureHotkey && (GetAsyncKeyState(config_.hotkeyVk) & 0x8000) != 0;
    if (down && !keyDown_) {
        DWORD foregroundProcess{};
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        hotkeyPending_ = hotkeyPending_ || foregroundProcess == GetCurrentProcessId();
    }
    keyDown_ = down;
    if (!pendingGpuCapture_.empty()) {
        if (!d3d12Probe_->requestCapture(pendingGpuCapture_, captureDir_)) return;
        pendingGpuCapture_.clear();
        captureDiagnostics_ = true;
    }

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
        if (config_.maxSampledSubChunksPerCapture != 0) {
            nextSampleFrame_ = 0;
            return; // Give a subsequent area-change callback a chance to add terrain.
        }
    }
    if (frame < armedAt_) {
        return;
    }
    if (d3d12Probe_ && !d3d12Probe_->readyForCapture()) return;
    if (!liveSampled_ && camera && config_.maxSampledSubChunksPerCapture != 0) {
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
    if (d3d12Probe_ && !d3d12Probe_->requestCapture(captureId, captureDir_)) pendingGpuCapture_ = captureId;
    else captureDiagnostics_ = true;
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
        const auto epoch = liveEpoch_.load();
        if (engine_ && epoch && liveLevel_ == &source.getLevel()) {
            const std::int32_t dim = source.getDimensionId();
            if (dim == liveDimension_) {
                const ChunkPos first(min), last(max);
                const int bottom = std::max<int>(source.getMinHeight(), min.y) >> 4;
                const int top = std::min<int>(source.getMaxHeight() - 1, max.y) >> 4;
                unsigned visited{}, attempted{};
                for (int z = first.z; z <= last.z && visited < 4 && attempted < 12; ++z) {
                    for (int x = first.x; x <= last.x && visited < 4 && attempted < 12; ++x) {
                        ++visited;
                        if (auto* chunk = source.getChunk(ChunkPos{x, z})) {
                            const auto neighbors = lightNeighbors(source.mChunkSource,*chunk->mPosition);
                            for (int y = bottom; y <= top && attempted < 12; ++y) {
                                submitChangedSection(*chunk, static_cast<short>(y), epoch, dim, neighbors);
                                ++attempted;
                            }
                        }
                    }
                }
            }
        }
        // Legacy production configs serialized enableSubChunkProbe=true. File captures
        // sample on demand in pollCapture; continuous probes belong to diagnostic mode.
        if (engine_ || !config_.enableSubChunkProbe || !config_.maxSampledSubChunksPerCapture) return;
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
            SectionReadLock lock(*section.mWriteLock);
            if (!lock || !populated(section)) continue;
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
            SectionReadLock lock(*section->mWriteLock);
            if (!lock || section->mAbsoluteIndex != candidate.section || !populated(*section)) continue;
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
            SectionReadLock lock(*subChunk->mWriteLock);
            if (!lock || subChunk->mAbsoluteIndex != section) continue;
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

void HorizonMod::stopPocLoader() noexcept {
    std::vector<std::jthread> threads;
    std::jthread thread;
    {
        std::lock_guard lock(pocMutex_);
        pocStartedEpoch_ = 0;
        thread = std::move(pocThread_);
        threads.swap(retiredPocThreads_);
    }
    if (thread.joinable()) {
        thread.request_stop();
        thread.join();
    }
}

void HorizonMod::startPocLoaderIfNeeded(std::int64_t epoch, std::int32_t dimId,
                                        const probe::Float3& camera, float renderDistance) {
    if (!renderBridge_ || config_.pocMode == "off") return;
    {
        std::unique_lock lock(pocMutex_, std::try_to_lock);
        if (!lock || pocStartedEpoch_ == epoch) return;
        pocStartedEpoch_ = epoch;
        if (pocThread_.joinable()) {
            pocThread_.request_stop();
            retiredPocThreads_.push_back(std::move(pocThread_));
        }
        const auto mode = config_.pocMode;
        const auto dbPath = config_.pocWorldDbPath;
        auto* bridge = renderBridge_;
        pocThread_ = std::jthread([mode, dbPath, bridge, epoch, dimId, camera, renderDistance](std::stop_token stop) {
            try {
                const lod::ColorLut colors;
                const auto tintMesh = [](lod::TileMesh& mesh, std::array<std::uint8_t, 3> rgb) {
                    for (auto& v : mesh.opaqueVertices) {
                        v.rgba[0] = rgb[0];
                        v.rgba[1] = rgb[1];
                        v.rgba[2] = rgb[2];
                    }
                };
                if (mode == "occlusion_ring") {
                    // Ring 1 (near occlusion proof): 8 pillars at r = 42m, LOD 0 (32m tile), bright orange-magenta
                    // Ring 2 (beyond far plane): 12 tall towers at r = 360m, LOD 2 (128m tile), bright cyan
                    // Ring 3 (far horizon monoliths): 16 massive towers at r = 850m, LOD 3 (256m tile), bright gold
                    struct RingSpec {
                        float radius;
                        int count;
                        std::uint8_t lod;
                        int halfWidthCells;
                        int yMinOffset;
                        int yMaxOffset;
                        std::array<std::uint8_t, 3> rgb;
                    };
                    const std::array<RingSpec, 3> rings{{
                        {42.0F, 8, 0, 3, -35, 32, {255, 70, 210}},
                        {360.0F, 12, 2, 4, -60, 145, {40, 235, 255}},
                        {850.0F, 16, 3, 5, -80, 300, {255, 200, 35}},
                    }};
                    const int baseY = static_cast<int>(std::floor(camera[1]));
                    std::unordered_map<lod::TileKey, std::pair<lod::LodTile, std::array<std::uint8_t, 3>>> tiles;
                    for (const auto& r : rings) {
                        const std::int64_t tileSize = lod::tileBlockSize(r.lod);
                        const std::int64_t cellSize = tileSize / static_cast<std::int64_t>(lod::kTileCols);
                        for (int i = 0; i < r.count; ++i) {
                            const double ang = (2.0 * std::numbers::pi * i) / r.count;
                            const std::int64_t wx = static_cast<std::int64_t>(std::llround(camera[0] + std::cos(ang) * r.radius));
                            const std::int64_t wz = static_cast<std::int64_t>(std::llround(camera[2] + std::sin(ang) * r.radius));
                            const auto divFloor = [](std::int64_t a, std::int64_t b) {
                                return a >= 0 ? a / b : -((-a + b - 1) / b);
                            };
                            const std::int32_t tx = static_cast<std::int32_t>(divFloor(wx, tileSize));
                            const std::int32_t tz = static_cast<std::int32_t>(divFloor(wz, tileSize));
                            const int cx = static_cast<int>((wx - static_cast<std::int64_t>(tx) * tileSize) / cellSize);
                            const int cz = static_cast<int>((wz - static_cast<std::int64_t>(tz) * tileSize) / cellSize);
                            const lod::TileKey key{static_cast<std::uint64_t>(epoch), dimId, r.lod, tx, tz};
                            auto& [tile, rgb] = tiles[key];
                            if (tile.materialPalette.size() == 1) {
                                tile.key = key;
                                tile.materialPalette.push_back("minecraft:sand");
                                rgb = r.rgb;
                            }
                            // Temporarily pack pillar columns by marking spans in a scratch grid
                            for (int dz = -r.halfWidthCells; dz <= r.halfWidthCells; ++dz) {
                                for (int dx = -r.halfWidthCells; dx <= r.halfWidthCells; ++dx) {
                                    const int lx = cx + dx;
                                    const int lz = cz + dz;
                                    if (lx < 0 || lx >= static_cast<int>(lod::kTileCols) ||
                                        lz < 0 || lz >= static_cast<int>(lod::kTileCols)) continue;
                                    const std::size_t col = static_cast<std::size_t>(lz) * lod::kTileCols + lx;
                                    // Store temporary span markers using columnSpanOffset[col] == 1
                                    tile.columnSpanOffset[col] = 1;
                                }
                            }
                        }
                    }
                    std::size_t enqueued = 0;
                    for (auto& [key, entry] : tiles) {
                        if (stop.stop_requested()) return;
                        auto& [tile, rgb] = entry;
                        // Determine height offsets from LOD tier
                        int yMin = baseY - 35;
                        int yMax = baseY + 32;
                        if (key.lod == 2) { yMin = baseY - 60; yMax = baseY + 145; }
                        else if (key.lod == 3) { yMin = baseY - 80; yMax = baseY + 300; }
                        yMin = std::clamp(yMin, -64, 300);
                        yMax = std::clamp(yMax, yMin + 16, 480);
                        std::array<std::uint32_t, lod::kTileColumnCount> marks{};
                        for (std::size_t c = 0; c < lod::kTileColumnCount; ++c) marks[c] = tile.columnSpanOffset[c];
                        tile.spans.clear();
                        for (std::size_t c = 0; c < lod::kTileColumnCount; ++c) {
                            tile.columnSpanOffset[c] = static_cast<std::uint32_t>(tile.spans.size());
                            if (marks[c] != 0) {
                                tile.spans.push_back({static_cast<std::int16_t>(yMin), static_cast<std::int16_t>(yMax),
                                                      1, 0, 15, 0, static_cast<std::uint8_t>(lod::SpanFlags::Opaque)});
                            }
                        }
                        tile.columnSpanOffset[lod::kTileColumnCount] = static_cast<std::uint32_t>(tile.spans.size());
                        auto mesh = lod::buildTileMesh(tile, colors);
                        tintMesh(mesh, rgb);
                        if (!bridge->enqueueTile(epoch, key, std::move(mesh), stop)) return;
                        ++enqueued;
                    }
                    if (const auto mod = ll::mod::NativeMod::current()) {
                        mod->getLogger().info("HorizonBedrock occlusion_ring enqueued {} tiles around ({:.1f}, {:.1f}, {:.1f})",
                                              enqueued, camera[0], camera[1], camera[2]);
                    }
                } else if (mode == "sqlite_preview" && !dbPath.empty() && std::filesystem::exists(dbPath)) {
                    lod_storage::TileDatabase db(dbPath, lod_storage::DatabaseMode::ReadOnly);
                    const auto bounds = db.terrainBounds(dimId);
                    std::size_t enqueued = 0;
                    for (const auto& b : bounds) {
                        if (stop.stop_requested()) return;
                        // Load LOD 0..4 tiles from the imported DB; skip inner LOD 0 tiles well inside vanilla renderDistance
                        const auto tileList = db.queryRect(b.worldHash, dimId, b.lod, b.minX, b.minZ, b.maxX, b.maxZ);
                        for (const auto& tile : tileList) {
                            if (stop.stop_requested()) return;
                            const auto size = static_cast<double>(lod::tileBlockSize(tile.key.lod));
                            const double cx = static_cast<double>(tile.key.tileX) * size + size * 0.5;
                            const double cz = static_cast<double>(tile.key.tileZ) * size + size * 0.5;
                            const double dist = std::hypot(cx - camera[0], cz - camera[2]);
                            if (tile.key.lod == 0 && dist < std::max(0.0, static_cast<double>(renderDistance) - 48.0)) continue;
                            auto mesh = lod::buildTileMesh(tile, colors);
                            if (mesh.opaqueIndices.empty() && mesh.waterIndices.empty()) continue;
                            if (!bridge->enqueueTile(epoch, tile.key, std::move(mesh), stop)) return;
                            ++enqueued;
                        }
                    }
                    if (const auto mod = ll::mod::NativeMod::current()) {
                        mod->getLogger().info("HorizonBedrock sqlite_preview enqueued {} tiles from {}", enqueued, dbPath);
                    }
                }
            } catch (const std::exception& e) {
                if (const auto mod = ll::mod::NativeMod::current()) {
                    mod->getLogger().error("HorizonBedrock PoC loader failed: {}", e.what());
                }
            }
        });
    }
}

} // namespace
} // namespace horizon::mc::v26_60_9

using horizon::mc::v26_60_9::HorizonMod;

LL_REGISTER_MOD(HorizonMod, HorizonMod::instance())
