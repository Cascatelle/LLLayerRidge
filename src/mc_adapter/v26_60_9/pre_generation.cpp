#include "pre_generation.hpp"
#include "pre_generation_path.hpp"
#include "section_read_lock.hpp"
#include "snapshot_adapter.hpp"
#include "ll/api/mod/NativeMod.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/ticking/TickingAreasManager.h"
#include <Windows.h>
#include <Psapi.h>
#include <algorithm>

namespace horizon::mc::v26_60_9 {
namespace {
using Clock = std::chrono::steady_clock;
using State = ui::GenerationState;

pre_generation_detail::SystemMemorySample sampleSystemMemory() noexcept {
    pre_generation_detail::SystemMemorySample out{};
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        out.totalPhysBytes = status.ullTotalPhys;
        out.availPhysBytes = status.ullAvailPhys;
        out.totalCommitLimitBytes = status.ullTotalPageFile;
        out.availCommitBytes = status.ullAvailPageFile;
        out.memoryLoadPercent = status.dwMemoryLoad;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        out.processPrivateBytes = pmc.PrivateUsage;
    }
    return out;
}

// 按 LOD 选择器的方环顺序遍历，每个角点只属于一条边。
ChunkPos targetAt(ChunkPos center, unsigned index, unsigned firstSide) {
    if (!index) return center;
    const auto offset = pre_generation_detail::ringOffset(pre_generation_detail::locateOnRing(index), firstSide);
    return {center.x + offset.x, center.z + offset.z};
}

Bounds chunkBounds(ChunkPos a, ChunkPos b) {
    Bounds bounds{};
    const int x0 = std::min(a.x,b.x)-3, z0 = std::min(a.z,b.z)-3;
    const int x1 = std::max(a.x,b.x)+3, z1 = std::max(a.z,b.z)+3;
    bounds.mMin = Pos{x0,0,z0};
    bounds.mMax = Pos{x1,0,z1};
    bounds.mDim = Pos{x1-x0+1,1,z1-z0+1};
    bounds.mArea = bounds.mVolume = (x1-x0+1)*(z1-z0+1);
    bounds.mSide = std::max(x1-x0+1,z1-z0+1);
    return bounds;
}
}

struct PreGeneration::Job {
    Level* server;
    std::int64_t epoch;
    int dimension;
    ChunkPos center;
    unsigned radius, total, firstSide;
    bool background{}; // 单列补洞：不占用用户可见的预生成进度
    bool existingOnly{};
    ChunkPos target(unsigned i) const { return targetAt(center,i,firstSide); }
    std::shared_ptr<std::atomic_uint> committed{std::make_shared<std::atomic_uint>(0)};
    std::atomic<State> state{State::Running};
    unsigned loggedPercent{};
    std::atomic_uint submitted{}, serverTicks{};
    std::atomic_uint64_t activeMilliseconds{};
    std::atomic<Clock::duration::rep> lastServerTick{Clock::now().time_since_epoch().count()};
    std::atomic_bool memoryPaused{false};
};

void PreGeneration::request(Level* server, std::int64_t epoch, int dimension, ChunkPos center, unsigned radius, unsigned firstSide) {
    std::lock_guard lock(mutex_);
    auto job = job_.load();
    radius = std::clamp(radius,ui::kMinRadiusChunks, ui::kMaxRadiusChunks);
    if (job && job->epoch == epoch && job->radius == radius && job->state == State::Running) return;
    if (job) {
        auto running = State::Running;
        job->state.compare_exchange_strong(running, State::Cancelled);
    }
    const unsigned width = radius * 2 + 1;
    job.reset(new Job{server, epoch, dimension, center, radius, width * width, firstSide});
    if (!epoch) job->state = State::NoWorld;
    else if (!server) job->state = State::Unavailable;
    else if (auto mod = ll::mod::NativeMod::current())
        mod->getLogger().info("LLLayerRidge Terrain generation started center=({}, {}) radius={} total={} epoch={}",
            center.x, center.z, radius, job->total, epoch);
    job_.store(std::move(job));
}

