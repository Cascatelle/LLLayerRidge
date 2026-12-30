#pragma once

#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace horizon::rd::live {

// Thread-safe handoff queue between CPU/game/worker threads and the D3D12 render thread
// for LLLayerRidge 2.0 32^3 voxel nodes, style/atlas snapshots, and GPU feedback.
// Lock order contract: callers may hold D3d12RenderBridge::Impl::gate before locking this
// queue, and this queue NEVER acquires external locks or invokes user callbacks.
class V2TransferQueue {
public:
    static constexpr std::size_t kPendingNodes = 4096;
    static constexpr std::size_t kRemovalHeadroom = 1024;
    static constexpr std::size_t kMaxPendingBytes = 96u << 20; // 96 MiB cap on queued mesh uploads
    static constexpr std::size_t kDefaultUploadsPerFrame = 32;
    static constexpr std::size_t kDefaultChangesPerFrame = 128;
    static constexpr std::uint64_t kDefaultUploadBytesPerFrame = 2ULL * 1024ULL * 1024ULL;
    static constexpr std::size_t kMaxFeedbackRequests = 512;

    struct UploadLimits { std::size_t meshes; std::uint64_t bytes; };

    static constexpr UploadLimits uploadLimits(render::v2::UploadBudgetMode mode, bool scopedBurst = false) {
        using enum render::v2::UploadBudgetMode;
        if (scopedBurst) {
            switch (mode) {
            case Smooth: return {128, 8ULL * 1024 * 1024};
            case Fast: return {384, 24ULL * 1024 * 1024};
            default: return {256, 16ULL * 1024 * 1024};
            }
        }
        switch (mode) {
        case Smooth: return {12, 768ULL * 1024};
        case Fast: return {64, 4ULL * 1024 * 1024};
        default: return {kDefaultUploadsPerFrame, kDefaultUploadBytesPerFrame};
        }
    }

    struct UploadFrameStats {
        std::uint64_t submissionFence{}, recordedBytes{}, cpuMicros{};
        std::size_t acceptedNodes{}, retriedNodes{};
    };

    struct DrainBatch {
        std::int64_t epoch{};
        std::uint64_t generation{};
        std::shared_ptr<const std::vector<lod::v2::GpuQuadStyle>> updatedStyles;
        std::size_t updatedStyleBase{};
        std::shared_ptr<const std::vector<lod::v2::GpuQuadStyle>> updatedStyleDelta;
        std::uint64_t styleRevision{};
        bool hasUpdatedAtlas{};
        std::shared_ptr<const lod::FaceTextureAtlas> updatedAtlas;
        std::uint64_t atlasRevision{};
        render::v2::V2PassOptions passOptions{};
        std::vector<V2NodeUpdate> updates;
        std::vector<lod::v2::NodeKey> acceptedKeys;
    };

    struct HudUploadSnapshot {
        UploadFrameStats frame{};
        std::size_t pendingCount{};
        std::size_t pendingFeedbackCount{};
    };

    void setActive(bool active) {
        {
            std::lock_guard lock(mutex_);
            active_ = active;
            if (!active_) {
                clearPendingLocked(false);
            }
        }
        spaceCv_.notify_all();
    }

    void setFailed(bool failed) {
        {
            std::lock_guard lock(mutex_);
            failed_ = failed;
            if (failed_) {
                clearPendingLocked(false);
            }
        }
        spaceCv_.notify_all();
    }

    void setEnabled(bool enabled) noexcept {
        enabled_.store(enabled, std::memory_order_release);
    }

