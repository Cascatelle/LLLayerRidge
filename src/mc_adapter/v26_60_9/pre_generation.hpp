#pragma once

#include "horizon/lod_engine/lod_engine.hpp"
#include "pre_generation_path.hpp"
#include "settings_state.hpp"
#include "snapshot_adapter.hpp"
#include "mc/platform/UUID.h"
#include "mc/world/level/ChunkPos.h"
#include <chrono>
#include <mutex>
#include <thread>

class Level;

namespace horizon::mc::v26_60_9 {

class PreGeneration {
public:
    void request(Level* server, std::int64_t epoch, int dimension, ChunkPos center, unsigned radius, unsigned firstSide);
    // 单列需求与显式批量生成共用宿主采样路径，不抢占正在运行的任务。
    [[nodiscard]] bool requestColumn(Level* server, std::int64_t epoch, int dimension, ChunkPos target);
    // Copy already available integrated-server columns beyond the native view without acquiring tickets.
    std::vector<ChunkPos> sampleAvailable(Level& server, std::int64_t epoch, int dimension, ChunkPos center,
                         unsigned firstSide, unsigned nativeRadius, unsigned detailRadius);
    void requestAvailable(Level& server, std::int64_t epoch, int dim, ChunkPos pos);
    void cancel();
    void clear();
    [[nodiscard]] ui::GenerationProgress progress();
    struct PipelineProgress {
        std::int64_t epoch{};
        unsigned submitted{}, committed{}, serverTicks{};
        std::chrono::steady_clock::time_point lastServerTick{};
    };
    [[nodiscard]] std::optional<PipelineProgress> pipelineProgress();
    void tick(Level& level, std::int64_t epoch, lod_engine::LodEngine& engine, std::atomic_uint64_t& revision,
              std::chrono::steady_clock::duration hostWork);
    bool retire(Level* currentServer);

private:
    struct Job;
    void release(Level* currentServer, std::int64_t expectedEpoch = 0);
    void ensureArea(Level& level, ChunkPos pos);
    std::mutex mutex_;
    std::mutex tickMutex_;
    std::atomic<std::shared_ptr<Job>> job_;
    std::int64_t scanEpoch_{};
    ChunkPos scanCenter_{};
    unsigned scanSide_{}, scanInner_{}, scanCursor_{};
    // Only the integrated server tick (or clear/retire under tickMutex_) touches the active batch.
    Level* owner_{};
    std::int64_t areaEpoch_{};
    std::thread::id serverThread_{};
    std::shared_ptr<Job> active_;
    std::optional<mce::UUID> area_;
    unsigned areaEnd_{}, next_{};
    std::shared_ptr<LevelChunk> samplingChunk_;
    std::vector<lod::SubChunkSnapshot> sections_;
    std::optional<LightNeighbors> neighbors_;
    std::uint64_t columnRevision_{};
    bool provisionalLight_{};
    unsigned idleTicks_{}, lastCommitted_{};
    std::size_t sampledHighWater_{};
    pre_generation_detail::MemoryPressureGuard memoryGuard_{};
    std::chrono::steady_clock::time_point nextMemoryCheck_{};
    std::uint64_t totalPhysBytes_{};
    const char* waitStage_{"starting"}; // 只在服务端 tick 上更新。
};
}