bool PreGeneration::requestColumn(Level* server, std::int64_t epoch, int dimension, ChunkPos target) {
    if (!server || epoch <= 0) return false;
    std::lock_guard lock(mutex_);
    auto job = job_.load();
    if (job && job->state == State::Running && !job->existingOnly) return false;
    job_.store(std::shared_ptr<Job>(new Job{server, epoch, dimension, target, 0, 1, 0, true}));
    return true;
}

std::vector<ChunkPos> PreGeneration::sampleAvailable(Level& server, std::int64_t epoch, int dim, ChunkPos center,
                                    unsigned side, unsigned nativeRadius, unsigned detailRadius) {
    if (nativeRadius >= detailRadius) return {};
    std::lock_guard lock(mutex_);
    auto job = job_.load();
    if (job && (!job->background || job->state == State::Running)) return {};
    // A completed manual batch retains its progress display. Native chunks inside the
    // fully visible inner ring already arrive through the client capture path.
    const unsigned inner = nativeRadius > 2 ? nativeRadius - 2 : 0;
    const unsigned start = (2 * inner + 1) * (2 * inner + 1);
    const unsigned end = (2 * detailRadius + 1) * (2 * detailRadius + 1);
    if (scanEpoch_ != epoch || scanInner_ != inner ||
        std::abs(std::int64_t{center.x} - scanCenter_.x) >= 4 ||
        std::abs(std::int64_t{center.z} - scanCenter_.z) >= 4) {
        scanEpoch_ = epoch;
        scanCenter_ = center;
        scanInner_ = inner;
        scanCursor_ = start;
    }
    auto dimension = server.getDimension(dim).lock();
    if (!dimension) return {};
    auto& source = dimension->getBlockSourceFromMainChunkSource().mChunkSource;
    // A missing chunk is just a lookup miss. No disk read or world generation is requested.
    constexpr unsigned kProbesPerScan = 8; // 每次扫描最多探测的区块数。
    std::vector<ChunkPos> candidates;
    for (unsigned probe = 0; probe < kProbesPerScan; ++probe) {
        if (scanCursor_ >= end) scanCursor_ = start;
        const auto pos = targetAt(scanCenter_, scanCursor_++, side);
        const auto chunk = source.getExistingChunk(pos);
        if (!chunk) continue;
        const auto state = chunk->mLoadState->load();
        if (state != ChunkState::Loaded && state != ChunkState::LightingFinished && state != ChunkState::NeedsLighting) continue;
        if (candidates.empty()) candidates.reserve(kProbesPerScan);
        candidates.push_back(pos);
    }
    return candidates;
}

void PreGeneration::requestAvailable(Level& server, std::int64_t epoch, int dim, ChunkPos pos) {
    std::lock_guard lock(mutex_);
    auto job = job_.load();
    if (job && (!job->background || job->state == State::Running)) return;
    job_.store(std::shared_ptr<Job>(new Job{&server,epoch,dim,pos,0,1,0,true,true}));
}

void PreGeneration::cancel() {
    std::lock_guard lock(mutex_);
    auto job = job_.load();
    auto running = State::Running;
    if (job) job->state.compare_exchange_strong(running,State::Cancelled);
}
void PreGeneration::clear() {
    {
        std::lock_guard lock(mutex_);
        auto job = job_.load();
        if (job) job->state = State::Cancelled;
        job_.store(nullptr);
        scanEpoch_ = 0;
    }
    // Immediately drop LevelChunk references so integrated server shutdown never leaves dangling chunks.
    std::lock_guard tickLock(tickMutex_);
    sections_.clear();
    neighbors_.reset();
    samplingChunk_.reset();
    active_.reset();
}
ui::GenerationProgress PreGeneration::progress() {
    const auto job = job_.load();
    if (!job) return {};
    // 单列补洞只写日志；面板和 HUD 继续显示用户自己的批量任务状态。
    if (job->background) return {};
    const auto state = job->state.load();
    const auto lastTick = Clock::time_point{Clock::duration{job->lastServerTick.load()}};
    return {state, job->committed->load(), job->total, job->radius,
            state == State::Running &&
                (job->memoryPaused.load(std::memory_order_relaxed) ||
                 Clock::now() - lastTick >= std::chrono::seconds(2)),
            false, job->activeMilliseconds.load()};
}

