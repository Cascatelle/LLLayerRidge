#include "horizon/lod_core/thread_priority.hpp"
#include "rd_bridge/probe/hook_activity.hpp"
#include "ll/api/thread/GlobalThreadPauser.h"
#include <Windows.h>
#include <TlHelp32.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;
#include "mc/world/level/Tick.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/storage/LevelData.h"
#include "client_config.hpp"
#include "game_language.hpp"
#include "native_distance_fog.hpp"
#include "hud_diagnostics.hpp"
#include <Psapi.h>
#include "horizon/lod_engine/auto_column_repair.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include "pause_menu.hpp"
#include "loading_hud.hpp"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/locale/I18n.h"
#include "mc/locale/Localization.h"
#include "mc/options/GraphicsMode.h"
#include "pre_generation.hpp"
#include "mc/server/ServerLevel.h"
#include "mc/server/ServerInstance.h"
#include "snapshot_adapter.hpp"
#include "native_model_baker.hpp"
#include "tessera_bridge.hpp"
#include "section_read_lock.hpp"
#include "mc/platform/threading/SpinLockImpl.h"
#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_storage/tile_database.hpp"
#include "lod_render_d3d12/src/geometry_path.hpp"
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/probe/d3d12_topology_probe.hpp"

#define LL_MEMORY_OPERATORS
#include "ll/api/memory/MemoryOperators.h"

#include "ll/api/memory/Hook.h"
#include "mc/deps/input/MouseAction.h"
#include "ll/api/mod/ModManagerRegistry.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/Versions.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/deps/core/utility/FilePathManager.h"
#include "mc/network/GameConnectionInfo.h"
#include "mc/client/multiplayer/ClientLevel.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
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
#include <memory>
#include <mutex>
#include <numbers>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace horizon::mc::v26_60_9 {
namespace {

struct RecoveredCache {
    std::filesystem::path file;
    std::uint64_t world{};
};

// 缓存路径 = hash(世界名, 种子) 与 hash(存档路径) 的双哈希。换实例目录、改存档目录名或世界名
// 都会算出新的空缓存，旧文件留在 worlds/v2 里再也读不到，远景就只剩本局实时摄取的区块。
// 规则：目标文件缺失时按 种子+生成器 找回旧缓存，并沿用它的 world 命名空间（节点 key 挂在
// world 上）。label/location 至少一项匹配才采用；只有一个候选才破例；否则跳过并记日志。
std::optional<RecoveredCache> recoverCacheBySeed(const std::filesystem::path& dir,
                                                 const horizon::lod_storage::CacheIdentity& want,
                                                 std::uint64_t wantedWorld, int dimension,
                                                 ll::io::Logger* log) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return std::nullopt;
    struct Hit {
        std::filesystem::path file;
        std::uint64_t world{};
        std::uint64_t leaves{};
        bool labelled{};
    };
    std::vector<Hit> hits;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        if (!it->is_regular_file() || path.extension() != ".mdb") continue;
        try {
            std::uint64_t world{};
            const auto identity = lod_storage::NodeStore::probeIdentity(path, world);
            if (!identity || identity->seed != want.seed || identity->generator != want.generator) continue;
            if (world == wantedWorld) continue;
            const auto summary = lod_storage::NodeStore::probeSummary(path, world, dimension);
            if (summary.leaves == 0) continue;
            const bool labelled = identity->label == want.label || identity->location == want.location;
            hits.push_back({path, world, summary.leaves, labelled});
        } catch (const std::exception& error) {
            if (log) log->warn("3LR cache probe skipped {}: {}", path.string(), error.what());
        }
    }
    if (hits.empty()) return std::nullopt;
    const auto labelled = std::ranges::find_if(hits, [](const Hit& hit) { return hit.labelled; });
    const Hit* pick = labelled != hits.end() ? &*labelled : (hits.size() == 1 ? &hits.front() : nullptr);
    if (!pick) {
        if (log) log->warn("3LR cache recovery: {} same-seed caches, none matches name/path; skipped", hits.size());
        return std::nullopt;
    }
    if (log) {
        log->info("3LR cache recovery: reuse {} (world {:016x}, {} leaves)", pick->file.string(), pick->world,
                  pick->leaves);
    }
    return RecoveredCache{pick->file, pick->world};
}

}  // namespace

namespace {

namespace probe = rd::probe;

using Registry = ll::mod::ModManagerRegistry;
using ModEvent = Registry::ModCallbackType;

struct AppliedNativeFog {
    const LevelRendererPlayer* renderer{};
    FogDistanceSetting::DistanceType type{};
    NativeFogRange previous, applied;
};

thread_local AppliedNativeFog appliedNativeFog;

void restoreNativeDistanceFog(LevelRendererPlayer& player) noexcept {
    if (appliedNativeFog.renderer != &player) return;
    const auto saved = std::exchange(appliedNativeFog, {});
    auto& fog = *player.mCurrentDistanceFog;
    if (fog.mType == saved.type && NativeFogRange{fog.mStart, fog.mEnd} == saved.applied) {
        fog.mStart = saved.previous.start;
        fog.mEnd = saved.previous.end;
    }
}

bool isNativeDistanceFog(const LevelRendererPlayer& player) {
    const auto& fog = *player.mCurrentDistanceFog;
    const float native = player.mRenderDistance;
    const auto& control = *player.mFogControl;
    // Bedrock can resolve a render-relative setting into blocks before renderLevel.
    // A pack's shorter, fixed fog should keep its own visibility range.
    const float endBlocks = fog.mType == FogDistanceSetting::DistanceType::Render ? fog.mEnd * native : fog.mEnd;
    return std::isfinite(native) && native > 0.0F && std::abs(endBlocks - native) <= 0.5F &&
        std::isfinite(fog.mStart) && fog.mEnd >= fog.mStart &&
        std::isfinite(player.mBaseFogStart) && std::isfinite(player.mBaseFogEnd) &&
        std::isfinite(control.x) && std::isfinite(control.y);
}

bool hasSpecialFog(const LevelRendererPlayer& player) {
    return player.mFogWasUnderwaterLastCheck || player.mFogWasUnderLavaLastCheck ||
        player.mFogWasUnderPowderSnowLastCheck || !(player.mMobEffectFogLevel <= 0.001F);
}

bool isAirCamera(const LevelRendererPlayer& player) noexcept {
    return !hasSpecialFog(player) && !player.mCameraUnderLiquid && !player.mCameraUnderWater &&
        !player.mCameraUnderLava && !player.mCameraUnderPowderSnow;
}

class ScopedFogRange {
public:
    ScopedFogRange(float& start, float& end, NativeFogRange applied) noexcept
        : start_(start), end_(end), previous_{start, end}, applied_(applied) {
        start_ = applied_.start;
        end_ = applied_.end;
    }

    ScopedFogRange(const ScopedFogRange&) = delete;
    ScopedFogRange& operator=(const ScopedFogRange&) = delete;

    ~ScopedFogRange() {
        if (start_ == applied_.start) start_ = previous_.start;
        if (end_ == applied_.end) end_ = previous_.end;
    }

private:
    float& start_;
    float& end_;
    NativeFogRange previous_, applied_;
};

// The frame already has its chunk list. Extend the material fog only while recording its draw.
class NativeFogDrawScope {
public:
    NativeFogDrawScope(LevelRendererPlayer& player, float drawLimit) noexcept
        : player_(player), drawLimit_(drawLimit), previous_(std::exchange(current_, this)) {
        apply();
    }

    NativeFogDrawScope(const NativeFogDrawScope&) = delete;
    NativeFogDrawScope& operator=(const NativeFogDrawScope&) = delete;

    ~NativeFogDrawScope() {
        restore();
        current_ = previous_;
    }

    static NativeFogDrawScope* forPlayer(const LevelRendererPlayer& player) noexcept {
        return current_ && &current_->player_ == &player ? current_ : nullptr;
    }

    void apply() noexcept {
        if (!isAirCamera(player_)) return;
        const float nativeBlocks = player_.mRenderDistance;
        if (!std::isfinite(nativeBlocks) || nativeBlocks <= 0.0F) return;
        const float relativeLimit = drawLimit_ / nativeBlocks;
        const auto extend = [&](auto& scope, float& start, float& end, bool relative) {
            if (const auto range = fogBeyondNativeView({start, end}, relative ? relativeLimit : drawLimit_))
                scope.emplace(start, end, *range);
        };

        auto& fog = *player_.mCurrentDistanceFog;
        auto& shader = *player_.mFogControl;
        extend(distance_, fog.mStart, fog.mEnd,
               fog.mType == FogDistanceSetting::DistanceType::Render && fog.mEnd <= 2.0F);
        extend(base_, player_.mBaseFogStart, player_.mBaseFogEnd, player_.mBaseFogEnd <= 2.0F);
        extend(shader_, shader.x, shader.y, shader.y <= 2.0F);
    }

    void restore() noexcept {
        shader_.reset();
        base_.reset();
        distance_.reset();
    }

private:
    static inline thread_local NativeFogDrawScope* current_{};
    LevelRendererPlayer& player_;
    float drawLimit_;
    NativeFogDrawScope* previous_;
    std::optional<ScopedFogRange> distance_, base_, shader_;
};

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
    ChunkState lightState{ChunkState::Unloaded};
    bool fullySampled{};
    std::chrono::steady_clock::time_point verifyAt{};
};