    [[nodiscard]] bool enabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }

    void setEpoch(std::int64_t epoch) {
        if (epochAtomic_.load(std::memory_order_acquire) == epoch) return;
        {
            std::lock_guard lock(mutex_);
            if (epoch_ == epoch) return;
            epoch_ = epoch;
            epochAtomic_.store(epoch, std::memory_order_release);
            clearPendingLocked(true);
        }
        spaceCv_.notify_all();
    }

    void clearNodes(std::int64_t epoch) {
        {
            std::lock_guard lock(mutex_);
            if (epoch != epoch_) return;
            clearPendingLocked(true);
        }
        spaceCv_.notify_all();
    }

    void setStyleTable(const lod::v2::QuadStyleTable& table, std::size_t unchangedPrefix = 0) {
        std::lock_guard lock(mutex_);
        const auto entries = table.entries();
        if (!styleNeedsFullSnapshot_ && unchangedPrefix == fullStyles_.size() && unchangedPrefix <= entries.size()) {
            const auto added = entries.subspan(unchangedPrefix);
            fullStyles_.insert(fullStyles_.end(), added.begin(), added.end());
            pendingStyleDelta_.insert(pendingStyleDelta_.end(), added.begin(), added.end());
        } else {
            fullStyles_.assign(entries.begin(), entries.end());
            pendingStyleDelta_.clear();
            styleNeedsFullSnapshot_ = true;
        }
        ++styleRevision_;
    }

    void setTextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas) {
        std::lock_guard lock(mutex_);
        atlas_ = std::move(atlas);
        ++atlasRevision_;
    }

    void setPassOptions(render::v2::V2PassOptions options) {
        std::lock_guard lock(mutex_);
        passOptions_ = options;
    }

    [[nodiscard]] render::v2::V2PassOptions passOptions() const {
        std::lock_guard lock(mutex_);
        return passOptions_;
    }

    // Blocking producer enqueue with stop_token backpressure. Rejects stale epochs or inactive bridge.
    [[nodiscard]] bool enqueueNode(std::int64_t epoch, lod::v2::NodeQuadMesh mesh, std::stop_token stop = {}) {
        const auto key = mesh.key;
        const std::size_t bytes = estimateMeshBytes(mesh, 0);
        std::unique_lock lock(mutex_);
        spaceCv_.wait(lock, stop, [&] {
            return !active_ || failed_ || epoch != epoch_ ||
                   (pendingCount_ < kPendingNodes &&
                    (pendingBytes_ == 0 || pendingBytes_ + bytes <= kMaxPendingBytes)) ||
                   findTrailingSingleLocked(key) != nullptr;
        });
        if (stop.stop_requested()) return false;
        return queueSingleLocked(epoch, {key, std::move(mesh)});
    }

    [[nodiscard]] bool tryEnqueueNode(std::int64_t epoch, lod::v2::NodeQuadMesh mesh) {
        const auto key = mesh.key;
        std::lock_guard lock(mutex_);
        return queueSingleLocked(epoch, {key, std::move(mesh)});
    }

    [[nodiscard]] bool tryEnqueueUpdate(std::int64_t epoch, V2NodeUpdate update, bool highPriority = false) {
        std::lock_guard lock(mutex_);
        return highPriority ? queueExpressLocked(epoch, std::move(update))
                            : queueSingleLocked(epoch, std::move(update));
    }

    [[nodiscard]] bool removeNode(std::int64_t epoch, const lod::v2::NodeKey& key) {
        std::lock_guard lock(mutex_);
        return queueSingleLocked(epoch, {key, std::nullopt});
    }

    // Atomic batch enqueue (e.g. parent + 8 children LOD swap). Preserves batch ordering.
    [[nodiscard]] bool enqueueBatch(std::int64_t epoch, std::vector<V2NodeUpdate> changes) {
        std::lock_guard lock(mutex_);
        if (!active_ || failed_ || epoch != epoch_) return false;
        if (changes.empty()) return true;
        for (auto& item : changes) {
            if (auto* mesh = item.data()) item.key = mesh->key;
        }
        if (changes.size() == 1) {
            auto& only = changes.front();
            return queueSingleLocked(epoch, std::move(only));
        }
        if (changes.size() > kPendingNodes - std::min(pendingCount_, kPendingNodes)) {
            return false;
        }
        std::size_t batchBytes = 0;
        for (const auto& item : changes) batchBytes += updateBytes(item);
        std::size_t supersededBytes = 0;
        for (const auto& item : changes) {
            if (const auto it = expressTrailing_.find(item.key); it != expressTrailing_.end()) {
                const auto idx = it->second;
                if (idx >= expressHead_ && idx < express_.size() && express_[idx].active) {
                    supersededBytes += express_[idx].bytes;
                }
            }
        }
        const std::size_t baseBytes = pendingBytes_ >= supersededBytes ? pendingBytes_ - supersededBytes : 0;
        if (batchBytes > 0 && baseBytes > 0 && baseBytes + batchBytes > kMaxPendingBytes) {
            return false;
        }
        // Any older Express entry for keys in this atomic batch is superseded so the batch stays strictly newer.
        for (const auto& item : changes) {
            if (const auto it = expressTrailing_.find(item.key); it != expressTrailing_.end()) {
                const auto idx = it->second;
                expressTrailing_.erase(it);
                if (idx >= expressHead_ && idx < express_.size() && express_[idx].active) {
                    pendingBytes_ = pendingBytes_ >= express_[idx].bytes ? pendingBytes_ - express_[idx].bytes : 0;
                    express_[idx].active = false;
                    express_[idx].bytes = 0;
                    express_[idx].update = {};
                    pendingCount_ = pendingCount_ >= 1 ? pendingCount_ - 1 : 0;
                }
            }
        }
        compactPendingLocked();
        const auto oldSize = pending_.size();
        try {
            for (auto& item : changes) {
                const auto b = updateBytes(item);
                pending_.push_back({std::move(item), 0, b, true});
            }
        } catch (...) {
            pending_.resize(oldSize);
            throw;
        }
        pending_[oldSize].batchSize = changes.size();
        ++multiBatchesInPending_;
        trailing_.clear();
        pendingCount_ += changes.size();
        pendingBytes_ += batchBytes;
        pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
        hasV2Activity_.store(true, std::memory_order_release);
        return true;
    }

    // Render-thread drain: pops complete batches up to per-frame upload/byte budgets and
    // snapshots any updated style table / texture atlas revisions.
    [[nodiscard]] DrainBatch drainForFrame(std::int64_t expectedEpoch,
                                           std::uint64_t appliedStyleRevision,
                                           std::uint64_t appliedAtlasRevision,
                                           std::optional<std::size_t> maxUploads = std::nullopt,
                                           std::size_t maxChanges = kDefaultChangesPerFrame,
                                           std::optional<std::uint64_t> maxBytes = std::nullopt,
                                           std::optional<std::uint64_t> present = std::nullopt,
                                           bool reuseStorage = false,
                                           bool scopedBurst = false) {
        DrainBatch out{};
        bool wokeProducers = false;
        {
            std::lock_guard lock(mutex_);
            if (reuseStorage) {
                out.updates.swap(uploadScratch_);
                out.acceptedKeys.swap(acceptedScratch_);
            }
            out.epoch = epoch_;
            out.generation = generation_;
            out.passOptions = passOptions_;
            const auto limits = uploadLimits(passOptions_.quality.uploadBudgetMode, scopedBurst);
            const auto effMaxChanges = scopedBurst ? std::max(maxChanges, std::size_t{384}) : maxChanges;
            out.styleRevision = styleRevision_;
            out.atlasRevision = atlasRevision_;
            if (styleRevision_ != appliedStyleRevision) {
                if (!styleNeedsFullSnapshot_ && appliedStyleRevision != 0 &&
                    appliedStyleRevision == lastDrainedStyleRevision_ && !pendingStyleDelta_.empty()) {
                    out.updatedStyleBase = fullStyles_.size() - pendingStyleDelta_.size();
                    out.updatedStyleDelta = std::make_shared<const std::vector<lod::v2::GpuQuadStyle>>(
                        std::move(pendingStyleDelta_));
                    pendingStyleDelta_.clear();
                } else {
                    styleTable_ = std::make_shared<const std::vector<lod::v2::GpuQuadStyle>>(fullStyles_);
                    pendingStyleDelta_.clear();
                    styleNeedsFullSnapshot_ = false;
                    out.updatedStyles = styleTable_;
                }
                lastDrainedStyleRevision_ = styleRevision_;
            }
            if (atlasRevision_ != appliedAtlasRevision) {
                out.hasUpdatedAtlas = true;
                out.updatedAtlas = atlas_;
            }
            if (epoch_ != expectedEpoch || !active_ || failed_) {
                return out;
            }

            // A host frame can contain multiple submissions. Standalone callers drain once per frame.
            if (!present || present != budgetPresent_) {
                budgetPresent_ = present;
                frameUploads_ = frameChanges_ = 0;
                frameBytes_ = 0;
            }
            // 1. Drain high-priority Express Lane (spyglass/zoom targets) BEFORE normal FIFO backlog,
            //    while reserving at least 25% budget for pending_ when non-empty so evictions/removals cannot starve.
            const bool hasPending = pendingHead_ < pending_.size();
            const std::size_t effMaxUploads = maxUploads.value_or(limits.meshes);
            const std::uint64_t effMaxBytes = maxBytes.value_or(limits.bytes);
            const std::size_t expressUploadCap = hasPending ? std::max<std::size_t>(1, (effMaxUploads * 3) / 4) : effMaxUploads;
            const std::size_t expressChangeCap = hasPending ? std::max<std::size_t>(1, (effMaxChanges * 3) / 4) : effMaxChanges;
            while (expressHead_ < express_.size()) {
                auto& slot = express_[expressHead_];
                if (!slot.active) {
                    ++expressHead_;
                    continue;
                }
                auto& item = slot.update;
                const std::size_t itemUploads = item.data() ? 1u : 0u;
                const std::uint64_t itemBytes = item.data()
                    ? static_cast<std::uint64_t>((item.data()->uploadSlots() + (item.palette.size() + 1) / 2)) * sizeof(lod::v2::CompactQuad)
                    : 0ULL;
                if (frameChanges_ > 0 &&
                    (frameUploads_ + itemUploads > expressUploadCap ||
                     frameChanges_ + 1 > expressChangeCap ||
                     frameBytes_ + itemBytes > effMaxBytes)) {
                    break;
                }
                frameUploads_ += itemUploads;
                ++frameChanges_;
                frameBytes_ += itemBytes;
                pendingCount_ = pendingCount_ >= 1 ? pendingCount_ - 1 : 0;
                pendingBytes_ = pendingBytes_ >= slot.bytes ? pendingBytes_ - slot.bytes : 0;
                slot.bytes = 0;
                const auto it = expressTrailing_.find(item.key);
                if (it != expressTrailing_.end() && it->second == expressHead_) expressTrailing_.erase(it);
                slot.active = false;
                out.updates.push_back(std::move(item));
                ++expressHead_;
            }
            if (expressHead_ == express_.size()) {
                express_.clear();
                expressHead_ = 0;
            }
            // 2. Drain normal FIFO queue with remaining frame budget.
            while (pendingHead_ < pending_.size()) {
                const auto size = pending_[pendingHead_].batchSize;
                if (size == 0 || !pending_[pendingHead_].active) {
                    ++pendingHead_;
                    continue;
                }
                std::size_t batchUploads = 0;
                std::uint64_t batchBytes = 0;
                for (std::size_t i = 0; i < size; ++i) {
                    const auto& item = pending_[pendingHead_ + i].update;
                    if (const auto* mesh = item.data()) {
                        ++batchUploads;
                        batchBytes += static_cast<std::uint64_t>((mesh->uploadSlots() + (item.palette.size() + 1) / 2)) * sizeof(lod::v2::CompactQuad);
                    }
                }
                // An indivisible oversized first batch gets one frame to itself.
                if (frameChanges_ > 0 &&
                    (frameUploads_ + batchUploads > effMaxUploads ||
                     frameChanges_ + size > effMaxChanges ||
                     frameBytes_ + batchBytes > effMaxBytes)) {
                    break;
                }
                if (out.updates.capacity() < out.updates.size() + size)
                    out.updates.reserve(std::max(out.updates.capacity() * 2, out.updates.size() + size));
                frameUploads_ += batchUploads;
                frameChanges_ += size;
                frameBytes_ += batchBytes;
                pendingCount_ = pendingCount_ >= size ? pendingCount_ - size : 0;
                if (size > 1 && multiBatchesInPending_ > 0) --multiBatchesInPending_;
                for (std::size_t i = 0; i < size; ++i) {
                    auto& slot = pending_[pendingHead_];
                    auto& item = slot.update;
                    pendingBytes_ = pendingBytes_ >= slot.bytes ? pendingBytes_ - slot.bytes : 0;
                    slot.bytes = 0;
                    const auto it = trailing_.find(item.key);
                    if (it != trailing_.end() && it->second == pendingHead_) trailing_.erase(it);
                    slot.active = false;
                    out.updates.push_back(std::move(item));
                    ++pendingHead_;
                }
            }
            pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
            if (pendingHead_ == pending_.size()) {
                pending_.clear();
                pendingHead_ = 0;
            }
            wokeProducers = !out.updates.empty();
        }
        if (wokeProducers) {
            spaceCv_.notify_all();
        }
        return out;
    }

    // Render-thread feedback publication after V2GpuRenderer::collectCompleted().
    // Automatically discards stale-epoch page-miss requests and coalesces duplicates by NodeKey.
    void publishFeedback(std::int64_t completedEpoch,
                         std::vector<render::v2::PageMissRequest> requests,
                         const render::v2::GpuFrameStats& frameStats,
                         const render::v2::MegaBufferStats& megaStats,
                         const render::v2::BudgetFeedback& budget) {
        std::lock_guard lock(mutex_);
        publishFeedbackLocked(completedEpoch, requests, frameStats, megaStats, budget);
    }