std::optional<PreGeneration::PipelineProgress> PreGeneration::pipelineProgress() {
    const auto job = job_.load();
    if (!job || job->state != State::Running) return std::nullopt;
    return PipelineProgress{job->epoch, job->submitted.load(), job->committed->load(),
        job->serverTicks.load(), Clock::time_point{Clock::duration{job->lastServerTick.load()}}};
}

void PreGeneration::release(Level* level, std::int64_t expectedEpoch) {
    if (level && level == owner_ && area_ && (expectedEpoch == 0 || areaEpoch_ == expectedEpoch)) {
        level->getTickingAreasMgr().removeScopedAreas({*area_});
    }
    area_.reset();
    areaEpoch_ = 0;
    sections_.clear();
    neighbors_.reset();
    samplingChunk_.reset();
    if (active_) active_->memoryPaused.store(false, std::memory_order_relaxed);
    memoryGuard_.reset();
    nextMemoryCheck_ = {};
    active_.reset();
    owner_ = nullptr;
}

bool PreGeneration::retire(Level* currentServer) {
    std::lock_guard tickLock(tickMutex_);
    if (currentServer && currentServer == owner_ && area_ && serverThread_ != std::this_thread::get_id()) return false;
    release(currentServer);
    return true;
}

void PreGeneration::ensureArea(Level& level, ChunkPos pos) {
    if (active_->existingOnly) {
        active_->state = State::Cancelled;
        return;
    }
    // The native manager can return a valid pending ticket before activation.
    // Retry only after 10 seconds of server ticks without terrain or commit progress.
    if (area_ && (!idleTicks_ || idleTicks_ % 200 != 0)) return;
    auto& manager = level.getTickingAreasMgr();
    if (area_) {
        manager.removeScopedAreas({*area_});
        area_.reset();
    }
    if (idleTicks_ > 1 && idleTicks_ % 20 != 0) return;
    const unsigned maxTicketColumns = pre_generation_detail::recommendedTicketColumns(totalPhysBytes_);
    const auto run = pre_generation_detail::ticketRun(next_, active_->total, active_->firstSide, maxTicketColumns);
    areaEnd_ = run.end;
    const ChunkPos last{active_->center.x + run.last.x, active_->center.z + run.last.z};
    const auto bounds = chunkBounds(pos, last);
    const auto id = mce::UUID::random();
    const auto ticket = manager.addTransientScopedArea(active_->dimension,"LLLayerRidge",id.a,id,bounds);
    if (static_cast<bool>(*ticket.mUuid)) {
        area_ = *ticket.mUuid;
        areaEpoch_ = active_->epoch;
    }
}