struct LiveScan {
    std::chrono::steady_clock::time_point warmUntil{};
    std::size_t visibilityCursor{};
    std::int64_t epoch{};
    lod_engine::ChunkCoord center{};
    int radius{};
    std::vector<lod_engine::ChunkCoord> spiral;
    std::size_t cursor{}, section{};
    bool verifiedColumn{};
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
    float onRenderLevel(const LevelRenderer& renderer, const FrameRenderObject& frame) noexcept;
    void onSetupCamera(probe::SampleStamp stamp, const LevelRendererPlayer& player, float argument) noexcept;
    void onSetupFog(LevelRendererPlayer& player, float intensity) noexcept;
    void onWillChangeDimension() noexcept;
    void onAreaChanged(BlockSource& source, const BlockPos& min, const BlockPos& max) noexcept;
    void onSubChunkLoaded(ClientLevel& level, ChunkSource& source, LevelChunk& chunk, short y) noexcept;
    void onLeaveGame(ClientLevel& level) noexcept;
    void onResourcePacksChanged() noexcept;
    void onServerStopping(Level& level) noexcept;
    void onServerTick(Level& level, std::chrono::steady_clock::duration hostWork) noexcept {
        observe([&] {
            if (!engine_) return;
            const auto published = publishServerWorld(level);
            const auto epoch = liveEpoch_.load();
            std::vector<ChunkPos> candidates;
            bool scanAvailable = false;
            bool retiring = false;
            bool cacheBusy = false;
            std::optional<lod_engine::AutoColumnRepair::Column> repair;
            int dim{};
            {
                std::lock_guard target(targetMutex_);
                retiring = !acceptingGeneration_ || !published || serverWorld_.load() != published;
                if (!retiring) {
                    if (epoch && generationEpoch_ == epoch && !generationServer_ && generationSavePath_ == published->savePath)
                        generationServer_ = &level;
                    cacheBusy = engine_->cacheStatus(epoch).busy();
                    const auto now = std::chrono::steady_clock::now();
                    dim = generationDimension_;
                    if (generationServer_ == &level) {
                        const std::pair center{generationCenterX_.load(std::memory_order_relaxed),
                                               generationCenterZ_.load(std::memory_order_relaxed)};
                        repair = autoRepair_.ready(now, autoRepairEnabled_ && liveEnabled_ && showLive_ &&
                            epoch && generationEpoch_ == epoch, center, radiusChunks_.load());
                        scanAvailable = sampleAvailable_ && liveEnabled_ && showLive_ && epoch &&
                            generationEpoch_ == epoch && hostWork < std::chrono::milliseconds(35) && now >= nextSampleAvailable_;
                        if (scanAvailable) nextSampleAvailable_ = now + std::chrono::milliseconds(250);
                    }
                }
            }
            if (retiring) {
                generation_.retireOnTick(level);
                return;
            }
            if (cacheBusy) {
                generation_.retireOnTick(level, true);
                return;
            }
            if (scanAvailable) {
                const ChunkPos center{generationCenterX_.load(std::memory_order_relaxed),
                                      generationCenterZ_.load(std::memory_order_relaxed)};
                candidates = generation_.sampleAvailable(level, epoch, dim, center,
                    generationSide_.load(std::memory_order_relaxed), nativeRadius_.load(std::memory_order_relaxed),
                    std::min(64u, radiusChunks_.load()));
            }
            // Storage may be resizing its mapping. Never hold the render-thread target lock here.
            if (repair) {
                const bool generated = engine_->wasGenerated(epoch,dim,{repair->first,repair->second});
                std::lock_guard target(targetMutex_);
                const auto now = std::chrono::steady_clock::now();
                const std::pair center{generationCenterX_.load(std::memory_order_relaxed),
                                       generationCenterZ_.load(std::memory_order_relaxed)};
                if (acceptingGeneration_ && generationEpoch_ == epoch && generationServer_ == &level &&
                    autoRepair_.ready(now,autoRepairEnabled_ && liveEnabled_ && showLive_,
                        center, radiusChunks_.load()) == repair) {
                    if (generated) autoRepair_.discard();
                    else if (generation_.requestColumn(&level,epoch,dim,{repair->first,repair->second}))
                        autoRepair_.accepted(now);
                }
            }
            for (const auto& pos : candidates) {
                if (engine_->wasGenerated(epoch,dim,{pos.x,pos.z})) continue;
                std::lock_guard target(targetMutex_);
                if (acceptingGeneration_ && generationEpoch_ == epoch && generationServer_ == &level &&
                    liveEpoch_ == epoch && sampleAvailable_ && liveEnabled_ && showLive_ && !engine_->cacheStatus(epoch).busy())
                    generation_.requestAvailable(level,epoch,dim,pos);
                break;
            }
            generation_.tick(level,epoch,*engine_,revision_,hostWork);
        });
    }

private:
    enum class Trigger { None, Hotkey, File, Automatic };
    enum class UpdateSkip : std::uint8_t {
        NoCallback, RenderPlayer, MainView, LocalPlayer, Leaving, InvalidCamera, NoDimension,
        Disabled, EngineRetry, OpenDeferred, OpenRejected, Exception, None
    };
    static std::string_view skipReason(UpdateSkip reason) noexcept;
    void reportObserveException(std::string_view message) noexcept;
    void refreshGameLanguage(std::chrono::steady_clock::time_point now);
    template <class Fn>
    void observe(Fn&& fn) noexcept {
        std::shared_lock lock(callbackMutex_, std::try_to_lock);
        if (!lock || !enabled_) {
            return;
        }
        try {
            fn();
        } catch (const std::exception& error) {
            reportObserveException(error.what());
        } catch (...) {
            reportObserveException("unknown exception");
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
    bool submitSection(const LevelChunk& chunk, const SubChunk& section, std::int64_t epoch,
                       std::int32_t dim, SectionReadLock& guard);
    void noteSubmittedSection(const LevelChunk& chunk, short y, std::int64_t epoch, std::uint8_t version);
    struct DeferredSection;
    void recordSectionChange(std::int64_t epoch, const ChunkPos& pos, short y, bool edit); // retryMutex_ held
    void enqueueDeferredSection(DeferredSection entry); // retryMutex_ held
    void retryChangedSections(BlockSource& source, const lod_engine::Camera& camera);

    // LeviLamina owns lifecycle calls. Keep worker joins and registrar destruction out of DLL detach.
    probe::FrameProbe* probe_{};
    probe::D3d12TopologyProbe* d3d12Probe_{};
    rd::live::D3d12RenderBridge* renderBridge_{};
    lod_engine::LodEngine* engine_{};
    ll::io::Logger* workerLogger_{}; // 启用时取得；由加载器持有，工作线程在禁用回调返回前退出。
    HookRegistrations* hooks_{};
    Config config_; // 启动期配置：控制 hook、探针和实验渲染器的安装。
    std::atomic<std::shared_ptr<Config const>> runtimeConfig_;
    bool captureEnabled() const noexcept {
        return config_.enableM0CaptureHotkey || config_.enableSubChunkProbe ||
               config_.enableD3d12TopologyProbe || config_.autoCaptureOnceAfterFrames != 0;
    }
    std::filesystem::path configPath_;
    std::atomic_bool reloadRequested_{}, liveEnabled_{};
    std::atomic<std::uint64_t> resourcePackEpoch_{1};
    std::uint64_t appliedResourcePackEpoch_{1}; // render callback only
    std::array<std::shared_ptr<const lod::NativeBlockModels>, 2> nativeModels_;
    std::atomic_bool tesseraRefreshRequested_{true};
    std::atomic_uint radiusChunks_{128};
    unsigned openedRadius_{};
    std::size_t openedStreamBudget_{};
    std::size_t openedStreamMaxNodes_{};
    bool reloadDown_{};
    std::chrono::steady_clock::time_point nextReloadPoll_{};
    std::chrono::steady_clock::time_point nextTogglePoll_{};
    std::atomic<std::int64_t> refreshScanEpoch_{};
    std::atomic<std::int64_t> missedEditEpoch_{};
    struct ServerWorld {
        const Level* owner{};
        std::uint64_t seed{};
        std::string savePath, location;
        std::filesystem::path directory;
    };
    std::shared_ptr<const ServerWorld> publishServerWorld(Level& level);
    std::mutex serverWorldMutex_;
    std::atomic<std::shared_ptr<const ServerWorld>> serverWorld_;
    std::weak_ptr<Bedrock::EnableNonOwnerReferences::ControlBlock> stoppingServer_;
    std::string liveSaveLocation_; // render callback only
    PreGeneration generation_;
    std::mutex targetMutex_;
    Level* generationServer_{};
    bool acceptingGeneration_{true}; // protected by targetMutex_
    std::string generationSavePath_;
    std::atomic<int> generationCenterX_{0}, generationCenterZ_{0};
    std::atomic<unsigned> generationSide_{0}, nativeRadius_{8};
    std::atomic_bool sampleAvailable_{};
    std::int64_t generationEpoch_{};
    int generationDimension_{};
    lod_engine::AutoColumnRepair autoRepair_; // 由 targetMutex_ 保护。
    std::atomic_bool autoRepairEnabled_{};

    std::chrono::steady_clock::time_point nextReload_{};
    std::chrono::steady_clock::time_point nextSampleAvailable_{};
    void applyRadius(unsigned radius) {
        if (radiusChunks_.exchange(radius) == radius || !engine_) return;
        const auto epoch = liveEpoch_.load();
        if (!epoch) return;
        engine_->refreshNearby(epoch, radius);
        refreshScanEpoch_.store(epoch);
    }
    void applyLiveConfig(const Config& config) {
        auto snapshot = std::make_shared<Config const>(config);
        if (renderBridge_) {
            renderBridge_->updateSettings(bridgeSettings(config));
            renderBridge_->setV2PassOptions(passSettings(config, renderBridge_->v2PassOptions()));
        }
        debugStreamMask_.store((config.debugDisableCachedPrefetch ? 1u : 0u) |
                               (config.debugDisableDemandImport ? 2u : 0u) |
                               (config.debugLegacyProjectedError ? 4u : 0u));
        applyRadius(config.lodRadiusChunks);
        liveEnabled_ = config.enableLiveLod;
        sampleAvailable_ = config.enableSingleplayerPreImport && !config.debugDisableDemandImport;
        autoRepairEnabled_ = config.experimentalAutoRepairColumns && config.enableSingleplayerPreImport && !config.debugDisableDemandImport;
        leavesMode_ = config.leavesMode;
        meshWorkers_ = config.meshWorkers;
        streamBudget_ = render::v2::nodeStreamBudgetBytes(config.quality.vramBudgetMode);
        streamMaxNodes_ = render::v2::nodeStreamMaxNodes(config.quality.vramBudgetMode);
        {
            std::lock_guard requests(pauseMutex_);
            appliedPanel_ = panelSettings(config);
            ui::panelLanguage.store(config.language, std::memory_order_relaxed);
            runtimeConfig_.store(std::move(snapshot));
        }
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
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free &&
                  std::atomic<std::int64_t>::is_always_lock_free && std::atomic<UpdateSkip>::is_always_lock_free);
    std::atomic<std::uint64_t> missingPlayerFrames_{}, missingMainViewFrames_{}, openWorldFailures_{};
    std::atomic<UpdateSkip> lastUpdateSkipReason_{UpdateSkip::NoCallback};
    std::atomic<std::int64_t> lastRenderCallbackMs_{}, nextObserveLogMs_{};
    std::chrono::steady_clock::time_point nextLanguageRefresh_{};
    std::int64_t lastFailedSessionEpoch_{};
    bool tesseraAvailable_{};
    std::atomic<std::uint64_t> nextSampleFrame_{};
    std::atomic_flag sampling_ = ATOMIC_FLAG_INIT;
    std::atomic<std::uint64_t> revision_{};
    std::atomic<const ClientLevel*> liveLevel_{};
    std::atomic<std::weak_ptr<Bedrock::EnableNonOwnerReferences::ControlBlock>> leavingWorld_;
    std::atomic<std::int64_t> liveEpoch_{};
    std::atomic<std::int32_t> liveDimension_{};
    bool liveTransparentLeaves_{true};
    std::uint64_t liveTesseraRevision_{};
    std::uint64_t polledTesseraRevision_{};
    std::uint64_t tesseraRevisionStable_{};
    bool tesseraRevisionInit_{};
    std::chrono::steady_clock::time_point nextTesseraPoll_{};
    std::atomic_bool showLive_{true};
    std::atomic_uint debugStreamMask_{};
    bool toggleDown_{};
    std::chrono::steady_clock::time_point nextToggle_{};
    std::mutex historyMutex_;
    std::int64_t pendingHistoryEpoch_{};
    decltype(LiveScan::sampled) pendingHistory_;
    LiveScan scan_;
    struct DeferredSectionKey {
        std::int64_t epoch;
        lod_engine::ChunkCoord chunk;
        short y;
        bool operator==(const DeferredSectionKey&) const = default;
    };
    struct DeferredSectionHash {
        std::size_t operator()(const DeferredSectionKey& key) const noexcept {
            return lod_engine::ChunkCoordHash{}(key.chunk) ^ (std::hash<std::int64_t>{}(key.epoch) << 1U)
                ^ (std::hash<short>{}(key.y) << 2U);
        }
    };
    struct DeferredSection {
        DeferredSectionKey key;
        unsigned attempts;
        std::uint64_t readyFrame;
        bool edit;
    };
    struct DeferredQueue {
        std::deque<DeferredSection> entries;
        std::unordered_set<DeferredSectionKey, DeferredSectionHash> keys;
    };
    std::mutex retryMutex_;
    DeferredQueue retryEdits_, retryLoads_;
    std::int64_t dirtyScanEpoch_{};
    std::unordered_map<lod_engine::ChunkCoord, std::bitset<256>, lod_engine::ChunkCoordHash> dirtyScan_;
    std::jthread statusThread_;
    struct PauseRequest { ui::PauseMenuAction action; nlohmann::json changes; std::int64_t epoch; };
    std::mutex pauseMutex_;
    std::condition_variable_any pauseWake_;
    ui::PanelSettings appliedPanel_;
    std::int64_t queuedMaintenanceEpoch_{}, rejectedMaintenanceEpoch_{}; // guarded by pauseMutex_
    lod_engine::CacheState queuedMaintenanceState_{}; // guarded by pauseMutex_
    std::atomic<ui::LeavesMode> leavesMode_{ui::LeavesMode::Follow};
    std::atomic_uint meshWorkers_{2};
    std::atomic_size_t streamBudget_{render::v2::nodeStreamBudgetBytes(render::v2::VramBudgetMode::Auto)};
    std::atomic_size_t streamMaxNodes_{render::v2::nodeStreamMaxNodes(render::v2::VramBudgetMode::Auto)};
    std::optional<PauseRequest> pauseRequest_;
    std::optional<ui::PauseMenuDebugOptions> pauseDebugRequest_;
    bool pauseMenuInstalled_{}, loadingHudInstalled_{};
    std::atomic<std::shared_ptr<std::string const>> menuDiagnostics_;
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
    const float drawFogLimit = HorizonMod::instance().onRenderLevel(*this, frame);
    const auto player = mLevelRendererPlayer;
    if (player && drawFogLimit > 0.0F && !NativeFogDrawScope::forPlayer(*player)) {
        NativeFogDrawScope fog(*player, drawFogLimit);
        origin(screen, frame);
    } else {
        origin(screen, frame);
    }
    ui::pollPauseMenuHotkey(mClientInstance);
}

std::atomic_uint terrainBuildTraceCount{};

LL_TYPE_INSTANCE_HOOK(NativeTerrainBuildTrace, ll::memory::HookPriority::Highest, RenderChunkBuilder,
                      &RenderChunkBuilder::build, void, RenderChunkGeometry& geometry, bool transparentLeaves,
                      BakedBlockLightType lightingType, bool forExport,
                      const mce::framebuilder::FrameLightingModelCapabilities& lightingCapabilities) {
    probe::HookActivity activity;
    const auto sample = terrainBuildTraceCount.fetch_add(1, std::memory_order_relaxed);
    if (sample < 16 && !forExport) {
        const auto& position = *geometry.mPosition;
        if (const auto mod = ll::mod::NativeMod::current()) {
            mod->getLogger().info("LLLayerRidge terrain build sample={} pos=({},{},{}) version={}",
                sample, position.x, position.y, position.z, static_cast<unsigned>(geometry.mBuildVersionNumber));
        }
    }
    origin(geometry, transparentLeaves, lightingType, forExport, lightingCapabilities);
}

LL_TYPE_INSTANCE_HOOK(ResourcePacksChangedHook, ll::memory::HookPriority::Normal, MinecraftGame,
                      &MinecraftGame::_onActiveResourcePacksChanged, void, ResourcePackManager& packs, bool fullVanilla)
{
    probe::HookActivity activity;
    origin(packs, fullVanilla);
    HorizonMod::instance().onResourcePacksChanged();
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
    auto* drawFog = NativeFogDrawScope::forPlayer(*this);
    if (drawFog) drawFog->restore();
    restoreNativeDistanceFog(*this);
    origin(screen, skyIntensityOverride);
    HorizonMod::instance().onSetupFog(*this, skyIntensityOverride);
    if (drawFog) drawFog->apply();
}

LL_TYPE_INSTANCE_HOOK(DimensionHook, ll::memory::HookPriority::Normal, LevelRendererPlayer,
                      &LevelRendererPlayer::$onWillChangeDimension, void, Player& player) {
    probe::HookActivity activity;
    if (auto* drawFog = NativeFogDrawScope::forPlayer(*this)) drawFog->restore();
    restoreNativeDistanceFog(*this);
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

LL_TYPE_INSTANCE_HOOK(ServerStoppingHook, ll::memory::HookPriority::Normal, ServerInstance,
                      &ServerInstance::leaveGameSync, void) {
    probe::HookActivity activity;
    if (auto* minecraft = mMinecraft.get()) {
        if (auto* level = minecraft->getLevel()) HorizonMod::instance().onServerStopping(*level);
    }
    origin();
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
    template<class Hook> void add(std::string_view name) {
        if (std::ranges::find(installed, &Hook::unhook) != installed.end()) return;
        const auto code = Hook::hook(true);
        if (code != 0) throw std::runtime_error(std::format("Game hook {} failed (error={})", name, code));
        installed.push_back(&Hook::unhook);
    }
    void install(bool capture, bool sample, bool live, bool traceTerrain) {
        installed.reserve(10);
        if (traceTerrain) {
            terrainBuildTraceCount.store(0, std::memory_order_relaxed);
            add<NativeTerrainBuildTrace>("RenderChunkBuilder::build");
        }
        add<RenderLevelHook>("LevelRenderer::renderLevel");
        add<SetupFogHook>("LevelRendererPlayer::setupFog");
        add<DimensionHook>("LevelRendererPlayer::onWillChangeDimension");
        add<ResourcePacksChangedHook>("MinecraftGame::_onActiveResourcePacksChanged");
        if (capture) add<SetupCameraHook>("LevelRendererPlayer::setupCamera");
        if (sample) add<AreaChangedHook>("RenderChunkCoordinator::onAreaChanged");
        if (live) {
            add<SubChunkLoadedHook>("ClientLevel::onSubChunkLoaded");
            add<LeaveGameHook>("ClientLevel::startLeaveGame");
            add<ServerTickHook>("ServerLevel::_subTick");
            add<ServerStoppingHook>("ServerInstance::leaveGameSync");
        }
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
            mod->getLogger().warn("LLLayerRidge: using default settings for this launch: {}", e.what());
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
            }, [mod](std::string_view message) { mod->getLogger().error("LLLayerRidge GPU capture: {}", message); });
        }
        if (config_.enableLodBridge) {
            renderBridge_ = new rd::live::D3d12RenderBridge;
            const auto settings = bridgeSettings(config_);
            renderBridge_->start({
                .hook = [](void* target, void* detour, void** origin, bool suspendThreads) {
                    return ll::memory::hook(target, detour, origin, ll::memory::HookPriority::Low, suspendThreads);
                },
                .unhook = [](void* target, void* detour, bool suspendThreads) {
                    return ll::memory::unhook(target, detour, suspendThreads);
                },
                .detachWhenIdle = &detachWhenIdle,
            }, settings, [mod](std::string_view message) {
                if (message.starts_with("Arke provider host state:")) mod->getLogger().info("LLLayerRidge LOD bridge: {}", message);
                else mod->getLogger().error("LLLayerRidge LOD bridge: {}", message);
            });
            applyLiveConfig(config_);
        }
        return true;
    } catch (const std::exception& error) {
        if (renderBridge_ && renderBridge_->stop()) delete std::exchange(renderBridge_, nullptr);
        if (d3d12Probe_ && d3d12Probe_->stop()) delete std::exchange(d3d12Probe_, nullptr);
        mod->getLogger().error("LLLayerRidge configuration failed: {}", error.what());
        return false;
    }
}