private:
    void publishFeedbackLocked(std::int64_t completedEpoch,
                               std::span<const render::v2::PageMissRequest> requests,
                               const render::v2::GpuFrameStats& frameStats,
                               const render::v2::MegaBufferStats& megaStats,
                               const render::v2::BudgetFeedback& budget) {
        frameStats_ = frameStats;
        megaStats_ = megaStats;
        budget_ = budget;
        if (completedEpoch == epoch_) {
            uploadedNodes_.store(megaStats.residentNodes, std::memory_order_release);
            uploadedEpoch_.store(completedEpoch, std::memory_order_release);
        }
        for (const auto& req : requests) {
            if (req.worldEpoch != epoch_ || req.missingChildMask == 0) continue;
            auto it = pageRequests_.find(req.nodeKey);
            if (it != pageRequests_.end()) {
                it->second.missingChildMask |= req.missingChildMask;
                if (req.rank() > it->second.rank()) {
                    ranks_.erase({it->second.rank(), req.nodeKey});
                    ranks_.emplace(req.rank(), req.nodeKey);
                    it->second.prefetch = req.prefetch;
                    it->second.priorityPxSq = req.priorityPxSq;
                }
            } else {
                if (pageRequests_.size() >= kMaxFeedbackRequests) {
                    auto lowest = ranks_.begin();
                    if (lowest->first < req.rank()) {
                        pageRequests_.erase(lowest->second);
                        ranks_.erase(lowest);
                    } else {
                        continue;
                    }
                }
                pageRequests_.emplace(req.nodeKey, req);
                ranks_.emplace(req.rank(),req.nodeKey);
            }
        }
    }

