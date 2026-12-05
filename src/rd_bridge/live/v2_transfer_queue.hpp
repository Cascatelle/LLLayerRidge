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
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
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
    static constexpr std::size_t kDefaultUploadsPerFrame = 32;
    static constexpr std::size_t kDefaultChangesPerFrame = 128;
    static constexpr std::uint64_t kDefaultUploadBytesPerFrame = 2ULL * 1024ULL * 1024ULL;
    static constexpr std::size_t kMaxFeedbackRequests = 512;

    struct UploadLimits { std::size_t meshes; std::uint64_t bytes; };

    static constexpr UploadLimits uploadLimits(render::v2::UploadBudgetMode mode) {
        using enum render::v2::UploadBudgetMode;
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
        std::optional<std::vector<lod::v2::GpuQuadStyle>> updatedStyles;
        std::uint64_t styleRevision{};
        bool hasUpdatedAtlas{};
        std::shared_ptr<const lod::FaceTextureAtlas> updatedAtlas;
        std::uint64_t atlasRevision{};
        render::v2::V2PassOptions passOptions{};
        std::vector<V2NodeUpdate> updates;
    };

    void setActive(bool active) {
        std::lock_guard lock(mutex_);
        active_ = active;
        if (!active_) {
            clearPendingLocked(false);
        }
        spaceCv_.notify_all();
    }

    void setFailed(bool failed) {
        std::lock_guard lock(mutex_);
        failed_ = failed;
        if (failed_) {
            clearPendingLocked(false);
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
        std::lock_guard lock(mutex_);
        if (epoch_ == epoch) return;
        epoch_ = epoch;
        clearPendingLocked(true);
        spaceCv_.notify_all();
    }

    void clearNodes(std::int64_t epoch) {
        std::lock_guard lock(mutex_);
        if (epoch != epoch_) return;
        clearPendingLocked(true);
        spaceCv_.notify_all();
    }

    void setStyleTable(const lod::v2::QuadStyleTable& table, std::size_t unchangedPrefix = 0) {
        std::lock_guard lock(mutex_);
        const auto entries = table.entries();
        if (styleTable_ && unchangedPrefix == styleTable_->size() && unchangedPrefix <= entries.size()) {
            const auto added = entries.subspan(unchangedPrefix);
            styleTable_->insert(styleTable_->end(), added.begin(), added.end());
        } else {
            styleTable_.emplace(entries.begin(), entries.end());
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
        std::unique_lock lock(mutex_);
        spaceCv_.wait(lock, stop, [&] {
            return !active_ || failed_ || epoch != epoch_ ||
                   pendingCount_ < kPendingNodes || findTrailingSingleLocked(key) != nullptr;
        });
        if (stop.stop_requested()) return false;
        return queueSingleLocked(epoch, key, std::move(mesh));
    }

    [[nodiscard]] bool tryEnqueueNode(std::int64_t epoch, lod::v2::NodeQuadMesh mesh) {
        const auto key = mesh.key;
        std::lock_guard lock(mutex_);
        return queueSingleLocked(epoch, key, std::move(mesh));
    }

    [[nodiscard]] bool removeNode(std::int64_t epoch, const lod::v2::NodeKey& key) {
        std::lock_guard lock(mutex_);
        return queueSingleLocked(epoch, key, std::nullopt);
    }

    // Atomic batch enqueue (e.g. parent + 8 children LOD swap). Preserves batch ordering.
    [[nodiscard]] bool enqueueBatch(std::int64_t epoch, std::vector<V2NodeUpdate> changes) {
        std::lock_guard lock(mutex_);
        if (!active_ || failed_ || epoch != epoch_) return false;
        if (changes.empty()) return true;
        for (auto& item : changes) {
            if (item.mesh) item.key = item.mesh->key;
        }
        if (changes.size() == 1) {
            auto& only = changes.front();
            return queueSingleLocked(epoch, only.key, std::move(only.mesh));
        }
        if (changes.size() > kPendingNodes - std::min(pendingCount_, kPendingNodes)) {
            return false;
        }
        pendingCount_ += changes.size();
        pending_.push_back(std::move(changes));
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
                                           std::optional<std::uint64_t> present = std::nullopt) {
        DrainBatch out{};
        std::lock_guard lock(mutex_);
        out.epoch = epoch_;
        out.generation = generation_;
        out.passOptions = passOptions_;
        const auto limits = uploadLimits(passOptions_.quality.uploadBudgetMode);
        out.styleRevision = styleRevision_;
        out.atlasRevision = atlasRevision_;
        if (styleTable_ && styleRevision_ != appliedStyleRevision) {
            out.updatedStyles = *styleTable_;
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
        while (!pending_.empty()) {
            auto& batch = pending_.front();
            std::size_t batchUploads = 0;
            std::uint64_t batchBytes = 0;
            for (const auto& item : batch) {
                if (item.mesh) {
                    ++batchUploads;
                    batchBytes += static_cast<std::uint64_t>(item.mesh->uploadSlots()) * sizeof(lod::v2::CompactQuad);
                }
            }
            // An indivisible oversized first batch gets one frame to itself.
            if (frameChanges_ > 0 &&
                (frameUploads_ + batchUploads > maxUploads.value_or(limits.meshes) ||
                 frameChanges_ + batch.size() > maxChanges ||
                 frameBytes_ + batchBytes > maxBytes.value_or(limits.bytes))) {
                break;
            }
            frameUploads_ += batchUploads;
            frameChanges_ += batch.size();
            frameBytes_ += batchBytes;
            pendingCount_ = pendingCount_ >= batch.size() ? pendingCount_ - batch.size() : 0;
            std::move(batch.begin(), batch.end(), std::back_inserter(out.updates));
            pending_.pop_front();
        }
        if (!out.updates.empty()) {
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
                    it->second.prefetch = req.prefetch;
                    it->second.priorityPxSq = req.priorityPxSq;
                }
            } else {
                if (pageRequests_.size() >= kMaxFeedbackRequests) {
                    auto lowest = std::ranges::min_element(pageRequests_, {},
                        [](const auto& kv) { return kv.second.rank(); });
                    if (lowest != pageRequests_.end() && lowest->second.rank() < req.rank()) {
                        pageRequests_.erase(lowest);
                    } else {
                        continue;
                    }
                }
                pageRequests_.emplace(req.nodeKey, req);
            }
        }
    }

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
        ID3D12CommandQueue* budgetQueue = nullptr, std::optional<std::uint64_t> present = std::nullopt) {
        renderer.collectCompleted(completedFence);
        auto drained = drainForFrame(expectedEpoch, appliedStyleRevision, appliedAtlasRevision,
            std::nullopt, kDefaultChangesPerFrame, std::nullopt, present);
        const auto completedEpoch = renderer.worldEpoch();
        publishFeedback(completedEpoch, renderer.takePageRequests(),
                        renderer.lastFrameStats(), renderer.megaBufferStats(),
                        renderer.refreshBudget(budgetQueue, drained.passOptions.quality.vramBudgetMode));

        const auto start = std::chrono::steady_clock::now();

        if (drained.epoch == expectedEpoch) {
            const auto uploadedBefore = renderer.megaBufferStats().uploadedBytesTotal;
            if (appliedGeneration != drained.generation || renderer.worldEpoch() != expectedEpoch) {
                renderer.clearNodes(submissionFence);
                renderer.setWorldEpoch(expectedEpoch);
                appliedGeneration = drained.generation;
            }
            if (drained.updatedStyles) {
                renderer.setStyleTable(*drained.updatedStyles);
                appliedStyleRevision = drained.styleRevision;
            }
            if (drained.hasUpdatedAtlas) {
                renderer.setTextureAtlas(std::move(drained.updatedAtlas));
                appliedAtlasRevision = drained.atlasRevision;
            }
            std::vector<lod::v2::NodeKey> uploadedKeys;
            uploadedKeys.reserve(drained.updates.size());
            std::unordered_map<lod::v2::NodeKey, V2NodeUpdate> retry;
            for (auto& item : drained.updates) {
                retry.erase(item.key);
                if (item.mesh) {
                    if (renderer.upsertNode(list, expectedEpoch, *item.mesh, submissionFence)) {
                        uploadedKeys.push_back(item.mesh->key);
                    } else {
                        const auto key = item.key;
                        retry.emplace(key, std::move(item));
                    }
                } else {
                    renderer.removeNode(expectedEpoch, item.key, submissionFence);
                }
            }
            const auto mb = renderer.megaBufferStats();
            const auto cpu = std::chrono::steady_clock::now() - start;
            std::lock_guard lock(mutex_);
            megaStats_ = mb;
            if (expectedEpoch == epoch_ && drained.generation == generation_ && active_ && !failed_) {
                for (const auto& childKey : uploadedKeys) {
                    clearSatisfiedMissLocked(childKey);
                }
                if (!retry.empty()) {
                    // A producer may have replaced or removed the same node during recording.
                    // Newer queued changes take precedence over a budget-limited retry.
                    for (const auto& batch : pending_)
                        for (const auto& next : batch) retry.erase(next.key);
                    for (auto& [key, update] : retry) {
                        pending_.emplace_back().push_back(std::move(update));
                        ++pendingCount_;
                    }
                }
                uploadFrame_ = {submissionFence,
                    mb.uploadedBytesTotal - std::min(uploadedBefore, mb.uploadedBytesTotal),
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(cpu).count()),
                    uploadedKeys.size(), retry.size()};
                uploadedNodes_.store(mb.residentNodes, std::memory_order_release);
                uploadedEpoch_.store(expectedEpoch, std::memory_order_release);
            }
        }
        return drained.passOptions;
    }

    // Game/scheduler-thread GPU page-miss feedback intake (sorted highest priority first).
    [[nodiscard]] std::vector<render::v2::PageMissRequest> takePageRequests() {
        std::lock_guard lock(mutex_);
        std::vector<render::v2::PageMissRequest> out;
        out.reserve(pageRequests_.size());
        for (const auto& [key, req] : pageRequests_) {
            if (req.worldEpoch == epoch_ && req.missingChildMask != 0) {
                out.push_back(req);
            }
        }
        pageRequests_.clear();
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

    [[nodiscard]] std::size_t pendingCount() const noexcept {
        std::lock_guard lock(mutex_);
        return pendingCount_;
    }

    [[nodiscard]] std::size_t pendingFeedbackCount() const noexcept {
        std::lock_guard lock(mutex_);
        return pageRequests_.size();
    }

    [[nodiscard]] std::uint64_t generation() const noexcept {
        std::lock_guard lock(mutex_);
        return generation_;
    }

    [[nodiscard]] bool hasPendingOrResident(std::int64_t expectedEpoch) const noexcept {
        if (uploadedNodeCount(expectedEpoch) > 0) return true;
        std::lock_guard lock(mutex_);
        return epoch_ == expectedEpoch && pendingCount_ > 0;
    }

    [[nodiscard]] bool canAccept(std::int64_t expectedEpoch) const noexcept {
        std::lock_guard lock(mutex_);
        return active_ && !failed_ && epoch_ == expectedEpoch;
    }

    [[nodiscard]] bool shouldUseV2(std::int64_t expectedEpoch) const noexcept {
        return enabled() || hasPendingOrResident(expectedEpoch);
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
                pageRequests_.erase(it);
            }
        }
    }

    void clearPendingLocked(bool bumpGeneration) {
        if (bumpGeneration) ++generation_;
        pending_.clear();
        pendingCount_ = 0;
        budgetPresent_.reset();
        pageRequests_.clear();
        uploadFrame_ = {};
        uploadedNodes_.store(0, std::memory_order_release);
    }

    V2NodeUpdate* findTrailingSingleLocked(const lod::v2::NodeKey& key) {
        for (auto it = pending_.rbegin(); it != pending_.rend() && it->size() == 1; ++it) {
            if (it->front().key == key) return &it->front();
        }
        return nullptr;
    }

    bool queueSingleLocked(std::int64_t epoch, const lod::v2::NodeKey& key,
                           std::optional<lod::v2::NodeQuadMesh> mesh) {
        if (!active_ || failed_ || epoch != epoch_) return false;
        if (auto* existing = findTrailingSingleLocked(key)) {
            existing->mesh = std::move(mesh);
            hasV2Activity_.store(true, std::memory_order_release);
            return true;
        }
        const std::size_t limit = mesh.has_value() ? kPendingNodes : (kPendingNodes + kRemovalHeadroom);
        if (pendingCount_ >= limit) return false;
        std::vector<V2NodeUpdate> single;
        single.push_back(V2NodeUpdate{key, std::move(mesh)});
        pending_.push_back(std::move(single));
        ++pendingCount_;
        hasV2Activity_.store(true, std::memory_order_release);
        return true;
    }

    mutable std::mutex mutex_;
    std::condition_variable_any spaceCv_;
    bool active_{};
    bool failed_{};
    std::atomic_bool enabled_{};
    std::atomic_bool hasV2Activity_{};
    std::int64_t epoch_{};
    std::uint64_t generation_{1};
    std::uint64_t styleRevision_{};
    std::uint64_t atlasRevision_{};
    std::optional<std::vector<lod::v2::GpuQuadStyle>> styleTable_;
    std::shared_ptr<const lod::FaceTextureAtlas> atlas_;
    render::v2::V2PassOptions passOptions_{};
    std::deque<std::vector<V2NodeUpdate>> pending_;
    std::size_t pendingCount_{};
    std::optional<std::uint64_t> budgetPresent_;
    std::size_t frameUploads_{}, frameChanges_{};
    std::uint64_t frameBytes_{};
    std::unordered_map<lod::v2::NodeKey, render::v2::PageMissRequest> pageRequests_;
    render::v2::GpuFrameStats frameStats_{};
    render::v2::MegaBufferStats megaStats_{};
    render::v2::BudgetFeedback budget_{};
    UploadFrameStats uploadFrame_{};
    std::atomic<std::size_t> uploadedNodes_{};
    std::atomic<std::int64_t> uploadedEpoch_{};
};

} // namespace horizon::rd::live
