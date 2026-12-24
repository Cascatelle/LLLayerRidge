#pragma once

#include "client_config.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include <format>
#include <memory>
#include <numeric>

namespace horizon::mc::v26_60_9 {

struct HudMetrics {
    std::int64_t epoch{};
    lod_engine::EngineStats engine;
    lod_engine::CacheStatus cache;
    render::v2::GpuFrameStats gpu;
    render::v2::MegaBufferStats pool;
    render::v2::BudgetFeedback budget;
    rd::live::D3d12RenderBridge::HudUploadStats upload;
    ui::GenerationProgress generation;
    std::optional<std::uint64_t> processWorkingSet, processPrivate;
    std::optional<unsigned> submittedColumns;
    bool bootstrapping{};
};

inline std::shared_ptr<std::string const> formatHudDetails(Config const& c, HudMetrics const& m,
                                                           ui::Language language) {
    auto tr = [&](char const* zh, char const* en) { return ui::localize(language, zh, en); };
    auto text = std::format("{} · #{}", tr("3LR 诊断", "3LR diagnostics"), m.epoch);
    auto const active = m.engine.worldEpoch == m.epoch;
    auto const frame = m.gpu.worldEpoch == m.epoch && m.gpu.submissionFence;
    auto const mb = [](std::uint64_t n) { return static_cast<double>(n) / (1024 * 1024); };
    if (c.hudLoading) {
        auto const phase = m.engine.failedWorldEpoch == m.epoch ? tr("会话失败", "Session failed") :
            m.cache.busy() ? tr("缓存维护", "Cache maintenance") :
            m.generation.state == ui::GenerationState::Running ? tr("真实区块预生成", "Chunk pre-generation") :
            m.bootstrapping ? tr("准备远景", "Preparing LOD") : m.engine.queuedSnapshots ?
            tr("处理区块快照", "Processing snapshots") : tr("监视流送", "Monitoring streaming");
        text += std::format("\n{}: {}", tr("状态", "Stage"), phase);
        if (active) {
            text += std::format("\n{} {} / {} {} / {} {}", tr("快照", "Queued"), m.engine.queuedSnapshots,
                tr("丢弃累计", "Dropped"), m.engine.droppedSnapshots, tr("跟踪区块", "Tracked chunks"), m.engine.loadedChunks);
            text += std::format("\n{} {} / {} {} / {} {}", tr("缓存节点", "Cached nodes"), m.engine.storedTiles,
                tr("导入", "Imported"), m.engine.importedTiles, tr("已扫描区", "Surveyed"), m.engine.scannedSectors);
            text += std::format("\n{} {} / {} {}", tr("活动页", "Active pages"), m.engine.activeTiles,
                tr("网格线程配置", "Configured mesh workers"), c.meshWorkers);
        }
        text += std::format("\n{} {} / {} {}", tr("待上传", "Pending uploads"), m.upload.pending,
            tr("待处理 GPU 反馈", "Pending GPU feedback"), m.upload.feedback);
        if (m.submittedColumns) text += std::format("\n{} {}/{} · {} {}", tr("已提交", "Submitted"), *m.submittedColumns,
            m.generation.total, tr("已提交到缓存", "Committed"), m.generation.completed);
    }
    if (c.hudTiming) {
        if (frame && m.gpu.gpuTotalMs > 0) text += std::format("\nGPU {:.2f} ms: Hi-Z {:.2f} / {} {:.2f} / {} {:.2f} / {} {:.2f}",
            m.gpu.gpuTotalMs, m.gpu.gpuHiZMs, tr("剔除", "Cull"), m.gpu.gpuSelectMs,
            tr("绘制", "Draw"), m.gpu.gpuDrawMs, tr("合成", "Composite"), m.gpu.gpuCompositeMs);
        else text += tr("\nGPU 计时: 暂无", "\nGPU timings: unavailable");
        if (m.upload.fence) text += std::format("\n{} {:.2f} ms · {:.0f} KiB · {} {}/{}", tr("上传 CPU", "Upload CPU"),
            static_cast<double>(m.upload.cpuMicros) / 1000.0, static_cast<double>(m.upload.bytes) / 1024.0,
            tr("接收/重试", "Accepted/retried"), m.upload.accepted, m.upload.retried);
        if (m.generation.total) text += std::format("\n{} {:.1f} s", tr("预生成有效耗时", "Active generation time"),
            static_cast<double>(m.generation.activeMilliseconds) / 1000.0);
        // 预生成吞吐：诊断里能直接读出"每秒钟到底提交了多少列"，不再靠感觉。
        if (m.generation.total && m.generation.activeMilliseconds >= 500) {
            const auto perSecond = static_cast<double>(m.generation.completed) * 1000.0 /
                static_cast<double>(m.generation.activeMilliseconds);
            text += std::format("\n{} {:.2f} {}/s · {} {}/{}", tr("预生成吞吐", "Pregen rate"), perSecond,
                tr("列", "cols"), tr("已提交", "submitted"), m.generation.completed, m.generation.total);
            if (m.generation.waitingForSimulation) text += tr(" · 等模拟恢复", " · waiting for simulation");
        }
    }
    if (c.hudMemory) {
        if (m.processWorkingSet && m.processPrivate) text += std::format("\n{} {:.0f} / {:.0f} MiB", tr("进程常驻 / 私有提交", "Process resident / private commit"),
            mb(*m.processWorkingSet), mb(*m.processPrivate));
        if (m.budget.localBudgetBytes) text += std::format("\n{} {:.0f}/{:.0f} MiB{}", tr("DXGI 本地显存", "DXGI local memory"),
            mb(m.budget.localUsageBytes), mb(m.budget.localBudgetBytes), m.budget.underPressure ? tr(" · 吃紧", " · pressure") : "");
        if (m.pool.capacityBytes) text += std::format("\n{} {:.1f}/{:.1f} MiB · {} {:.1f}", tr("LOD 网格池", "LOD mesh pool"),
            mb(m.pool.liveUsedBytes), mb(m.pool.capacityBytes), tr("待回收 MiB", "Pending retire MiB"), mb(m.pool.pendingRecycleBytes));
        if (active && m.cache.state != lod_engine::CacheState::NoSession) text += std::format("\n{} {:.1f} MiB · {} {}", tr("缓存文件", "Cache file"),
            mb(m.cache.fileBytes), tr("叶页", "Leaves"), m.cache.leaves);
    }
    if (c.hudRender && frame) {
        auto const quads = std::accumulate(m.gpu.drawnQuads.begin(), m.gpu.drawnQuads.end(), std::uint64_t{});
        text += std::format("\n{} {} / {} {} / {} {}", tr("候选", "Candidates"), m.gpu.candidateNodes, tr("绘制", "Drawn"),
            m.gpu.drawnNodes, tr("缺页", "Misses"), m.gpu.pageMissCount);
        text += std::format("\n{} {}/{}/{} · {} {}", tr("视锥 / LOD / Hi-Z", "Frustum / LOD / Hi-Z"), m.gpu.frustumCulled,
            m.gpu.lodSkipped, m.gpu.hiZCulled, tr("四边形", "Quads"), quads);
        text += "\nLOD 0–9:";
        for (auto n : m.gpu.selectedNodesByLod) text += std::format(" {}", n);
    }
    return std::make_shared<std::string const>(std::move(text));
}

} // namespace horizon::mc::v26_60_9