public:
    // Render-thread helper: collects GPU completions, publishes page-miss/stats feedback,
    // synchronizes epoch/styles/atlas, and applies one frame budget of uploads/removals.
    [[nodiscard]] render::v2::V2PassOptions consumeToRenderer(
        ID3D12GraphicsCommandList* list,
        render::v2::V2GpuRenderer& renderer,
        std::int64_t expectedEpoch,
        std::uint64_t completedFence,
        std::uint64_t submissionFence,
        std::uint64_t& appliedGeneration,
        std::uint64_t& appliedStyleRevision,
        std::uint64_t& appliedAtlasRevision,
        ID3D12CommandQueue* budgetQueue = nullptr, std::optional<std::uint64_t> present = std::nullopt,
        bool scopedBurst = false) {
        renderer.collectCompleted(completedFence);
        auto drained = drainForFrame(expectedEpoch, appliedStyleRevision, appliedAtlasRevision,
            std::nullopt, kDefaultChangesPerFrame, std::nullopt, present, true, scopedBurst);
        const auto completedEpoch = renderer.worldEpoch();
        const auto requests = renderer.takePageRequests();
        const auto frameStats = renderer.lastFrameStats();
        const auto completedStats = renderer.megaBufferStats();
        const auto budget = renderer.refreshBudget(budgetQueue, drained.passOptions.quality.vramBudgetMode);

        const auto start = std::chrono::steady_clock::now();

        if (drained.epoch == expectedEpoch) {
            const auto uploadedBefore = renderer.megaBufferStats().uploadedBytesTotal;
            if (appliedGeneration != drained.generation || renderer.worldEpoch() != expectedEpoch) {
                renderer.clearNodes(submissionFence);
                renderer.setWorldEpoch(expectedEpoch);
                appliedGeneration = drained.generation;
            }
            if (drained.updatedStyles) {
                renderer.setStyleSnapshot(std::move(drained.updatedStyles));
                appliedStyleRevision = drained.styleRevision;
            } else if (drained.updatedStyleDelta) {
                renderer.appendStyleDelta(drained.updatedStyleBase, std::move(drained.updatedStyleDelta));
                appliedStyleRevision = drained.styleRevision;
            }
            if (drained.hasUpdatedAtlas) {
                renderer.setTextureAtlas(std::move(drained.updatedAtlas));
                appliedAtlasRevision = drained.atlasRevision;
            }
            auto& uploadedKeys = drained.acceptedKeys;
            uploadedKeys.reserve(drained.updates.size());
            std::optional<std::unordered_map<lod::v2::NodeKey, V2NodeUpdate>> retry;
            for (auto& item : drained.updates) {
                if (retry) retry->erase(item.key);
                if (const auto* mesh = item.data()) {
                    if (renderer.upsertNode(list, expectedEpoch, *mesh, submissionFence, item.palette)) {
                        uploadedKeys.push_back(item.key);
                    } else {
                        const auto key = item.key;
                        if (!retry) retry.emplace();
                        retry->emplace(key, std::move(item));
                    }
                } else {
                    renderer.removeNode(expectedEpoch, item.key, submissionFence);
                }
            }
            drained.updates.clear(); // Release worker pages outside the producer lock.
            const auto mb = renderer.megaBufferStats();
            const auto cpu = std::chrono::steady_clock::now() - start;
            std::lock_guard lock(mutex_);
            publishFeedbackLocked(completedEpoch, requests, frameStats, completedStats, budget);
            megaStats_ = mb;
            if (expectedEpoch == epoch_ && drained.generation == generation_ && active_ && !failed_) {
                for (const auto& childKey : uploadedKeys) {
                    clearSatisfiedMissLocked(childKey);
                }
                if (retry && !retry->empty()) {
                    // A producer may have replaced or removed the same node during recording.
                    // Newer queued changes take precedence over a budget-limited retry.
                    for (std::size_t i = expressHead_; i < express_.size(); ++i)
                        if (express_[i].active) retry->erase(express_[i].update.key);
                    for (std::size_t i = pendingHead_; i < pending_.size(); ++i)
                        if (pending_[i].active) retry->erase(pending_[i].update.key);
                    for (auto& [key, update] : *retry) {
                        const auto b = updateBytes(update);
                        appendSingleLocked(std::move(update), b);
                        ++pendingCount_;
                        pendingBytes_ += b;
                    }
                    pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
                }
                uploadFrame_ = {submissionFence,
                    mb.uploadedBytesTotal - std::min(uploadedBefore, mb.uploadedBytesTotal),
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(cpu).count()),
                    uploadedKeys.size(), retry ? retry->size() : 0};
                uploadedNodes_.store(mb.residentNodes, std::memory_order_release);
                uploadedEpoch_.store(expectedEpoch, std::memory_order_release);
            }
            uploadedKeys.clear();
            drained.updates.swap(uploadScratch_);
            uploadedKeys.swap(acceptedScratch_);
        } else {
            std::lock_guard lock(mutex_);
            publishFeedbackLocked(completedEpoch, requests, frameStats, completedStats, budget);
            drained.updates.swap(uploadScratch_);
            drained.acceptedKeys.swap(acceptedScratch_);
        }
        return drained.passOptions;
    }

    // Game/scheduler-thread GPU page-miss feedback intake (sorted highest priority first).
    [[nodiscard]] std::vector<render::v2::PageMissRequest> takePageRequests() {
        std::unique_lock lock(mutex_);
        std::vector<render::v2::PageMissRequest> out;
        out.reserve(pageRequests_.size());
        for (const auto& [key, req] : pageRequests_) {
            if (req.worldEpoch == epoch_ && req.missingChildMask != 0) {
                out.push_back(req);
            }
        }
        pageRequests_.clear();
        ranks_.clear();
        lock.unlock();
        std::ranges::sort(out, std::greater{}, &render::v2::PageMissRequest::rank);
        return out;
    }

    // Expands epoch-matching GPU PageMissRequests into deduplicated missing child NodeKeys
    // ordered by descending screen-space priority. Stale epochs return empty without draining current epoch.
    [[nodiscard]] std::vector<lod::v2::NodeKey> takeRequestedChildren(std::int64_t expectedEpoch) {
        std::vector<render::v2::PageMissRequest> reqs;
        {
            std::lock_guard lock(mutex_);
            if (expectedEpoch != epoch_) return {};
            reqs.reserve(pageRequests_.size());
            for (const auto& [key, req] : pageRequests_) {
                if (req.worldEpoch == epoch_ && req.missingChildMask != 0 && req.nodeKey.lod > 0) {
                    reqs.push_back(req);
                }
            }
            pageRequests_.clear();
            ranks_.clear();
        }
        std::ranges::sort(reqs, std::greater{}, &render::v2::PageMissRequest::rank);
        std::vector<lod::v2::NodeKey> children;
        children.reserve(reqs.size() * 4);
        std::unordered_set<lod::v2::NodeKey> seen;
        seen.reserve(reqs.size() * 4);
        for (const auto& req : reqs) {
            for (std::uint8_t oct = 0; oct < 8; ++oct) {
                if ((req.missingChildMask & (1U << oct)) == 0) continue;
                const auto child = lod::v2::childOf(req.nodeKey, oct);
                if (seen.insert(child).second) {
                    children.push_back(child);
                }
            }
        }
        return children;
    }

    [[nodiscard]] render::v2::GpuFrameStats frameStats() const noexcept {
        std::lock_guard lock(mutex_);
        return frameStats_;
    }

    [[nodiscard]] render::v2::MegaBufferStats megaBufferStats() const noexcept {
        std::lock_guard lock(mutex_);
        return megaStats_;
    }

    [[nodiscard]] render::v2::BudgetFeedback budget() const noexcept {
        std::lock_guard lock(mutex_);
        return budget_;
    }

    [[nodiscard]] std::size_t uploadedNodeCount(std::int64_t expectedEpoch) const noexcept {
        return uploadedEpoch_.load(std::memory_order_acquire) == expectedEpoch
            ? uploadedNodes_.load(std::memory_order_acquire) : 0;
    }

    [[nodiscard]] UploadFrameStats uploadFrameStats() const noexcept {
        std::lock_guard lock(mutex_);
        return uploadFrame_;
    }

    [[nodiscard]] HudUploadSnapshot hudUploadStats() const noexcept {
        std::lock_guard lock(mutex_);
        return {uploadFrame_, pendingCount_, pageRequests_.size()};
    }

    [[nodiscard]] std::size_t pendingCount() const noexcept {
        return pendingCountAtomic_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t pendingFeedbackCount() const noexcept {
        std::lock_guard lock(mutex_);
        return pageRequests_.size();
    }

    [[nodiscard]] std::uint64_t generation() const noexcept {
        return generationAtomic_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool hasPendingOrResident(std::int64_t expectedEpoch) const noexcept {
        if (uploadedNodeCount(expectedEpoch) > 0) return true;
        return epochAtomic_.load(std::memory_order_acquire) == expectedEpoch &&
               pendingCountAtomic_.load(std::memory_order_acquire) > 0;
    }

    [[nodiscard]] bool canAccept(std::int64_t expectedEpoch) const noexcept {
        std::lock_guard lock(mutex_);
        return active_ && !failed_ && epoch_ == expectedEpoch;
    }

    [[nodiscard]] bool shouldUseV2(std::int64_t expectedEpoch) const noexcept {
        return enabled() || hasPendingOrResident(expectedEpoch);
    }

    [[nodiscard]] std::size_t pendingBytes() const noexcept {
        std::lock_guard lock(mutex_);
        return pendingBytes_;
    }

    void resetUploadedCounter() noexcept {
        uploadedNodes_.store(0, std::memory_order_release);
    }

private:
    void clearSatisfiedMissLocked(const lod::v2::NodeKey& childKey) {
        if (childKey.lod >= lod::v2::kV2MaxLod || pageRequests_.empty()) return;
        const auto pKey = lod::v2::parentOf(childKey);
        if (auto it = pageRequests_.find(pKey); it != pageRequests_.end()) {
            const auto oct = lod::v2::octant(childKey.x, childKey.y, childKey.z);
            it->second.missingChildMask &= static_cast<std::uint8_t>(~(1U << oct));
            if (it->second.missingChildMask == 0) {
                ranks_.erase({it->second.rank(),it->first});
                pageRequests_.erase(it);
            }
        }
    }

    void clearPendingLocked(bool bumpGeneration) {
        if (bumpGeneration) {
            ++generation_;
            generationAtomic_.store(generation_, std::memory_order_release);
        }
        trailing_.clear();
        pendingHead_ = 0;
        pending_.clear();
        multiBatchesInPending_ = 0;
        expressTrailing_.clear();
        expressHead_ = 0;
        express_.clear();
        pendingCount_ = 0;
        pendingBytes_ = 0;
        pendingCountAtomic_.store(0, std::memory_order_release);
        budgetPresent_.reset();
        pageRequests_.clear();
        ranks_.clear();
        uploadFrame_ = {};
        uploadedNodes_.store(0, std::memory_order_release);
    }

    V2NodeUpdate* findTrailingSingleLocked(const lod::v2::NodeKey& key) {
        const auto found = trailing_.find(key);
        return found == trailing_.end() ? nullptr : &pending_[found->second].update;
    }

    // Reclaim a consumed prefix only after at least as many slots have been
    // drained as will be moved. Indices also survive vector capacity growth.
    void compactPendingLocked() {
        if (pendingHead_ < 128 || pendingHead_ < pending_.size() - pendingHead_) return;
        pending_.erase(pending_.begin(), pending_.begin() + pendingHead_);
        for (auto& [key, index] : trailing_) index -= pendingHead_;
        pendingHead_ = 0;
    }

    static std::size_t estimateMeshBytes(const lod::v2::NodeQuadMesh& mesh, std::size_t paletteSize) noexcept {
        return sizeof(lod::v2::NodeQuadMesh) + mesh.totalQuads() * sizeof(lod::v2::CompactQuad) +
               paletteSize * sizeof(std::uint32_t);
    }

    static std::size_t updateBytes(const V2NodeUpdate& update) noexcept {
        const auto* mesh = update.data();
        return mesh ? estimateMeshBytes(*mesh, update.palette.size()) : 0u;
    }

    void appendSingleLocked(V2NodeUpdate update, std::size_t bytes) {
        compactPendingLocked();
        const auto index = pending_.size();
        pending_.push_back({std::move(update), 1, bytes, true});
        try {
            trailing_.emplace(pending_[index].update.key, index);
        } catch (...) {
            pending_.pop_back();
            throw;
        }
    }

    void compactExpressLocked() {
        if (expressHead_ < 128 || expressHead_ < express_.size() - expressHead_) return;
        express_.erase(express_.begin(), express_.begin() + expressHead_);
        for (auto& [key, index] : expressTrailing_) index -= expressHead_;
        expressHead_ = 0;
    }

    bool queueExpressLocked(std::int64_t epoch, V2NodeUpdate update) {
        if (!active_ || failed_ || epoch != epoch_) return false;
        // Preserve strict ordering behind any queued multi-item atomic batch.
        if (multiBatchesInPending_ > 0) {
            return queueSingleLocked(epoch, std::move(update));
        }
        const auto trailingIt = trailing_.find(update.key);
        const bool canSupersedePending = trailingIt != trailing_.end() &&
            trailingIt->second >= pendingHead_ && trailingIt->second < pending_.size() &&
            pending_[trailingIt->second].active && pending_[trailingIt->second].batchSize == 1;
        const auto expressIt = expressTrailing_.find(update.key);
        const bool inExpress = expressIt != expressTrailing_.end() &&
            expressIt->second >= expressHead_ && expressIt->second < express_.size() &&
            express_[expressIt->second].active;
        const std::size_t newBytes = updateBytes(update);
        const std::size_t oldBytes = (canSupersedePending ? pending_[trailingIt->second].bytes : 0u) +
                                     (inExpress ? express_[expressIt->second].bytes : 0u);
        const std::size_t baseBytes = pendingBytes_ >= oldBytes ? pendingBytes_ - oldBytes : 0u;
        // Check capacity BEFORE mutating pending_/trailing_ so a rejected enqueue never drops an accepted entry!
        const std::size_t limit = update.data() ? kPendingNodes : (kPendingNodes + kRemovalHeadroom);
        if (!inExpress) {
            const std::size_t projected = pendingCount_ - (canSupersedePending ? 1u : 0u);
            if (projected >= limit) return false;
        }
        if (newBytes > 0 && baseBytes > 0 && baseBytes + newBytes > kMaxPendingBytes) return false;
        if (trailingIt != trailing_.end()) {
            const auto idx = trailingIt->second;
            trailing_.erase(trailingIt);
            if (canSupersedePending) {
                pendingBytes_ = pendingBytes_ >= pending_[idx].bytes ? pendingBytes_ - pending_[idx].bytes : 0;
                pending_[idx].update = {};
                pending_[idx].batchSize = 0;
                pending_[idx].bytes = 0;
                pending_[idx].active = false;
                pendingCount_ = pendingCount_ >= 1 ? pendingCount_ - 1 : 0;
            }
        }
        if (inExpress) {
            pendingBytes_ = pendingBytes_ >= express_[expressIt->second].bytes
                ? pendingBytes_ - express_[expressIt->second].bytes : 0;
            express_[expressIt->second].update = std::move(update);
            express_[expressIt->second].bytes = newBytes;
            pendingBytes_ += newBytes;
            pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
            hasV2Activity_.store(true, std::memory_order_release);
            return true;
        }
        compactExpressLocked();
        const auto index = express_.size();
        express_.push_back({std::move(update), newBytes, true});
        try {
            expressTrailing_.emplace(express_[index].update.key, index);
        } catch (...) {
            express_.pop_back();
            throw;
        }
        ++pendingCount_;
        pendingBytes_ += newBytes;
        pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
        hasV2Activity_.store(true, std::memory_order_release);
        return true;
    }

    bool queueSingleLocked(std::int64_t epoch, V2NodeUpdate update) {
        if (!active_ || failed_ || epoch != epoch_) return false;
        const std::size_t newBytes = updateBytes(update);
        if (multiBatchesInPending_ == 0) {
            if (const auto it = expressTrailing_.find(update.key); it != expressTrailing_.end()) {
                if (it->second >= expressHead_ && it->second < express_.size() && express_[it->second].active) {
                    const auto oldBytes = express_[it->second].bytes;
                    const auto baseBytes = pendingBytes_ >= oldBytes ? pendingBytes_ - oldBytes : 0u;
                    if (newBytes > 0 && baseBytes > 0 && baseBytes + newBytes > kMaxPendingBytes) return false;
                    pendingBytes_ = baseBytes + newBytes;
                    express_[it->second].update = std::move(update);
                    express_[it->second].bytes = newBytes;
                    hasV2Activity_.store(true, std::memory_order_release);
                    return true;
                }
                expressTrailing_.erase(it);
            }
        } else if (const auto it = expressTrailing_.find(update.key); it != expressTrailing_.end()) {
            const auto idx = it->second;
            expressTrailing_.erase(it);
            if (idx >= expressHead_ && idx < express_.size() && express_[idx].active) {
                pendingBytes_ = pendingBytes_ >= express_[idx].bytes ? pendingBytes_ - express_[idx].bytes : 0;
                express_[idx].active = false;
                express_[idx].bytes = 0;
                express_[idx].update = {};
                pendingCount_ = pendingCount_ >= 1 ? pendingCount_ - 1 : 0;
                pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
            }
        }
        if (const auto found = trailing_.find(update.key); found != trailing_.end()) {
            auto& slot = pending_[found->second];
            const auto baseBytes = pendingBytes_ >= slot.bytes ? pendingBytes_ - slot.bytes : 0u;
            if (newBytes > 0 && baseBytes > 0 && baseBytes + newBytes > kMaxPendingBytes) return false;
            pendingBytes_ = baseBytes + newBytes;
            slot.bytes = newBytes;
            slot.update = std::move(update);
            hasV2Activity_.store(true, std::memory_order_release);
            return true;
        }
        const std::size_t limit = update.data() ? kPendingNodes : (kPendingNodes + kRemovalHeadroom);
        if (pendingCount_ >= limit) return false;
        if (newBytes > 0 && pendingBytes_ > 0 && pendingBytes_ + newBytes > kMaxPendingBytes) return false;
        appendSingleLocked(std::move(update), newBytes);
        ++pendingCount_;
        pendingBytes_ += newBytes;
        pendingCountAtomic_.store(pendingCount_, std::memory_order_release);
        hasV2Activity_.store(true, std::memory_order_release);
        return true;
    }

    std::vector<V2NodeUpdate> uploadScratch_;
    std::vector<lod::v2::NodeKey> acceptedScratch_;
    mutable std::mutex mutex_;
    std::condition_variable_any spaceCv_;
    bool active_{};
    bool failed_{};
    std::atomic_bool enabled_{};
    std::atomic_bool hasV2Activity_{};
    std::int64_t epoch_{};
    std::atomic<std::int64_t> epochAtomic_{};
    std::uint64_t generation_{1};
    std::atomic<std::uint64_t> generationAtomic_{1};
    std::uint64_t styleRevision_{};
    std::uint64_t lastDrainedStyleRevision_{};
    std::uint64_t atlasRevision_{};
    std::vector<lod::v2::GpuQuadStyle> fullStyles_;
    std::vector<lod::v2::GpuQuadStyle> pendingStyleDelta_;
    bool styleNeedsFullSnapshot_{true};
    std::shared_ptr<const std::vector<lod::v2::GpuQuadStyle>> styleTable_;
    std::shared_ptr<const lod::FaceTextureAtlas> atlas_;
    render::v2::V2PassOptions passOptions_{};
    struct PendingSlot {
        V2NodeUpdate update;
        std::size_t batchSize{}; // On the first element of each indivisible group.
        std::size_t bytes{};
        bool active{true};       // False only when a single slot is tombstoned.
    };
    struct ExpressSlot {
        V2NodeUpdate update;
        std::size_t bytes{};
        bool active{true};
    };
    std::vector<PendingSlot> pending_;
    std::size_t pendingHead_{};
    std::size_t multiBatchesInPending_{};
    std::unordered_map<lod::v2::NodeKey, std::size_t> trailing_;
    std::vector<ExpressSlot> express_;
    std::size_t expressHead_{};
    std::unordered_map<lod::v2::NodeKey, std::size_t> expressTrailing_;
    std::size_t pendingCount_{};
    std::size_t pendingBytes_{};
    std::atomic<std::size_t> pendingCountAtomic_{};
    std::optional<std::uint64_t> budgetPresent_;
    std::size_t frameUploads_{}, frameChanges_{};
    std::uint64_t frameBytes_{};
    std::unordered_map<lod::v2::NodeKey, render::v2::PageMissRequest> pageRequests_;
    render::v2::GpuFrameStats frameStats_{};
    render::v2::MegaBufferStats megaStats_{};
    render::v2::BudgetFeedback budget_{};
    std::set<std::pair<std::pair<bool,float>, lod::v2::NodeKey>> ranks_;
    UploadFrameStats uploadFrame_{};
    std::atomic<std::size_t> uploadedNodes_{};
    std::atomic<std::int64_t> uploadedEpoch_{};
};

} // namespace horizon::rd::live