void PreGeneration::tick(Level& level, std::int64_t epoch, lod_engine::LodEngine& engine, std::atomic_uint64_t& revision,
                         Clock::duration hostWork) {
    std::lock_guard tickLock(tickMutex_);
    const auto job = job_.load();
    if ((active_ || area_) && (owner_ != &level || job != active_ || !job || job->state != State::Running || job->epoch != epoch))
        release(&level, epoch);
    if (!job || job->server != &level || job->epoch != epoch || job->state != State::Running) return;
    const auto now = Clock::now();
    const auto previous = job->lastServerTick.exchange(now.time_since_epoch().count());
    const auto gap = now - Clock::time_point{Clock::duration{previous}};
    if (job->serverTicks++ && gap < std::chrono::seconds(2))
        job->activeMilliseconds += std::chrono::duration_cast<std::chrono::milliseconds>(gap).count();
    if (engine.stats().failedWorldEpoch == epoch) {
        auto running = State::Running;
        job->state.compare_exchange_strong(running,State::Failed);
        release(&level);
        return;
    }
    if (!active_) {
        if (!job->existingOnly) {
            if (auto mod = ll::mod::NativeMod::current())
                mod->getLogger().info("LLLayerRidge Terrain generation attached to integrated server");
        }
        active_ = job;
        owner_ = &level;
        serverThread_ = std::this_thread::get_id();
        next_ = areaEnd_ = 0;
        idleTicks_ = lastCommitted_ = 0;
        sampledHighWater_ = 0;
        memoryGuard_.reset();
        nextMemoryCheck_ = {};
        waitStage_ = "starting";
    }
    if (!job->existingOnly && !job->background && now >= nextMemoryCheck_) {
        nextMemoryCheck_ = now + std::chrono::milliseconds(500);
        const auto mem = sampleSystemMemory();
        if (mem.totalPhysBytes > 0) totalPhysBytes_ = mem.totalPhysBytes;
        const bool wasPaused = memoryGuard_.paused();
        const bool nowPaused = memoryGuard_.update(mem);
        job->memoryPaused.store(nowPaused, std::memory_order_relaxed);
        if (nowPaused != wasPaused) {
            if (auto mod = ll::mod::NativeMod::current()) {
                const auto availMiB = mem.availPhysBytes >> 20;
                const auto physMiB = mem.totalPhysBytes >> 20;
                const auto commitMiB = mem.totalCommitLimitBytes >= mem.availCommitBytes
                    ? ((mem.totalCommitLimitBytes - mem.availCommitBytes) >> 20) : 0ULL;
                const auto procMiB = mem.processPrivateBytes >> 20;
                if (nowPaused) {
                    mod->getLogger().warn(
                        "LLLayerRidge Terrain generation paused for memory pressure: load={}% avail={} MiB commit={} MiB phys={} MiB proc={} MiB",
                        mem.memoryLoadPercent, availMiB, commitMiB, physMiB, procMiB);
                } else {
                    mod->getLogger().info(
                        "LLLayerRidge Terrain generation resumed after memory recovery: load={}% avail={} MiB commit={} MiB proc={} MiB",
                        mem.memoryLoadPercent, availMiB, commitMiB, procMiB);
                    idleTicks_ = 0;
                }
            }
        }
    }
    if (memoryGuard_.paused()) {
        if (area_) {
            level.getTickingAreasMgr().removeScopedAreas({*area_});
            area_.reset();
        }
        sections_.clear();
        neighbors_.reset();
        samplingChunk_.reset();
        waitStage_ = "memory-pressure";
        return;
    }
    // 发布本 tick 已交付的列数，包括从回执复用的列。
    struct PublishSubmitted {
        Job& job;
        const unsigned& next;
        ~PublishSubmitted() { job.submitted.store(next); }
    } publishSubmitted{*job, next_};
    const unsigned done = job->committed->load();
    const unsigned pct = static_cast<unsigned>(std::uint64_t{done} * 100 / job->total);
    if (!job->existingOnly && pct / 10 > job->loggedPercent / 10) {
        job->loggedPercent = pct;
        if (auto mod = ll::mod::NativeMod::current()) mod->getLogger().info("LLLayerRidge Terrain generation committed {}/{} ({}%)", done,job->total,pct);
    }
    if (done != lastCommitted_) { lastCommitted_ = done; idleTicks_ = 0; }
    auto running = State::Running;
    if (done == job->total) {
        job->state.compare_exchange_strong(running,State::Complete);
        release(&level);
        return;
    }
    using namespace std::chrono_literals;
    if (hostWork >= 35ms) {
        waitStage_ = "host-tick-budget";
        return;
    }
    if (job->existingOnly && idleTicks_ >= 40 && !next_) {
        job->state.compare_exchange_strong(running,State::Cancelled);
        release(&level);
        return;
    }
    if (++idleTicks_ > 2400) {
        job->state.compare_exchange_strong(running,State::Failed);
        if (auto mod = ll::mod::NativeMod::current()) mod->getLogger().error("LLLayerRidge Terrain generation stalled chunk=({}, {}) submitted={} committed={} sections={}",
            job->target(next_).x,job->target(next_).z,next_,done,sections_.size());
        if (auto mod = ll::mod::NativeMod::current())
            mod->getLogger().info("3LR pregen last wait stage={} ticket={}", waitStage_, area_.has_value());
        release(&level);
        return;
    }
    auto dimension = level.getDimension(job->dimension).lock();
    if (!dimension) { waitStage_ = "dimension"; return; }
    auto& region = dimension->getBlockSourceFromMainChunkSource();
    auto& source = region.mChunkSource;
    const int ymin = region.getMinHeight() >> 4, ymax = (region.getMaxHeight()-1) >> 4;
    const auto budget = std::min(35ms - hostWork, Clock::duration{12ms});
    const auto until = Clock::now() + budget;
    const auto canSubmit = [&] { return next_ < job->total && next_ - job->committed->load() < 48; };
    while (canSubmit() && Clock::now() < until) {
        const ChunkPos pos = job->target(next_);
        if (area_ && next_ >= areaEnd_) {
            level.getTickingAreasMgr().removeScopedAreas({*area_});
            area_.reset();
        }
        if (sections_.empty() && engine.wasGenerated(epoch,job->dimension,{pos.x,pos.z})) {
            sampledHighWater_ = 0;
            ++next_;
            ++*job->committed;
            idleTicks_ = 0;
            continue;
        }
        // Integrated servers can leave distant, fully decorated terrain at NeedsLighting until
        // a player requests it. Avoid sampling the lighting worker while it owns the column.
        auto chunk = source.getExistingChunk(pos);
        const auto state = chunk ? chunk->mLoadState->load() : ChunkState::Unloaded;
        if (samplingChunk_ && (samplingChunk_ != chunk || (state != ChunkState::Loaded &&
                state != ChunkState::LightingFinished && state != ChunkState::NeedsLighting))) {
            sections_.clear();
            neighbors_.reset();
            samplingChunk_.reset();
        }
        if (state != ChunkState::NeedsLighting && state != ChunkState::LightingFinished && state != ChunkState::Loaded) {
            waitStage_ = "chunk-not-ready";
            ensureArea(level,pos);
            return;
        }
        if (!sections_.empty() && !provisionalLight_ && state == ChunkState::NeedsLighting) {
            sections_.clear();
            neighbors_.reset();
        }
        if (sections_.empty()) {
            samplingChunk_ = chunk;
            columnRevision_ = ++revision;
            provisionalLight_ = state == ChunkState::NeedsLighting;
            sections_.reserve(ymax-ymin+1);
        }
        const bool lit = !provisionalLight_;
        if (lit && !neighbors_) neighbors_ = lightNeighbors(source,pos);
        const LightNeighbors emptyNeighbors{};
        for (int y = ymin + static_cast<int>(sections_.size()); y <= ymax; ++y) {
            if (Clock::now() >= until) { waitStage_ = "sampling-budget"; return; }
            auto& out = sections_.emplace_back();
            auto* sub = chunk->getSubChunk(static_cast<short>(y));
            if (sub) {
                bool incomplete = false;
                {
                  SectionReadLock guard(*sub->mWriteLock);
                  if (!guard) { waitStage_ = "section-lock"; sections_.pop_back(); return; }
                  if (sub->mBlocksReadPtr[0]) {
                    SubChunkCopyStats stats;
                    captureSubChunkSnapshot(*chunk,*sub,job->dimension,epoch,columnRevision_,out,stats,guard,
                        neighbors_ ? *neighbors_ : emptyNeighbors,lit);
                    if (stats.borderLightContended) { waitStage_ = "border-light-lock"; sections_.pop_back(); return; }
                    incomplete = !stats.initialized || out.isPlaceholder || stats.unknownBlocks;
                    if (!incomplete) {
                        // 重复采同一列的前几节不算有进展。
                        if (sections_.size() > sampledHighWater_) {
                            sampledHighWater_ = sections_.size();
                            idleTicks_ = 0;
                        }
                        continue;
                    }
                  }
                }
                if (incomplete) { waitStage_ = "section-incomplete"; sections_.pop_back(); ensureArea(level,pos); return; }
            }
            // Fully loaded server columns may omit uniform empty sections.
            out.chunkX = pos.x; out.chunkZ = pos.z; out.sectionY = static_cast<std::int16_t>(y);
            out.mainLayer.fill(lod::kAirMaterialId);
        }
        if (!engine.submitGeneratedColumn(epoch,job->dimension,columnRevision_,sections_,job->committed,provisionalLight_,job->radius == 0)) {
            waitStage_ = "submit-backpressure";
            return;
        }
        sampledHighWater_ = 0;
        sections_.clear();
        neighbors_.reset();
        samplingChunk_.reset();
        ++next_;
        idleTicks_ = 0;
    }
    waitStage_ = canSubmit() ? "sampling-budget" : "commit-window";
}
}