bool HorizonMod::enable() noexcept {
    const auto mod = ll::mod::NativeMod::current();
    if (!mod || probe_ == nullptr) {
        return false;
    }
    auto& logger = mod->getLogger();
    workerLogger_ = &logger;
    try {
        nextLanguageRefresh_ = {};
        refreshGameLanguage(std::chrono::steady_clock::now());
        tesseraRefreshRequested_ = true;
        missingPlayerFrames_ = missingMainViewFrames_ = openWorldFailures_ = 0;
        lastUpdateSkipReason_ = UpdateSkip::NoCallback;
        lastRenderCallbackMs_ = nextObserveLogMs_ = 0;
        lastFailedSessionEpoch_ = 0;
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
        {
            std::lock_guard lock(retryMutex_);
            retryEdits_ = {};
            retryLoads_ = {};
            missedEditEpoch_ = 0;
        }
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
                if ((name == "Tessera" || name == "tessera") &&
                    (event == ModEvent::Load || event == ModEvent::Enable)) {
                    tesseraRefreshRequested_.store(true, std::memory_order_release);
                }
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
        if (captureEnabled()) {
            probe_->start(triggerFile_, sampleLimit, [&logger](std::string_view message) {
                logger.error("LLLayerRidge capture: {}", message);
            });
        }
        if (renderBridge_ && config_.pocMode == "off") {
            renderBridge_->setV2Enabled(true);
            engine_ = new lod_engine::LodEngine(
                [bridge = renderBridge_](auto epochValue, auto changes) {
                    return bridge->enqueueTileUpdates(epochValue, std::move(changes));
                }, [&logger](std::string_view error) { logger.error("LLLayerRidge: {}", error); },
                horizon::setCurrentThreadBelowNormal);
        }
        if (engine_ && renderBridge_) {
            pauseMenuInstalled_ = ui::installPauseMenu({
                []() -> std::optional<ui::PauseMenuSnapshot> {
                    auto& self = HorizonMod::instance();
                    std::shared_lock lock(self.callbackMutex_, std::try_to_lock);
                    if (!lock || !self.enabled_ || !self.renderBridge_) return std::nullopt;
                    // 全局设置不依赖远景会话；关闭远景后仍可从暂停页重新启用。
                    const auto cfg = self.runtimeConfig_.load();
                    std::lock_guard requests(self.pauseMutex_);
                    auto panel = self.appliedPanel_;
                    panel.enabled = self.liveEnabled_.load();
                    panel.radius = self.radiusChunks_.load();
                    const auto epoch = self.liveEpoch_.load();
                    auto cache = self.engine_->cacheStatus(epoch);
                    if (epoch && self.queuedMaintenanceEpoch_ == epoch) cache.state = self.queuedMaintenanceState_;
                    return ui::PauseMenuSnapshot{panel, self.generation_.progress(), epoch,
                        {cfg->debugLegacyProjectedError, cfg->debugDisableCachedPrefetch, cfg->debugDisableDemandImport,
                         cfg->hudDetails, cfg->hudLoading, cfg->hudTiming, cfg->hudMemory, cfg->hudRender, cfg->hudSlowRefresh},
                        cache, panel.enabled && self.showLive_ ? self.renderBridge_->matchedRenderMode(epoch) : std::nullopt,
                        epoch != 0 && self.rejectedMaintenanceEpoch_ == epoch, self.menuDiagnostics_.load()};
                },
                [](ui::PauseMenuAction action, const ui::PanelSettings& initial, const ui::PanelSettings& draft, std::int64_t epoch) {
                    auto& self = HorizonMod::instance();
                    std::shared_lock lock(self.callbackMutex_, std::try_to_lock);
                    if (!lock || !self.enabled_) return false;
                    if (action != ui::PauseMenuAction::Apply && (!epoch || epoch != self.liveEpoch_.load())) return false;
                    std::lock_guard requests(self.pauseMutex_);
                    if (self.pauseRequest_ || (epoch && self.queuedMaintenanceEpoch_ == epoch)) return false;
                    if (action == ui::PauseMenuAction::RebuildCoarse || action == ui::PauseMenuAction::ClearDimension) {
                        if (self.engine_->cacheStatus(epoch).busy() || self.generation_.pipelineProgress()) return false;
                        self.queuedMaintenanceEpoch_ = epoch;
                        self.queuedMaintenanceState_ = action == ui::PauseMenuAction::ClearDimension ?
                            lod_engine::CacheState::Clearing : lod_engine::CacheState::Rebuilding;
                        self.rejectedMaintenanceEpoch_ = 0;
                    }
                    self.pauseRequest_ = PauseRequest{action, action == ui::PauseMenuAction::Apply ? panelChanges(initial, draft) : nlohmann::json{}, epoch};
                    self.pauseWake_.notify_one();
                    return true;
                },
                [](const ui::PauseMenuDebugOptions& options) {
                    auto& self = HorizonMod::instance();
                    std::shared_lock lock(self.callbackMutex_, std::try_to_lock);
                    if (!lock || !self.enabled_) return false;
                    std::lock_guard requests(self.pauseMutex_);
                    if (self.pauseDebugRequest_) return false;
                    self.pauseDebugRequest_ = options;
                    self.pauseWake_.notify_one();
                    return true;
                },
            });
            if (!pauseMenuInstalled_) logger.warn("LLLayerRidge: native pause settings unavailable");
            loadingHudInstalled_ = ui::installLoadingHud();
            if (!loadingHudInstalled_) logger.warn("LLLayerRidge: loading HUD unavailable");
        }
        if (engine_ || d3d12Probe_ || renderBridge_) {
            statusThread_ = std::jthread([this, &logger](std::stop_token stop) {
                horizon::setCurrentThreadBelowNormal();
                bool shown = true;
                unsigned ticks = 0;
                std::shared_ptr<std::string const> hudDetail;
                std::shared_ptr<Config const> hudConfig;
                std::int64_t hudEpoch{};
                ui::Language hudLanguage{ui::Language::English};
                auto lastHudSample = std::chrono::steady_clock::time_point{};
                std::optional<std::chrono::steady_clock::time_point> zeroEpochSince;
                bool warnedZeroEpoch = false;
                while (!stop.stop_requested()) {
                    std::optional<PauseRequest> action;
                    std::optional<ui::PauseMenuDebugOptions> debug;
                    {
                        std::unique_lock requests(pauseMutex_);
                        pauseWake_.wait_for(requests, stop, std::chrono::milliseconds(250),
                                            [&] { return pauseRequest_.has_value() || pauseDebugRequest_.has_value(); });
                        if (stop.stop_requested()) break;
                        action = std::exchange(pauseRequest_, std::nullopt);
                        debug = std::exchange(pauseDebugRequest_, std::nullopt);
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (debug) {
                        try {
                            saveLodSettings(configPath_, {
                                {"debugLegacyProjectedError", debug->debugLegacyProjectedError},
                                {"debugDisableCachedPrefetch", debug->debugDisableCachedPrefetch},
                                {"debugDisableDemandImport", debug->debugDisableDemandImport},
                                {"hudDetails", debug->hudDetails}, {"hudLoading", debug->hudLoading},
                                {"hudTiming", debug->hudTiming}, {"hudMemory", debug->hudMemory},
                                {"hudRender", debug->hudRender}, {"hudSlowRefresh", debug->hudSlowRefresh}});
                            applyLiveConfig(loadConfig(configPath_, true));
                            logger.info("LLLayerRidge debug applied: legacyError={} disablePrefetch={} disableDemand={}; streaming changes require world re-entry",
                                debug->debugLegacyProjectedError,
                                debug->debugDisableCachedPrefetch, debug->debugDisableDemandImport);
                        } catch (const std::exception& e) {
                            logger.error("LLLayerRidge debug settings save failed: {}", e.what());
                        }
                    }
                    // 显式诊断请求：只在当前单人世界提交一列，不改玩家位置。
                    if (engine_ && config_.traceLodStreaming && config_.debugWatchedLodNode) {
                        const auto request = captureDir_.parent_path() / "request_lod_column";
                        std::error_code ec;
                        if (std::filesystem::is_regular_file(request, ec) &&
                            std::filesystem::file_size(request, ec) <= 64 && !ec) {
                            int x{}, z{};
                            std::ifstream input(request);
                            const bool valid = (input >> x >> z) && (input >> std::ws).eof();
                            input.close();
                            if (std::filesystem::remove(request, ec) && !ec) {
                                std::lock_guard target(targetMutex_);
                                const auto epoch = liveEpoch_.load();
                                const auto dx = std::abs(static_cast<std::int64_t>(x) - generationCenterX_.load(std::memory_order_relaxed));
                                const auto dz = std::abs(static_cast<std::int64_t>(z) - generationCenterZ_.load(std::memory_order_relaxed));
                                const bool accepted = valid && acceptingGeneration_ && epoch && generationEpoch_ == epoch &&
                                    std::max(dx, dz) <= radiusChunks_.load() && !engine_->cacheStatus(epoch).busy() && generation_.requestColumn(
                                        generationServer_, epoch, generationDimension_, ChunkPos{x,z});
                                logger.info("LLLayerRidge diagnostic column request ({},{}) epoch={} accepted={}", x,z,epoch,accepted);
                            }
                        }
                    }
                    if (action && (action->action == ui::PauseMenuAction::Apply ||
                                   (action->epoch && action->epoch == liveEpoch_.load()))) {
                        if (action->action == ui::PauseMenuAction::RebuildCoarse || action->action == ui::PauseMenuAction::ClearDimension) {
                            std::lock_guard target(targetMutex_);
                            const auto epoch = action->epoch;
                            const auto op = action->action == ui::PauseMenuAction::RebuildCoarse ?
                                lod_engine::CacheAction::RebuildCoarse : lod_engine::CacheAction::ClearDimension;
                            const bool accepted = acceptingGeneration_ && generationEpoch_ == epoch &&
                                liveEpoch_ == epoch && !generation_.pipelineProgress() && engine_->requestCacheMaintenance(epoch, op);
                            std::lock_guard requests(pauseMutex_);
                            queuedMaintenanceEpoch_ = 0;
                            rejectedMaintenanceEpoch_ = accepted ? 0 : epoch;
                            continue;
                        }
                        if (action->action == ui::PauseMenuAction::Stop) {
                            std::lock_guard target(targetMutex_);
                            if (acceptingGeneration_ && generationEpoch_ == action->epoch &&
                                liveEpoch_.load() == action->epoch) {
                                autoRepair_.stop(std::chrono::steady_clock::now());
                                generation_.cancel();
                            }
                            continue;
                        }
                        const bool generate = action->action == ui::PauseMenuAction::Generate;
                        try {
                            if (!generate) {
                                saveLodSettings(configPath_, action->changes);
                                const auto next = loadConfig(configPath_, true);
                                applyLiveConfig(next);
                                logger.info("LLLayerRidge applied panel settings: {}", panelValues(panelSettings(next)).dump());
                            } else {
                                std::lock_guard target(targetMutex_);
                                const auto epoch = liveEpoch_.load();
                                if (acceptingGeneration_ && generationEpoch_ == epoch && epoch == action->epoch && !engine_->cacheStatus(epoch).busy()) {
                                    engine_->refreshNearby(epoch, radiusChunks_.load());
                                    refreshScanEpoch_.store(epoch);
                                    const ChunkPos center{generationCenterX_.load(std::memory_order_relaxed),
                                                          generationCenterZ_.load(std::memory_order_relaxed)};
                                    generation_.request(generationServer_, epoch, generationDimension_,
                                        center, radiusChunks_.load(), generationSide_.load(std::memory_order_relaxed));
                                }
                            }
                        } catch (const std::exception& e) {
                            logger.error("LLLayerRidge pause settings save failed: {}", e.what());
                        }
                    }
                    if (reloadRequested_.exchange(false)) {
                        try {
                            const auto next = loadConfig(configPath_, true);
                            applyLiveConfig(next);

                            logger.info("LLLayerRidge reloaded config: {}", panelValues(panelSettings(next)).dump());
                            logger.info("LLLayerRidge GPU debug: debugDisableMeshShaders={} lodHiZ={}",
                                        next.debugDisableMeshShaders, next.lodHiZ);
                        } catch (const std::exception& e) {
                            logger.error("LLLayerRidge config reload failed: {}", e.what());
                        }
                    }
                    if (renderBridge_) {
                        if (auto capture = renderBridge_->takeClassicClearCapture()) {
                            try {
                                const auto name = std::format("classic-clear-{}-{}-{}", GetCurrentProcessId(),
                                    capture->camera.qpc, capture->fence);
                                const auto path = captureDir_ / (name + ".bin");
                                const auto temporary = captureDir_ / (name + ".tmp");
                                nlohmann::json header{{"format", "classic-clear-u8-v3"},
                                    {"colorRgbaBytes", capture->compositedRgba.size()},
                                    {"lodDepthBytes", capture->lodDepth.size() * sizeof(float)},
                                    {"fence", capture->fence}, {"worldEpoch", capture->camera.worldEpoch},
                                    {"depthCameraQpc", capture->camera.qpc}, {"eye", capture->camera.cameraPosDouble},
                                    {"view", capture->camera.view}, {"projection", capture->camera.proj},
                                    {"lodProjection", capture->lodProjection}, {"width", capture->width},
                                    {"height", capture->height}};
                                if (const auto& s = capture->selection) {
                                    header["selection"] = {{"fence", s->submissionFence},
                                        {"worldEpoch", s->worldEpoch}, {"depthCameraQpc", s->depthCameraQpc},
                                        {"drawnNodes", s->drawnNodes}, {"selectedNodesByLod", s->selectedNodesByLod}};
                                    if (s->watchedNode) header["selection"]["watchedNode"] = {
                                        {"key", *s->watchedNode}, {"resident", s->watchedResident},
                                        {"selected", s->watchedSelected}, {"skipReason", s->watchedSkipReason},
                                        {"childMasks", s->watchedChildMasks}};
                                }
                                std::ofstream out(temporary, std::ios::binary);
                                out.exceptions(std::ios::failbit | std::ios::badbit);
                                out << header.dump() << '\n';
                                out.write(reinterpret_cast<const char*>(capture->counts.data()),
                                    static_cast<std::streamsize>(capture->counts.size()));
                                if (!capture->lodDepth.empty())
                                    out.write(reinterpret_cast<const char*>(capture->lodDepth.data()),
                                        static_cast<std::streamsize>(capture->lodDepth.size() * sizeof(float)));
                                if (!capture->compositedRgba.empty())
                                    out.write(reinterpret_cast<const char*>(capture->compositedRgba.data()),
                                        static_cast<std::streamsize>(capture->compositedRgba.size()));
                                out.close();
                                std::filesystem::rename(temporary, path);
                                logger.info("LLLayerRidge Classic depth sample: {}", utf8Path(path));
                            } catch (const std::exception& e) {
                                logger.warn("LLLayerRidge Classic depth sample unavailable: {}", e.what());
                            }
                        }
                    }
                    if (captureDiagnostics_.exchange(false)) {
                        if (d3d12Probe_) logger.info("LLLayerRidge GPU probe capture diag: {}", d3d12Probe_->diagnostics());
                        if (renderBridge_) {
                            const auto bridge = renderBridge_->diagnostics();
                            logger.info("LLLayerRidge LOD bridge capture diag: pocMode={} | {}", config_.pocMode, bridge);
                            if (engine_) {
                                const auto stats = engine_->stats();
                                logger.info("LLLayerRidge capture diag: storedTiles={} importedLod0={} "
                                    "activeGpuTiles={} loadedChunks={} | {}", stats.storedTiles, stats.importedTiles,
                                    renderBridge_->uploadedV2NodeCount(), stats.loadedChunks, bridge);
                            }
                        }
                    }
                    if (!engine_) continue;
                    const auto current = showLive_.load();
                    if (current != shown) {
                        shown = current;
                        logger.info("LLLayerRidge LOD display {}", shown ? "enabled" : "disabled");
                    }
                    const auto stats = engine_->stats();
                    const auto epoch = liveEpoch_.load();
                    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                    const auto lastRenderMs = lastRenderCallbackMs_.load(std::memory_order_relaxed);
                    if (stats.worldEpoch == 0 && liveEnabled_ && lastRenderMs != 0 && nowMs - lastRenderMs <= 1500) {
                        if (!zeroEpochSince) zeroEpochSince = now;
                        if (!warnedZeroEpoch && now - *zeroEpochSince > std::chrono::seconds(10)) {
                            warnedZeroEpoch = true;
                            logger.warn("LLLayerRidge worldEpoch=0 for over 10s with active world rendering callbacks: "
                                        "missingPlayerFrames={} missingMainViewFrames={} openWorldFailures={} "
                                        "lastUpdateSkipReason={} adapterEpoch={} failedWorldEpoch={}",
                                missingPlayerFrames_.load(std::memory_order_relaxed),
                                missingMainViewFrames_.load(std::memory_order_relaxed),
                                openWorldFailures_.load(std::memory_order_relaxed),
                                skipReason(lastUpdateSkipReason_.load(std::memory_order_relaxed)),
                                epoch, stats.failedWorldEpoch);
                        }
                    } else {
                        zeroEpochSince.reset();
                        warnedZeroEpoch = false;
                    }
                    auto const sample = render::v2::detail::completedGeometry.exchange({});
                    if (sample.path != render::v2::detail::GeometryPath::None && sample.epoch == epoch) {
                        logger.info("LLLayerRidge GPU 已完成绘制: path={} epoch={} fence={} drawnNodes={}",
                                    render::v2::detail::pathName(sample.path), sample.epoch, sample.fence, sample.drawnNodes);
                    }
                    const auto gen = generation_.pipelineProgress();
                    const bool currentGen = gen && epoch != 0 && gen->epoch == epoch;
                    const bool menuDetail = ui::settingsDiagnosticsVisible();
                    if (loadingHudInstalled_ || menuDetail) {
                        const bool active = epoch != 0 && liveEnabled_.load() && current;
                        const bool currentStats = active && stats.worldEpoch == epoch;
                        std::optional<std::size_t> drawnNodes;
                        const auto cfg = runtimeConfig_.load();
                        const bool detail = loadingHudInstalled_ && active && cfg->hudDetails &&
                            cfg->loadingHudPosition != ui::LoadingHudPosition::Off;
                        const auto progress = (active || (menuDetail && currentGen)) ? generation_.progress() : ui::GenerationProgress{};
                        const bool bootstrapping = active && (!currentStats || stats.activeTiles == 0);
                        if (loadingHudInstalled_ && active && currentGen) {
                            const auto draw = renderBridge_->v2FrameStats();
                            if (draw.worldEpoch == epoch && draw.submissionFence) drawnNodes = draw.drawnNodes;
                        }
                        const auto language = ui::effectiveLanguage(cfg->language);
                        const bool collectDetails = detail || (menuDetail && epoch != 0);
                        if (!collectDetails) hudDetail.reset();
                        else if (!hudDetail || hudEpoch != epoch || hudConfig != cfg || hudLanguage != language ||
                                 now - lastHudSample >=
                                 std::chrono::milliseconds(cfg->hudSlowRefresh ? 1000 : 250)) {
                            try {
                                HudMetrics metrics{.epoch = epoch, .engine = stats, .generation = progress,
                                                   .bootstrapping = bootstrapping};
                                if (currentGen) metrics.submittedColumns = gen->submitted;
                                if (cfg->hudLoading || cfg->hudMemory) metrics.cache = engine_->cacheStatus(epoch);
                                if (cfg->hudTiming || cfg->hudRender) metrics.gpu = renderBridge_->v2FrameStats();
                                if (cfg->hudLoading || cfg->hudTiming) metrics.upload = renderBridge_->hudUploadStats();
                                if (cfg->hudMemory) {
                                    metrics.pool = renderBridge_->v2MegaBufferStats();
                                    metrics.budget = renderBridge_->v2Budget();
                                    PROCESS_MEMORY_COUNTERS_EX memory{};
                                    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                        reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
                                        metrics.processWorkingSet = memory.WorkingSetSize;
                                        metrics.processPrivate = memory.PrivateUsage;
                                    }
                                }
                                hudDetail = formatHudDetails(*cfg, metrics, language);
                                lastHudSample = now;
                                hudEpoch = epoch;
                                hudLanguage = language;
                                hudConfig = cfg;
                            } catch (const std::exception&) { hudDetail.reset(); }
                        }
                        if (liveEpoch_.load() == epoch) {
                            if (menuDetail) menuDiagnostics_.store(hudDetail);
                            if (loadingHudInstalled_) ui::publishLoadingHud({cfg->loadingHudPosition, language, active,
                                bootstrapping, currentStats ? stats.activeTiles : 0, currentStats ? stats.queuedSnapshots : 0,
                                progress, drawnNodes, detail ? hudDetail : nullptr});
                        }
                    }
                    if (!menuDetail) menuDiagnostics_.store(nullptr);
                    if (++ticks % 8 == 0) {
                        if (currentGen) {
                            DWORD foreground{};
                            GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
                            const auto ageMs = gen->serverTicks ? std::max<std::int64_t>(0,
                                std::chrono::duration_cast<std::chrono::milliseconds>(now - gen->lastServerTick).count()) : -1;
                            logger.info("3LR pregen pipeline epoch={} focus={} hostTicks={} hostTickAgeMs={} submittedOrReused={} committedOrReused={} streamActiveNodes={} uploadedNodes={} snapshotQueue={}",
                                epoch, foreground == GetCurrentProcessId(), gen->serverTicks, ageMs,
                                gen->submitted, gen->committed, stats.worldEpoch == epoch ? stats.activeTiles : 0,
                                renderBridge_->uploadedV2NodeCount(), stats.worldEpoch == epoch ? stats.queuedSnapshots : 0);
                        }
                    }
                    if (ticks % 40 == 0 && stats.worldEpoch != 0) {
                        logger.info("LLLayerRidge epoch={} storedTiles={} importedLod0={} queueDepth={} "
                            "droppedSnapshots={} activeGpuTiles={}", stats.worldEpoch, stats.storedTiles,
                            stats.importedTiles, stats.queuedSnapshots, stats.droppedSnapshots,
                            renderBridge_->uploadedV2NodeCount());
                        // 复用流送诊断开关，固定机位可取选层证据，不依赖热键或抓帧。
                        if (config_.traceLodStreaming) {
                            logger.info("LLLayerRidge streaming frame diag: {}", renderBridge_->diagnostics());
                        }
                    }
                }
            });
        }
        {
            std::unique_lock lock(callbackMutex_);
            if (!hooks_) hooks_ = new HookRegistrations;
            hooks_->install(captureEnabled(), (captureEnabled() && sampleLimit != 0) || engine_, engine_ != nullptr, config_.traceNativeTerrainBuild);
            enabled_ = true;
        }

        std::lock_guard lock(environmentMutex_);
        auto hotkey = config_.hotkeyVk == VK_F8 ? std::string("F8") : std::to_string(config_.hotkeyVk);
        if (!config_.enableM0CaptureHotkey) hotkey += "(disabled; enableM0CaptureHotkey=false)";
        logger.info("LLLayerRidge " HORIZON_VERSION " | LeviLamina {} client | Arke installed={} enabled={} DLL={} version={} | "
                    "hotkey={} | topologyProbe={} | captures={} | trigger={}",
                    ll::getLoaderVersion().to_string(), environment_.arkeInstalled, environment_.arkeEnabled, environment_.arkeDllLoaded,
                    environment_.arkeVersion, hotkey,
                    d3d12Probe_ != nullptr, utf8Path(captureDir_), utf8Path(triggerFile_));
        logger.info("LLLayerRidge GPU debug: debugDisableMeshShaders={} lodHiZ={}",
                    config_.debugDisableMeshShaders, config_.lodHiZ);
        if (d3d12Probe_) {
            logger.info("LLLayerRidge GPU probe enable diag: {}", d3d12Probe_->diagnostics());
        }
        if (renderBridge_) {
            logger.info("LLLayerRidge LOD bridge enable diag: pocMode={} | {}", config_.pocMode, renderBridge_->diagnostics());
        }
        return true;
    } catch (const std::exception& error) {
        disable();
        logger.error("LLLayerRidge enable failed: {}", error.what());
        return false;
    }
}

bool HorizonMod::disable() noexcept {
    {
        std::lock_guard target(targetMutex_);
        acceptingGeneration_ = false;
    }
    generation_.clear();
    for (unsigned tries = 0; !generation_.retired(); ++tries) {
        if (tries == 100) {
            std::lock_guard target(targetMutex_);
            acceptingGeneration_ = true;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (pauseMenuInstalled_) {
        static_cast<void>(ui::uninstallPauseMenu());
        pauseMenuInstalled_ = false;
    }
    if (statusThread_.joinable()) {
        statusThread_.request_stop();
        statusThread_.join();
    }
    if (loadingHudInstalled_) {
        ui::publishLoadingHud({});
        static_cast<void>(ui::uninstallLoadingHud());
        loadingHudInstalled_ = false;
    }
    {
        std::lock_guard requests(pauseMutex_);
        pauseRequest_.reset();
        pauseDebugRequest_.reset();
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
    clearSnapshotPool();
    tessera_bridge::reset();
    serverWorld_.store({});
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
    const bool pauseReleased = ui::uninstallPauseMenu();
    const bool hudReleased = ui::uninstallLoadingHud();
    if (!pauseReleased || !hudReleased) return false;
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
    bool arke = false;
    bool arkeReady = false;
    {
        std::lock_guard lock(environmentMutex_);
        updateEnvironment(environment_, name, event);
        probe_->setEnvironment(environment_);
        arke = name == "arke";
        arkeReady = environment_.arkeEnabled && environment_.arkeDllLoaded;
    }
    if (!arke || !renderBridge_) return;
    if (!arkeReady) {
        renderBridge_->disconnectArke();
        return;
    }
    if (renderBridge_->connectArke() && workerLogger_)
        workerLogger_->info("LLLayerRidge: Arke draws distant terrain with the shader pack");
}

std::optional<probe::SampleStamp> HorizonMod::setupCameraStamp() noexcept {
    std::shared_lock lock(callbackMutex_, std::try_to_lock);
    if (!lock || !enabled_ || !captureEnabled()) {
        return std::nullopt;
    }
    return probe::stamp(probe_->worldEpoch());
}

std::string_view HorizonMod::skipReason(UpdateSkip reason) noexcept {
    switch (reason) {
    case UpdateSkip::NoCallback: return "no render callback";
    case UpdateSkip::RenderPlayer: return "missing renderer player";
    case UpdateSkip::MainView: return "missing main view";
    case UpdateSkip::LocalPlayer: return "missing local player";
    case UpdateSkip::Leaving: return "world is closing";
    case UpdateSkip::InvalidCamera: return "invalid camera position";
    case UpdateSkip::NoDimension: return "dimension unavailable";
    case UpdateSkip::Disabled: return "live LOD disabled";
    case UpdateSkip::EngineRetry: return "worker failed, waiting to retry";
    case UpdateSkip::OpenDeferred: return "world open retry deferred";
    case UpdateSkip::OpenRejected: return "world open rejected";
    case UpdateSkip::Exception: return "render callback exception";
    case UpdateSkip::None: return "world update accepted";
    }
    return "unknown";
}

void HorizonMod::reportObserveException(std::string_view message) noexcept {
    probe_->recordDrop();
    const auto now = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    auto next = nextObserveLogMs_.load(std::memory_order_relaxed);
    if (ms >= next && nextObserveLogMs_.compare_exchange_strong(next, ms + 30'000, std::memory_order_relaxed)) {
        try {
            if (workerLogger_) workerLogger_->error("LLLayerRidge hook observation failed: {}", message);
        } catch (...) {
            // Logging from an exception handler must not escape into the host.
        }
    }
}

void HorizonMod::refreshGameLanguage(std::chrono::steady_clock::time_point now) {
    if (now < nextLanguageRefresh_) return;
    nextLanguageRefresh_ = now + std::chrono::milliseconds(1500);
    const auto language = getI18n().getCurrentLanguage().get();
    if (language) ui::updateGameLanguage(language->mCode.get());
}

float HorizonMod::onRenderLevel(const LevelRenderer& renderer, const FrameRenderObject& frame) noexcept {
    float drawFogLimit{};
    observe([&] {
        const auto now = std::chrono::steady_clock::now();
        lastRenderCallbackMs_.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count(),
            std::memory_order_relaxed);
        lastUpdateSkipReason_.store(UpdateSkip::Exception, std::memory_order_relaxed);
        refreshGameLanguage(now);
        if (now >= nextReloadPoll_) {
            nextReloadPoll_ = now + std::chrono::milliseconds(40);
            const bool reloadDown = (GetAsyncKeyState(config_.reloadConfigHotkeyVk) & 0x8000) != 0;
            if (reloadDown && !reloadDown_ && now >= nextReload_) {
                DWORD process{};
                GetWindowThreadProcessId(GetForegroundWindow(), &process);
                if (process == GetCurrentProcessId()) {
                    nextReload_ = now + std::chrono::milliseconds(250);
                    reloadRequested_ = true;
                }
            }
            reloadDown_ = reloadDown;
        }
        probe::CameraFrameSample sample;
        sample.stamp = probe::stamp(probe_->worldEpoch());
        const auto frameSeq = ++frameSeq_;
        const bool capturing = captureEnabled();
        if (capturing) {
            sample.frameSeq = frameSeq;
            probe_->recordEvent({.stamp = sample.stamp, .event = probe::HookEvent::RenderLevel, .frameSeq = frameSeq});
            sample.clearBufferColor = copyColor(*renderer.mClearBufferColor);
        }
        if (const auto& player = renderer.mLevelRendererPlayer) {
            sample.camera = copyCamera(*player);
        }
        const auto& views = *frame.mViews;
        std::optional<probe::ViewSample> main;
        if (capturing) sample.views.reserve(views.size());
        for (const auto& view : views) {
            if (!capturing && (*view.mViewData).mIsShadowPass) continue;
            const auto copy = copyView(view);
            if (!main && !copy.isShadowPass) {
                main = copy;
                if (!capturing) break;
                sample.mainViewIndex = sample.views.size();
            }
            if (capturing) sample.views.push_back(copy);
        }
        if (!sample.camera) missingPlayerFrames_.fetch_add(1, std::memory_order_relaxed);
        if (!main) missingMainViewFrames_.fetch_add(1, std::memory_order_relaxed);
        if (!sample.camera || !main) lastUpdateSkipReason_.store(
            !sample.camera ? UpdateSkip::RenderPlayer : UpdateSkip::MainView, std::memory_order_relaxed);
        if (renderBridge_ && sample.camera && main) {
            const auto* localPlayer = renderer.mClientInstance.getLocalPlayer();
            const auto& mainView = *main;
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
            const auto skySample = [&](const probe::Float4& rgba, bool sunrise) -> std::array<float,4> {
                if (!std::ranges::all_of(rgba, [](float c) { return std::isfinite(c); }) ||
                    std::max({rgba[0], rgba[1], rgba[2]}) <= 0.002F) return {};
                return {toLin(rgba[0]), toLin(rgba[1]), toLin(rgba[2]),
                        sunrise ? std::clamp(rgba[3], 0.0F, 1.0F) : 1.0F};
            };
            cs.skyLightColor = skySample(mainView.skyZenithColor, false);
            if (cs.skyLightColor[3] == 0) cs.skyLightColor = skySample(mainView.skyColor, false);
            cs.sunriseColor = skySample(mainView.sunriseColor, true);
            cs.renderDistance = mainView.renderDistance;
            cs.inLevel = true;
            const auto graphicsMode = renderer.mClientInstance.getOptions().getGraphicsMode();
            cs.rayTraced = graphicsMode == GraphicsMode::RayTraced;
            cs.worldEpoch = sample.stamp.worldEpoch;
            cs.qpc = sample.stamp.qpc;
            const bool restricted = mainView.cameraUnderLiquid || hasSpecialFog(player);
            const auto config = runtimeConfig_.load();
            if (config && config->hideVanillaDistanceFog && localPlayer && !restricted &&
                graphicsMode < GraphicsMode::Advanced && isAirCamera(player)) {
                drawFogLimit = nativeFogDrawLimit(cs.renderDistance, cs.invProj);
            }
            if (restricted) renderBridge_->suspendDrawing();
            if (engine_) updateLiveWorld(renderer, mainView, cs);
            if (restricted) cs.drawLod = false;
            if (cs.inLevel && cs.drawLod && !restricted && liveEnabled_ && liveDimension_ == 0 &&
                cs.rain <= 0.001F && cs.rainTarget <= 0.001F) {
                cs.distanceFogAtNativeEdge = isNativeDistanceFog(player);
            }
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
        if (capturing) {
            probe_->recordFrame(std::move(sample));
            pollCapture(frameSeq, renderer, main ? std::optional(main->cameraPos) : std::nullopt);
        }
    });
    return drawFogLimit;
}

void HorizonMod::onSetupCamera(probe::SampleStamp stamp, const LevelRendererPlayer& player, float argument) noexcept {
    observe([&] {
        probe_->recordEvent({.stamp = stamp, .event = probe::HookEvent::SetupCamera,
                            .camera = copyCamera(player), .cameraSetupArgument = argument});
    });
}

void HorizonMod::onSetupFog(LevelRendererPlayer& player, float intensity) noexcept {
    observe([&] {
        // SetupFog also proves world rendering is active if RenderLevel has never arrived.
        if (!frameSeq_.load(std::memory_order_relaxed)) {
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            lastRenderCallbackMs_.store(std::chrono::duration_cast<std::chrono::milliseconds>(now).count(),
                                        std::memory_order_relaxed);
        }
        if (captureEnabled()) {
            probe_->recordEvent({.stamp = probe::stamp(probe_->worldEpoch()), .event = probe::HookEvent::SetupFog,
                                 .skyIntensityOverride = intensity, .underwaterVisionClarity = player.mUnderwaterVisionClarity});
        }
        if (hasSpecialFog(player)) {
            if (renderBridge_) renderBridge_->suspendDrawing();
            return;
        }
        const auto config = runtimeConfig_.load();
        if (!config || !config->hideVanillaDistanceFog || !isAirCamera(player)) return;
        const auto client = ll::service::getClientInstance();
        if (!client || static_cast<const IClientInstance*>(&*client) != &player.mClientInstance ||
            !client->getLocalPlayer())
            return;
        const auto& options = player.mClientInstance.getOptions();
        if (options.getGraphicsMode() >= GraphicsMode::Advanced) return;

        auto& fog = *player.mCurrentDistanceFog;
        const NativeFogRange previous{fog.mStart, fog.mEnd};
        const float configuredBlocks = 16.0F * options.getViewDistanceChunks();
        if (configuredBlocks <= 0.0F) return;
        const float renderBlocks = std::max(configuredBlocks, player.mRenderDistance);
        const bool relative = fog.mType == FogDistanceSetting::DistanceType::Render && previous.end <= 2.0F;
        const float viewLimit = relative ? 1.0F : renderBlocks;
        if (const auto range = fogBeyondNativeView(previous, viewLimit)) {
            appliedNativeFog = {&player, fog.mType, previous, *range};
            fog.mStart = range->start;
            fog.mEnd = range->end;
        }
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
    menuDiagnostics_.store(nullptr);
    ui::publishLoadingHud({});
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

void HorizonMod::onResourcePacksChanged() noexcept {
    resourcePackEpoch_.fetch_add(1, std::memory_order_release);
}

std::shared_ptr<const HorizonMod::ServerWorld> HorizonMod::publishServerWorld(Level& level) {
    const auto current = serverWorld_.load();
    if (current && current->owner == &level) return current;
    std::lock_guard world(serverWorldMutex_);
    const auto& control = static_cast<const ILevel&>(level).mControlBlock;
    if (stoppingServer_.lock() == control || !level.hasLevelStorage()) return {};
    auto next = std::make_shared<ServerWorld>();
    next->owner = &level;
    next->savePath = level.getLevelStorage().getFullPath().value;
    if (next->savePath.empty()) return {};
    next->seed = level.getLevelSeed64().mValue;
    next->directory = std::filesystem::path(std::u8string_view{
        reinterpret_cast<const char8_t*>(next->savePath.data()), next->savePath.size()});
    std::error_code ec;
    auto folder = std::filesystem::weakly_canonical(next->directory, ec);
    if (ec) folder = next->directory.lexically_normal();
    if (folder.filename() == L"db") folder = folder.parent_path();
    auto wide = folder.native();
    if (!wide.empty()) CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
    const auto path = std::filesystem::path(wide).generic_u8string();
    next->location = "save/" + std::string(path.begin(), path.end());
    serverWorld_.store(next);
    return next;
}

void HorizonMod::onServerStopping(Level& level) noexcept {
    // ServerInstance still owns the level. Cleanup uses the world and generation
    // locks independently so an in-flight tick can finish without a callback-gate dependency.
    try {
        {
            std::lock_guard world(serverWorldMutex_);
            stoppingServer_ = static_cast<const ILevel&>(level).mControlBlock;
            const auto current = serverWorld_.load();
            if (current && current->owner == &level) serverWorld_.store({});
        }
        {
            std::lock_guard target(targetMutex_);
            if (generationServer_ == &level) {
                generationServer_ = nullptr;
                generationSavePath_.clear();
                generation_.clear();
            }
        }
        generation_.stopServer(level);
    } catch (const std::exception& error) {
        observe([&] { reportObserveException(error.what()); });
    } catch (...) {
        observe([&] { reportObserveException("server shutdown"); });
    }
}

void HorizonMod::updateLiveWorld(const LevelRenderer& renderer, const probe::ViewSample& view,
                                 rd::live::CameraState& camera) {
    const auto skip = [&](UpdateSkip reason) {
        lastUpdateSkipReason_.store(reason, std::memory_order_relaxed);
        camera.inLevel = false;
    };
    if (!liveEnabled_) {
        if (liveEpoch_) {
            closeLiveWorld();
            renderBridge_->setWorldEpoch(probe_->advanceWorldEpoch());
        }
        camera.drawLod = false;
        skip(UpdateSkip::Disabled);
        return;
    }
    const auto resourcePackEpoch = resourcePackEpoch_.load(std::memory_order_acquire);
    const bool packsChanged = resourcePackEpoch != appliedResourcePackEpoch_;
    if (packsChanged) {
        appliedResourcePackEpoch_ = resourcePackEpoch;
        nativeModels_ = {};
        closeLiveWorld();
        renderBridge_->setWorldEpoch(probe_->advanceWorldEpoch());
    }
    const auto tesseraNow = std::chrono::steady_clock::now();
    if (tesseraRefreshRequested_.exchange(false, std::memory_order_acq_rel) || packsChanged) {
        tesseraAvailable_ = tessera_bridge::refreshAvailability();
        tesseraRevisionInit_ = false;
        if (!tesseraAvailable_) tesseraRevisionStable_ = 0;
    }
    if (tesseraAvailable_ && (!tesseraRevisionInit_ || tesseraNow >= nextTesseraPoll_)) {
        nextTesseraPoll_ = tesseraNow + std::chrono::milliseconds(250);
        const auto revision = tessera_bridge::revision();
        if (!tesseraRevisionInit_) {
            tesseraRevisionInit_ = true;
            polledTesseraRevision_ = revision;
            tesseraRevisionStable_ = revision;
        } else if (revision == polledTesseraRevision_) {
            if (revision != tesseraRevisionStable_ && workerLogger_) {
                workerLogger_->info("LLLayerRidge: Tessera revision {} -> {}", tesseraRevisionStable_, revision);
            }
            tesseraRevisionStable_ = revision;
        } else {
            polledTesseraRevision_ = revision;
        }
    }
    const unsigned radius = radiusChunks_.load();
    auto& level = renderer.mLevel;
    const auto* player = renderer.mClientInstance.getLocalPlayer();
    const auto leaving = leavingWorld_.load().lock();
    if (!player) {
        missingPlayerFrames_.fetch_add(1, std::memory_order_relaxed);
        skip(UpdateSkip::LocalPlayer);
        return;
    }
    if (leaving && leaving == static_cast<const ILevel&>(level).mControlBlock) {
        skip(UpdateSkip::Leaving);
        return;
    }
    if (!std::ranges::all_of(view.cameraPos, [](float value) { return std::isfinite(value) && std::abs(value) < 1.0e9F; })) {
        skip(UpdateSkip::InvalidCamera);
        return;
    }
    const auto dimId = player->getDimensionId();
    const std::int32_t dim = dimId;
    const auto epoch = probe_->worldEpoch();
    const auto dimension = level.getDimension(dimId).lock();
    if (!dimension) {
        skip(UpdateSkip::NoDimension);
        return;
    }
    auto& region = dimension->getBlockSourceFromMainChunkSource();
    const auto activeEpoch = liveEpoch_.load();
    const bool failedSession = activeEpoch && engine_->stats().failedWorldEpoch == activeEpoch;
    if (failedSession && activeEpoch != lastFailedSessionEpoch_) {
        lastFailedSessionEpoch_ = activeEpoch;
        openWorldFailures_.fetch_add(1, std::memory_order_relaxed);
    }
    if (failedSession && liveLevel_ == &level && liveDimension_ == dim) {
        const auto now = std::chrono::steady_clock::now();
        if (now < nextEngineRetry_) { skip(UpdateSkip::EngineRetry); return; }
        nextEngineRetry_ = now + std::chrono::seconds(5);
    }
    const bool reusedCache = liveEpoch_ && engine_->cacheReopenEpoch() == liveEpoch_.load();
    const auto tesseraRevision = tesseraRevisionStable_;
    const bool transparentLeaves = ui::transparentLeaves(leavesMode_.load(),
        renderer.mClientInstance.getOptions().getTransparentLeaves());
    const auto connection = renderer.mClientInstance.getGameConnectionInfo();
    const auto publishedWorld = serverWorld_.load();
    const std::uint64_t seed = level.getLevelSeed64().mValue;
    const bool local = (!connection || connection->mType == Social::ConnectionType::Local) &&
                       publishedWorld && publishedWorld->seed == seed;
    const std::string_view saveLocation = local ? std::string_view(publishedWorld->location) : std::string_view{};
    if (reusedCache || failedSession || liveLevel_ != &level || liveDimension_ != dim || liveEpoch_ != epoch ||
        liveSaveLocation_ != saveLocation || liveTransparentLeaves_ != transparentLeaves ||
        liveTesseraRevision_ != tesseraRevision) {
        if (deferredOpenEpoch_ == epoch && deferredOpenDimension_ == dim &&
            std::chrono::steady_clock::now() < retryOpenAt_) { skip(UpdateSkip::OpenDeferred); return; }
        const auto oldEpoch = liveEpoch_.load();
        const auto newEpoch = oldEpoch == epoch ? probe_->advanceWorldEpoch() : epoch;
        closeLiveWorld();
        renderBridge_->setWorldEpoch(newEpoch);
        const auto levelId = level.getLevelId();
        const auto hash = lod_engine::hashWorldIdentity(levelId, level.getLevelSeed64().mValue);
        lod_engine::WorldSessionConfig session;
        // 禁用时加载器可能持有注册表锁；被 join 的流送线程不能再查询注册表。
        if (auto* logger = workerLogger_) {
            session.log = [logger](std::string_view message) { logger->info("LLLayerRidge {}", message); };
        }
        session.worldEpoch = newEpoch;
        session.worldHash = hash;
        session.dimension = dim;
        session.transparentLeaves = transparentLeaves;
        session.tesseraRevision = tesseraRevision;
        if (tesseraAvailable_) session.tesseraVisuals = tessera_bridge::snapshot(tesseraRevision);

        // The render callback consumes only the immutable path published by the server tick.
        std::string location;
        if (local) {
            session.singleplayerWorldDir = publishedWorld->directory;
            location = publishedWorld->location;
        } else if (connection) {
            auto host = *connection->mUnresolvedUrl;
            if (host.empty()) host = *connection->mHostIpAddress;
            for (char& ch : host) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (!host.empty() && host != "0.0.0.0" && host != "::")
                location = std::format("server/{}/{}",connection->mPort,host);
        }
        session.dbPath = location.empty() ? std::filesystem::path(":memory:") :
            worldsDir_ / "v2" / std::format("{:016x}-{:016x}.mdb",hash,lod_engine::hashWorldIdentity(location,hash));
        session.sharedMeshOutputPriority = [bridge = renderBridge_, initialized = false](
            std::int64_t epoch, lod::v2::NodeKey key, std::shared_ptr<const lod::v2::NodeQuadMesh> mesh,
            std::span<const lod::v2::GpuQuadStyle> styles, const lod::ColorLut& colors, bool highPriority) mutable {
            if (!initialized) {
                bridge->resetV2StyleTable();
                bridge->setV2TextureAtlas(colors.atlas());
                bridge->setArkeBlocks(colors.blockKeys());
                initialized = true;
            }
            return bridge->deliverV2Mesh(epoch, key, std::move(mesh), styles, highPriority);
        };
        session.nodeRequests = [bridge = renderBridge_](std::int64_t epoch) {
            return bridge->takeV2RequestedChildren(epoch);
        };
        if (!location.empty()) {
            session.cacheIdentity = horizon::lod_storage::CacheIdentity{*level.getLevelData().mLevelName, location,
                static_cast<std::int64_t>(level.getLevelSeed64().mValue), static_cast<int>(level.getLevelData().getGenerator())};
        }
        // 目标缓存文件不存在时找回同一世界的旧缓存，并沿用它的 world 命名空间。
        // 旧缓存恢复默认关闭：同种子不同存档的节点 key 会被映射到错误坐标，
        // 地形会变成漂浮碎片，且每次启动都会重新踩一遍。需要时改成 true 重新编译。
        constexpr bool kRecoverCacheBySeed = false;
        if (kRecoverCacheBySeed && session.cacheIdentity) {
            std::error_code cacheEc;
            if (!std::filesystem::is_regular_file(session.dbPath, cacheEc)) {
                if (auto recovered = recoverCacheBySeed(worldsDir_ / "v2", *session.cacheIdentity, hash, dim, workerLogger_)) {
                    session.dbPath = std::move(recovered->file);
                    session.worldHash = recovered->world;
                }
            }
        }
        if (!session.singleplayerWorldDir) {
            const auto paths = renderer.mClientInstance.getMinecraftGame_DEPRECATED().getFilePathManager();
            const auto& worlds = paths->mWorlds->value;
            if (!worlds.empty()) {
                const auto* bytes = reinterpret_cast<const char8_t*>(worlds.data());
                session.clientDataDir = std::filesystem::path(std::u8string_view(bytes, worlds.size())).parent_path();
            }
        }
        session.vanillaPackDir = worldsDir_.parent_path().parent_path().parent_path().parent_path() /
            "data" / "resource_packs" / "vanilla";
        session.lodRadiusChunks = radius;
        session.enableSingleplayerPreImport = config_.enableSingleplayerPreImport;
        session.cacheCoarseMeshes = config_.cacheCoarseMeshes;
        session.traceLodStreaming = config_.traceLodStreaming;
        session.watchedLodNode = config_.debugWatchedLodNode;
        session.meshWorkers = meshWorkers_.load();
        session.nodeStreamBudgetBytes = streamBudget_.load();
        session.nodeStreamMaxNodes = streamMaxNodes_.load();
        session.dimensionCleared = [this](std::int64_t epoch) {
            std::lock_guard target(targetMutex_);
            if (epoch == generationEpoch_ && epoch == liveEpoch_) {
                generation_.clear();
                autoRepair_.reset();
                refreshScanEpoch_.store(epoch);
            }
        };
        const auto debugStream = debugStreamMask_.load();
        session.prefetchCachedChildren = !(debugStream & 1u);
        session.enableSavedDemandImport = !(debugStream & 2u);
        if (session.singleplayerWorldDir) {
            session.savedColumnsWithoutRecords = [this](auto epoch, auto dimension, auto columns) {
                if (!autoRepairEnabled_ || !liveEnabled_ || !showLive_) return;
                const auto now = std::chrono::steady_clock::now();
                std::lock_guard target(targetMutex_);
                if (!acceptingGeneration_ || !epoch || liveEpoch_.load() != epoch || generationEpoch_ != epoch ||
                    generationDimension_ != dimension || generationSavePath_.empty()) return;
                autoRepair_.offer(columns, now,
                    {generationCenterX_.load(std::memory_order_relaxed),
                     generationCenterZ_.load(std::memory_order_relaxed)},
                    radiusChunks_.load());
            };
        }
        const int first = region.getMinHeight() >> 4;
        const int last = (region.getMaxHeight() - 1) >> 4;
        if (first <= last && first >= -128 && last <= 127) {
            session.sectionRange = lod::SectionRange{static_cast<std::int16_t>(first), static_cast<std::int16_t>(last)};
        }
        const bool stairsOnly = session.hasMeshOutput();
        auto& models = nativeModels_[stairsOnly];
        if (!models) {
            models = bakeNativeBlockModels(region, BlockPos{static_cast<int>(std::floor(view.cameraPos[0])),
                static_cast<int>(std::floor(view.cameraPos[1])), static_cast<int>(std::floor(view.cameraPos[2]))},
                session.log, stairsOnly);
        }
        session.nativeModels = models;
        if (!engine_->openWorld(session)) {
            openWorldFailures_.fetch_add(1, std::memory_order_relaxed);
            deferredOpenEpoch_ = newEpoch;
            deferredOpenDimension_ = dim;
            retryOpenAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            skip(UpdateSkip::OpenRejected);
            return;
        }
        openedRadius_ = radius;
        openedStreamBudget_ = session.nodeStreamBudgetBytes;
        openedStreamMaxNodes_ = session.nodeStreamMaxNodes;
        deferredOpenEpoch_ = 0;
        liveDimension_ = dim;
        liveTransparentLeaves_ = transparentLeaves;
        liveTesseraRevision_ = tesseraRevision;
        liveSaveLocation_ = saveLocation;
        liveLevel_ = &level;
        liveEpoch_ = newEpoch;
        std::lock_guard target(targetMutex_);
        generationServer_ = nullptr;
        generationSavePath_ = local && serverWorld_.load() == publishedWorld ? publishedWorld->savePath : std::string{};
        generationEpoch_ = newEpoch;
        generationDimension_ = dim;
        autoRepair_.reset();
    }
    {
        const auto center = ChunkPos(player->getPosition());
        generationCenterX_.store(center.x, std::memory_order_relaxed);
        generationCenterZ_.store(center.z, std::memory_order_relaxed);
        nativeRadius_.store(std::isfinite(view.renderDistance)
            ? static_cast<unsigned>(std::clamp(std::ceil(view.renderDistance / 16.0F), 2.0F, 96.0F)) : 8u,
            std::memory_order_relaxed);
        const float sign = std::copysign(1.0F,camera.proj[11]);
        const float x = camera.view[2]*sign, z = camera.view[10]*sign;
        if (std::max(std::abs(x),std::abs(z)) > 0.05F)
            generationSide_.store(std::abs(x) > std::abs(z) ? (x > 0 ? 1u : 3u) : (z > 0 ? 2u : 0u),
                std::memory_order_relaxed);
    }
    const auto budget = streamBudget_.load();
    const auto maxNodes = streamMaxNodes_.load();
    if ((budget != openedStreamBudget_ || maxNodes != openedStreamMaxNodes_) &&
        engine_->setNodeStreamBudget(liveEpoch_, budget, maxNodes)) {
        openedStreamBudget_ = budget;
        openedStreamMaxNodes_ = maxNodes;
    }
    if (openedRadius_ != radius && engine_->setRadius(liveEpoch_, radius)) {
        openedRadius_ = radius;
    }
    camera.worldEpoch = liveEpoch_;
    if (camera.worldEpoch != probe_->worldEpoch()) {
        camera.inLevel = false;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextTogglePoll_) {
        nextTogglePoll_ = now + std::chrono::milliseconds(40);
        const bool down = (GetAsyncKeyState(config_.toggleLodHotkeyVk) & 0x8000) != 0;
        if (down && !toggleDown_ && now >= nextToggle_) {
            DWORD foreground{};
            GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
            if (foreground == GetCurrentProcessId()) {
                showLive_ = !showLive_.load();
                nextToggle_ = now + std::chrono::milliseconds(250);
            }
        }
        toggleDown_ = down;
    }
    camera.liveRadiusBlocks = radius * 16.0F;
    camera.displayBrightness = renderer.mClientInstance.getOptions().getGamma();
    camera.drawLod = showLive_;
    camera.animationTick = static_cast<std::uint32_t>(level.getCurrentTick().tickID);
    if (dim == 1 || dim == 2) {
        camera.skyLightColor = camera.sunriseColor = {};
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
        if (dim == 0) {
            camera.rainTarget = weather ? float(weather->mTargetRainLevel) : 0.0F;
            const auto savedRain = level.getLevelData().mRainLevel;
            camera.savedRain = std::isfinite(savedRain) ? std::clamp(savedRain, 0.0F, 1.0F) : 0.0F;
            // Zero is a valid live reading after /weather clear, even before level.dat is saved.
            camera.rain = weather && std::isfinite(weather->mRainLevel)
                ? std::clamp(float(weather->mRainLevel), 0.0F, 1.0F) : camera.savedRain;
        }
        camera.skyLightScale = std::clamp(0.042F + 0.958F * daylight * brightness, 0.042F, 1.0F);
        camera.ambientLight = dim == 0 ? 0.0085F + 0.1715F * camera.skyLightScale : 0.18F;
    }
    const auto projectionScale = std::abs(camera.proj[5]);
    const lod_engine::Camera lodCamera{camera.worldEpoch, dim, view.cameraPos[0],
        view.cameraPos[1], view.cameraPos[2], view.renderDistance,
        std::isfinite(projectionScale) ? std::round(projectionScale * 16.0F) / 16.0F : 0.0F, renderBridge_->needsContinuousSurface(),
        std::round(camera.view[2] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F,
        std::round(camera.view[10] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F,
        std::abs(camera.proj[0]) > 0.0001F ? projectionScale / std::abs(camera.proj[0]) : 1.78F,
        std::round(camera.view[6] * std::copysign(1.0F, camera.proj[11]) * 128.0F) / 128.0F,
        region.getMinHeight(), region.getMaxHeight()};
    static_cast<void>(engine_->updateCamera(lodCamera));
    if (const auto epoch = renderBridge_->takeReuploadEpoch()) engine_->reuploadVisibleTiles(epoch);
    retryChangedSections(region, lodCamera);
    scanLiveChunks(region, lodCamera);
    lastUpdateSkipReason_.store(UpdateSkip::None, std::memory_order_relaxed);
}

bool HorizonMod::submitSection(const LevelChunk& chunk, const SubChunk& section, std::int64_t epoch,
                               std::int32_t dim, SectionReadLock& guard) {
    const auto revision = ++revision_;
    auto snapshot = captureLiveSubChunk(chunk, section, guard);
    return snapshot && engine_->submitSubChunk(epoch, dim, revision, std::move(snapshot));
}

void HorizonMod::noteSubmittedSection(const LevelChunk& chunk, short y, std::int64_t epoch, std::uint8_t version) {
    const auto index = static_cast<unsigned>(y + 128);
    std::lock_guard history(historyMutex_);
    if (epoch != liveEpoch_.load()) return;
    if (pendingHistoryEpoch_ != epoch) {
        pendingHistory_.clear();
        pendingHistoryEpoch_ = epoch;
    }
    const lod_engine::ChunkCoord coord{chunk.mPosition->x, chunk.mPosition->z};
    if (pendingHistory_.size() >= 4096 && !pendingHistory_.contains(coord)) return;
    auto& copied = pendingHistory_[coord];
    if (copied.instance != &chunk) {
        copied = {};
        copied.instance = &chunk;
    }
    if (index < copied.copied.size()) {
        copied.copied.set(index);
        copied.version[index] = version;
    }
}

void HorizonMod::recordSectionChange(std::int64_t epoch, const ChunkPos& pos, short y, bool edit) {
    if (epoch != liveEpoch_.load()) return;
    const lod_engine::ChunkCoord column{pos.x, pos.z};
    if (dirtyScanEpoch_ != epoch) {
        dirtyScanEpoch_ = epoch;
        dirtyScan_.clear();
    }
    const auto section = static_cast<unsigned>(y + 128);
    if (section < 256 && (dirtyScan_.size() < 4096 || dirtyScan_.contains(column))) dirtyScan_[column].set(section);
    else if (edit) missedEditEpoch_ = epoch;
    enqueueDeferredSection({{epoch, column, y}, 12, frameSeq_.load(), edit});
}

void HorizonMod::enqueueDeferredSection(DeferredSection entry) {
    if (entry.key.epoch != liveEpoch_.load() || (!entry.edit && retryEdits_.keys.contains(entry.key))) return;
    auto& queue = entry.edit ? retryEdits_ : retryLoads_;
    if (!queue.keys.insert(entry.key).second) return;
    try {
        queue.entries.push_back(entry);
    } catch (...) {
        queue.keys.erase(entry.key);
        throw;
    }
    constexpr std::size_t capacity = 512;
    if (queue.entries.size() > capacity) {
        const auto& oldest = queue.entries.front().key;
        if (entry.edit && oldest.epoch == entry.key.epoch) missedEditEpoch_ = oldest.epoch;
        queue.keys.erase(oldest);
        queue.entries.pop_front();
    }
}

void HorizonMod::retryChangedSections(BlockSource& source, const lod_engine::Camera& camera) {
    std::array<DeferredSection, 12> work{};
    std::size_t count{};
    {
        std::unique_lock lock(retryMutex_, std::try_to_lock);
        if (!lock) return;
        const auto frame = frameSeq_.load();
        for (auto* queue : {&retryEdits_, &retryLoads_}) {
            for (auto it = queue->entries.begin(); it != queue->entries.end() && count < work.size();) {
                if (it->key.epoch == camera.epoch && it->readyFrame > frame) { ++it; continue; }
                if (it->key.epoch == camera.epoch &&
                    (it->edit || std::none_of(work.begin(), work.begin() + count,
                        [&](const auto& entry) { return entry.key == it->key; }))) {
                    work[count++] = *it;
                }
                queue->keys.erase(it->key);
                it = queue->entries.erase(it);
            }
        }
    }
    std::sort(work.begin(), work.begin() + count, [](const auto& a, const auto& b) {
        return std::tuple(a.key.chunk.x, a.key.chunk.z, !a.edit, a.key.y) <
            std::tuple(b.key.chunk.x, b.key.chunk.z, !b.edit, b.key.y);
    });
    const auto budgetUntil = std::chrono::steady_clock::now() + std::chrono::microseconds(600);
    std::optional<lod_engine::ChunkCoord> column;
    std::shared_ptr<LevelChunk> chunk;
    const auto invalidateSample = [&](const DeferredSectionKey& key) {
        if (scan_.epoch != key.epoch) return;
        const auto index = static_cast<unsigned>(key.y + 128);
        const auto found = scan_.sampled.find(key.chunk);
        if (index >= decltype(ScannedChunk::copied){}.size()) return;
        if (found != scan_.sampled.end()) {
            found->second.copied.reset(index);
            found->second.fullySampled = false;
        }
        std::lock_guard history(historyMutex_);
        if (pendingHistoryEpoch_ == key.epoch) {
            if (const auto pending = pendingHistory_.find(key.chunk); pending != pendingHistory_.end())
                pending->second.copied.reset(index);
        }
    };
    const auto deferWork = [&](const DeferredSection& entry) {
        if (std::unique_lock lock(retryMutex_, std::try_to_lock); lock) {
            enqueueDeferredSection(entry);
        } else if (entry.edit) {
            invalidateSample(entry.key);
        }
    };
    for (std::size_t i = 0; i < count; ++i) {
        if (i > 0 && std::chrono::steady_clock::now() >= budgetUntil) {
            // Keep the edit priority of items we took from the queue but had no time to sample.
            if (std::unique_lock lock(retryMutex_, std::try_to_lock); lock) {
                for (; i < count; ++i) enqueueDeferredSection(work[i]);
            } else {
                for (; i < count; ++i) if (work[i].edit) invalidateSample(work[i].key);
            }
            break;
        }
        auto& entry = work[i];
        const auto& key = entry.key;
        if (column != key.chunk) {
            column = key.chunk;
            const ChunkPos pos{key.chunk.x, key.chunk.z};
            const auto* visible = source.getChunk(pos);
            chunk = visible ? source.mChunkSource.getAvailableChunk(pos) : nullptr;
            if (chunk.get() != visible) chunk.reset();
        }
        bool contended{};
        if (auto* section = chunk ? chunk->getSubChunk(key.y) : nullptr) {
            SectionReadLock lock(*section->mWriteLock);
            if (!lock) contended = true;
            else if (section->mAbsoluteIndex == key.y) {
                const auto version = static_cast<std::uint8_t>(section->mRenderChunkTrackingVersionNumber);
                if (submitSection(*chunk, *section, camera.epoch, camera.dimension, lock)) {
                    noteSubmittedSection(*chunk, key.y, camera.epoch, version);
                    continue;
                }
            }
        }
        if (--entry.attempts != 0) {
            entry.readyFrame = frameSeq_.load() + (contended ? std::min(16u, 2u * (12 - entry.attempts)) : 1u);
            deferWork(entry);
        } else if (entry.edit) {
            invalidateSample(key);
        }
    }
}

void HorizonMod::onSubChunkLoaded(ClientLevel& level, ChunkSource&, LevelChunk& chunk, short y) noexcept {
    observe([&] {
        const auto epoch = liveEpoch_.load();
        if (!epoch || !engine_ || liveLevel_ != &level) return;
        const std::int32_t dim = chunk.mDimension.getDimensionId();
        if (dim != liveDimension_) return;
        std::lock_guard lock(retryMutex_);
        recordSectionChange(epoch, *chunk.mPosition, y, false);
    });
}

void HorizonMod::scanLiveChunks(BlockSource& source, const lod_engine::Camera& camera) {
    const lod_engine::ChunkCoord center{static_cast<int>(std::floor(camera.x / 16)),
        static_cast<int>(std::floor(camera.z / 16))};
    const auto renderDistance = std::isfinite(camera.vanillaRenderDistanceBlocks) ?
        std::clamp(camera.vanillaRenderDistanceBlocks, 32.0F, 1536.0F) : 128.0F;
    const auto radius = static_cast<int>(std::ceil(renderDistance / 16.0F));
    auto& scan = scan_;
    const bool resetHistory = refreshScanEpoch_.exchange(0) == camera.epoch;
    if (resetHistory || scan.epoch != camera.epoch) {
        scan = {};
        scan.epoch = camera.epoch;
        scan.warmUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
    const auto distance = [](auto a, auto b) { return std::max(std::abs(a.x - b.x), std::abs(a.z - b.z)); };
    auto missed = camera.epoch;
    if (missedEditEpoch_.compare_exchange_strong(missed, 0)) {
        // Camera movement can restart the list before a full lap. Recover a
        // truncated edit without resetting the current column priority.
        scan.sampled.clear();
        scan.section = 0;
    }
    const auto moved = distance(center, scan.center);
    if (scan.spiral.empty() || radius != scan.radius || moved >= 4) {
        const auto previousCenter = scan.center;
        const auto previousRadius = scan.radius;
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
        if (previousRadius && moved >= 4) {
            const auto priorityEnd = std::stable_partition(scan.spiral.begin(), scan.spiral.end(), [&](const auto& coord) {
                return distance(coord, previousCenter) > previousRadius && !scan.sampled.contains(coord);
            });
            std::stable_partition(priorityEnd, scan.spiral.end(), [&](const auto& coord) {
                const auto found = scan.sampled.find(coord);
                return found == scan.sampled.end() || !found->second.fullySampled;
            });
        }
    }
    decltype(scan.sampled) submitted;
    {
        std::lock_guard history(historyMutex_);
        if (resetHistory) pendingHistory_.clear();
        else if (pendingHistoryEpoch_ == camera.epoch) submitted.swap(pendingHistory_);
    }
    for (auto& [coord, recorded] : submitted) {
        if (distance(coord,center) > radius) continue;
        auto& history = scan.sampled[coord];
        if (history.instance != recorded.instance) history = recorded;
        else {
            for (unsigned i=0;i<recorded.version.size();++i)
                if (recorded.copied[i]) history.version[i] = recorded.version[i];
            history.copied |= recorded.copied;
        }
    }
    decltype(dirtyScan_) changed;
    {
        std::lock_guard lock(retryMutex_);
        if (dirtyScanEpoch_ == camera.epoch) changed.swap(dirtyScan_);
    }
    for (const auto& [coord, sections] : changed) {
        const auto found = scan.sampled.find(coord);
        if (found == scan.sampled.end()) continue;
        found->second.copied &= ~sections;
        found->second.fullySampled = false;
        if (scan.section && scan.spiral[scan.cursor] == coord) scan.verifiedColumn = false;
    }
    const bool trackLoaded = autoRepairEnabled_.load();
    const bool warming = std::chrono::steady_clock::now() < scan.warmUntil;
    if (trackLoaded && warming) {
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
    unsigned copied{}, inspected{}, skipped{};
    // Uniform sky/stone sections are cheap. Admit more of them during flight while
    // keeping snapshot work on the frame thread bounded for dense, lit terrain.
    const auto sampleUntil = std::chrono::steady_clock::now() + std::chrono::microseconds(1500);
    const auto hasBudget = [&] {
        return copied < 48 && inspected < 96 && skipped < 768 && std::chrono::steady_clock::now() < sampleUntil;
    };
    for (unsigned visited = 0; visited < 64 && hasBudget(); ++visited) {
        const auto coord = scan.spiral[scan.cursor];
        const ChunkPos position{coord.x, coord.z};
        const auto* visible = source.getChunk(position);
        auto chunk = visible ? source.mChunkSource.getAvailableChunk(position) : nullptr;
        if (!visible || chunk.get() != visible) {
            ++skipped;
            scan.loaded.erase(coord);
            scan.sampled.erase(coord);
        } else {
            auto& history = scan.sampled[coord];
            if (history.instance != visible) {
                history = {};
                history.instance = visible;
                scan.section = 0;
            }
            auto& sections = *chunk->mSubChunks;
            const auto lightState = chunk->mLoadState->load();
            const bool lightingReady = lightState == ChunkState::LightingFinished || lightState == ChunkState::Loaded;
            if (history.lightState != lightState) {
                const bool wasLit = history.lightState == ChunkState::LightingFinished || history.lightState == ChunkState::Loaded;
                if (!wasLit || !lightingReady) {
                    history.fullySampled = false;
                    history.copied.reset();
                    scan.section = 0;
                }
                history.lightState = lightState;
            }
            const auto now = std::chrono::steady_clock::now();
            const bool clean = !scan.section && history.fullySampled && now < history.verifyAt &&
                               history.copied.count() == sections.size();
            if (clean) {
                ++skipped;
            } else {
                if (!scan.section) {
                    scan.verifiedColumn = !sections.empty();
                    history.fullySampled = false;
                }
                while (scan.section < sections.size() && hasBudget()) {
                    auto& section = sections[scan.section++];
                    SectionReadLock lock(*section.mWriteLock);
                    if (!lock) { scan.verifiedColumn = false; ++skipped; continue; }
                    const auto index = static_cast<std::size_t>(section.mAbsoluteIndex + 128);
                    if (index >= history.copied.size()) { scan.verifiedColumn = false; ++skipped; continue; }
                    const auto version = static_cast<std::uint8_t>(section.mRenderChunkTrackingVersionNumber);
                    if (history.copied[index] && history.version[index] == version) { ++skipped; continue; }
                    ++inspected;
                    if (submitSection(*chunk, section, camera.epoch, camera.dimension, lock)) {
                        history.copied.set(index);
                        history.version[index] = version;
                        ++copied;
                    } else {
                        scan.verifiedColumn = false;
                    }
                }
                if (scan.section == sections.size()) {
                    history.fullySampled = lightingReady && scan.verifiedColumn && history.copied.count() == sections.size();
                    history.verifyAt = now + std::chrono::seconds(6);
                }
            }
            if (trackLoaded) {
                if (chunk->mLoadState->load() == ChunkState::Loaded || history.copied.any()) scan.loaded.insert(coord);
                else scan.loaded.erase(coord);
            }
            if (!clean && scan.section < sections.size()) break;
        }
        scan.section = 0;
        scan.cursor = (scan.cursor + 1) % scan.spiral.size();
        if (!scan.cursor) break;
    }
    if (!trackLoaded) scan.loaded.clear();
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

    if (const auto& player = renderer.mLevelRendererPlayer) {
        const auto& air = *player->mCurrentDistanceFog;
        const auto& control = *player->mFogControl;
        if (auto mod = ll::mod::NativeMod::current()) mod->getLogger().info(
            "LLLayerRidge capture fog type={} start={} end={} base=({},{}) control=({},{}) native={}",
            static_cast<int>(air.mType), air.mStart, air.mEnd, player->mBaseFogStart,
            player->mBaseFogEnd, control.x, control.y, player->mRenderDistance);
    }
    const auto reason = armed_ == Trigger::File ? "trigger_file" :
                        armed_ == Trigger::Hotkey ? "hotkey" : "auto_after_frames";
    std::optional<probe::FrameProbe::CompletedLodDraw> completedDraw;
    if (renderBridge_) {
        const auto draw = renderBridge_->v2FrameStats();
        if (draw.submissionFence && draw.worldEpoch == probe_->worldEpoch()) {
            completedDraw = probe::FrameProbe::CompletedLodDraw{draw.submissionFence, draw.worldEpoch,
                draw.depthCameraQpc, draw.latestCameraQpc, draw.cameraPosition, draw.drawnNodes,
                draw.selectedNodesByLod, draw.selectedKeyFingerprint, draw.watchedNode,
                draw.watchedResident, draw.watchedSelected, draw.watchedSkipReason, draw.watchedChildMasks};
        }
    }
    const auto captureId = probe_->requestCapture(reason, captureDir_, config_.enablePixTrigger, completedDraw);
    if (captureId.empty()) {
        return;
    }
    if (d3d12Probe_ && !d3d12Probe_->requestCapture(captureId, captureDir_)) pendingGpuCapture_ = captureId;
    else captureDiagnostics_ = true;
    if (armed_ == Trigger::File) {
        if (renderBridge_) renderBridge_->requestClassicClearCapture(probe_->worldEpoch());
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
                if (bottom <= top && first.x <= last.x && first.z <= last.z) {
                    std::lock_guard lock(retryMutex_);
                    unsigned visited{}, attempted{};
                    for (int z = first.z; z <= last.z && visited < 4 && attempted < 12; ++z) {
                        for (int x = first.x; x <= last.x && visited < 4 && attempted < 12; ++x) {
                            ++visited;
                            for (int y = bottom; y <= top && attempted < 12; ++y) {
                                recordSectionChange(epoch, ChunkPos{x, z}, static_cast<short>(y), true);
                                ++attempted;
                            }
                        }
                    }
                    const auto columns = std::min<std::int64_t>(5, std::int64_t(last.x) - first.x + 1) *
                                         std::min<std::int64_t>(5, std::int64_t(last.z) - first.z + 1);
                    if (visited < columns || attempted < columns * (top - bottom + 1)) missedEditEpoch_ = epoch;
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
            captureSubChunkSnapshot(*candidate.chunk, *section, dimensionValue, epoch, ++revision_, sample->snapshot, sample->stats, lock);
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
            captureSubChunkSnapshot(chunk, *subChunk, dimension, epoch, ++revision_, sample->snapshot, sample->stats, lock);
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
        pocThread_ = std::jthread([mode, dbPath, bridge, epoch, dimId, camera, renderDistance,
                                   logger = workerLogger_](std::stop_token stop) {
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
                    if (logger) {
                        logger->info("LLLayerRidge occlusion_ring enqueued {} tiles around ({:.1f}, {:.1f}, {:.1f})",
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
                    if (logger) {
                        logger->info("LLLayerRidge sqlite_preview enqueued {} tiles from {}", enqueued, dbPath);
                    }
                }
            } catch (const std::exception& e) {
                if (logger) {
                    logger->error("LLLayerRidge PoC loader failed: {}", e.what());
                }
            }
        });
    }
}

} // namespace
} // namespace horizon::mc::v26_60_9

using horizon::mc::v26_60_9::HorizonMod;

LL_REGISTER_MOD(HorizonMod, HorizonMod::instance())
