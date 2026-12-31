#include "stream_mesh_workers.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <set>

namespace horizon::lod_engine {
using namespace lod::v2;
namespace {
constexpr std::array<std::array<int, 3>, 6> delta{
    {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}}};
constexpr std::size_t maxAbsent = 65536;
constexpr std::size_t batchCapacity = 24;
constexpr std::size_t scopedBatchCapacity = 96;

NodeKey neighbor(NodeKey key, unsigned face) {
    key.x += delta[face][0];
    key.y += delta[face][1];
    key.z += delta[face][2];
    return key;
}
NodeKey rootOf(NodeKey key) {
    const auto shift = kMaxNodeLod - key.lod;
    // C++20 的有符号右移向下取整，与逐层 parentKey 的负坐标规则一致。
    key.x >>= shift;
    key.y >>= shift;
    key.z >>= shift;
    key.lod = kMaxNodeLod;
    return key;
}
std::size_t nodeBytes(const VoxelNode& node) {
    auto bytes = sizeof(node) + node.words.size() * 8 + node.palette.size() * sizeof(Voxel);
    for (const auto* names : {&node.materialPalette, &node.biomePalette})
        for (const auto& s : *names)
            bytes += sizeof(s) + s.size();
    return bytes;
}

constexpr float kScopedProjectionScale = 5.5F;

bool priorityChanged(const Camera& old, const Camera& camera, double ordinaryMove) {
    const bool oldScoped = old.verticalProjectionScale > kScopedProjectionScale;
    const bool scoped = camera.verticalProjectionScale > kScopedProjectionScale;
    return oldScoped != scoped ||
        std::hypot(camera.x - old.x, camera.y - old.y, camera.z - old.z) > (scoped ? 8 : ordinaryMove) ||
        std::abs(camera.verticalProjectionScale - old.verticalProjectionScale) > 0.1 ||
        std::abs(camera.aspectRatio - old.aspectRatio) > 0.01 ||
        std::hypot(camera.forwardX - old.forwardX, camera.forwardY - old.forwardY,
                   camera.forwardZ - old.forwardZ) > (scoped ? 0.015 : 0.25);
}

// 留给新请求和编辑修补各自的槽位，空余容量可以借用。
std::size_t refreshQuota(std::size_t capacity, std::size_t missing, std::size_t refresh) {
    const auto reserve = capacity > 1 ? std::max<std::size_t>(1, capacity / 3) : 0;
    return std::min(refresh, std::max(reserve, capacity - std::min(missing, capacity)));
}
} // namespace

VoxelStream::VoxelStream(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config)
    : store_(std::move(store)), config_(config) {
}
VoxelStream::~VoxelStream() = default;

void VoxelStream::startMeshWorkers(const lod::ColorLut& colors, std::function<void()> wake) {
    if (config_.hasMeshOutput() && !meshWorkers_) {
        meshWorkers_ = std::make_unique<MeshWorkers>(store_, config_, colors, std::move(wake));
    }
}

bool VoxelStream::meshResultsReady() const {
    return meshWorkers_ && meshWorkers_->ready();
}

VoxelStream::RankingView::RankingView(const Camera& view)
    : camera(view), forward(std::hypot(camera.forwardX, camera.forwardY, camera.forwardZ)),
      coneScale(camera.verticalProjectionScale > 0.01F && forward > 0.01
                    ? std::hypot(1.0, double(camera.aspectRatio)) / camera.verticalProjectionScale : 0) {}

VoxelStream::Candidate VoxelStream::RankingView::rank(Key key) const {
    const auto group = key.lod == kMaxNodeLod ? key : parentKey(key);
    const auto start = blockOrigin(group);
    const double width = 32u << group.lod;
    const auto gap = [width](double eye, double lo) { return eye - std::clamp(eye, lo, lo + width); };
    const double dx = gap(camera.x, start[0]), dy = gap(camera.y, start[1]), dz = gap(camera.z, start[2]);
    // Rank the detail a replacement restores. Raw distance starves entire ridges
    // behind nearer single-block pages in a wide field of view.
    const double cellArea = double(1u << (2u * key.lod));
    Candidate candidate{key, false, (dx*dx + dy*dy + dz*dz) / cellArea};
    if (coneScale > 0) {
        // 窄视角下按细页本身判定是否入镜；父页仍用于估计整组的细化收益。
        const bool scoped = camera.verticalProjectionScale > kScopedProjectionScale;
        const auto focusOrigin = scoped ? blockOrigin(key) : start;
        const double focusWidth = scoped ? double(32u << key.lod) : width;
        const double x = focusOrigin[0] + focusWidth*0.5 - camera.x, y = focusOrigin[1] + focusWidth*0.5 - camera.y;
        const double z = focusOrigin[2] + focusWidth*0.5 - camera.z;
        const double depth = (x*camera.forwardX + y*camera.forwardY + z*camera.forwardZ) / forward;
        const double sphere = 0.8660254038 * focusWidth;
        const double cone = std::max(0.0, depth + sphere) * coneScale + sphere;
        const double perpSq = std::max(0.0, x*x + y*y + z*z - depth*depth);
        candidate.outsideView = depth < -sphere || perpSq > cone*cone;
        if (scoped && !candidate.outsideView) {
            const double edgeOffset = std::max(0.0, std::sqrt(perpSq) - sphere);
            const double centerCone = std::max(0.0, depth) * coneScale * 0.30;
            candidate.focusCenter = edgeOffset <= centerCone;
            const double denom = std::max(1.0, depth * depth * coneScale * coneScale);
            candidate.distanceInCellsSq *= (1.0 + 24.0 * (edgeOffset * edgeOffset) / denom);
        }
    }
    return candidate;
}

bool VoxelStream::CandidateOrder::operator()(const Candidate& a, const Candidate& b) const {
    const bool aRoot = a.key.lod == kMaxNodeLod, bRoot = b.key.lod == kMaxNodeLod;
    // 有界的显式补列不能一直排在反复刷新的根页之后。
    if (a.committedDemand != b.committedDemand) return a.committedDemand;
    if (aRoot != bRoot) return aRoot;
    if (a.outsideView != b.outsideView) return !a.outsideView;
    if (a.requested != b.requested) return a.requested;
    if (a.focusCenter != b.focusCenter) return a.focusCenter;
    if (a.distanceInCellsSq != b.distanceInCellsSq) return a.distanceInCellsSq < b.distanceInCellsSq;
    if (a.key.lod != b.key.lod) return a.key.lod > b.key.lod;
    // 同优先级的邻区先按父页成组，让工作线程合力完成一次接管。
    if (a.requested && !aRoot) {
        const auto aParent = parentKey(a.key), bParent = parentKey(b.key);
        if (aParent != bParent) return aParent < bParent;
    }
    return a.key < b.key;
}

bool VoxelStream::watches(Key key) const noexcept {
    if (!config_.traceLodStreaming || !config_.log || !config_.watchedLodNode) return false;
    const auto& w = *config_.watchedLodNode;
    if (w[0] != key.dimension || w[1] < 0 || w[1] > kMaxNodeLod) return false;
    Key target{key.worldHash, key.dimension, static_cast<std::uint8_t>(w[1]), w[2], w[3], w[4]};
    if (key.lod > 2) return key == target;
    while (target.lod < key.lod) target = parentKey(target);
    while (key.lod < target.lod) key = parentKey(key);
    return key == target;
}

void VoxelStream::traceWatched(Key key, std::string_view stage) const {
    if (watches(key)) config_.log(std::format("watched page epoch={} lod={} x={} y={} z={} stage={}",
        config_.worldEpoch, key.lod, key.x, key.y, key.z, stage));
}

bool VoxelStream::hasFlag(Key key, Flag flag) const {
    const auto it = states_.find(key);
    return it != states_.end() && (it->second.flags & flag);
}

bool VoxelStream::mark(Key key, Flag flag) {
    auto& state = states_[key];
    if (state.flags & flag) return false;
    state.flags |= flag;
    pendingCount_ += flag == Pending;
    committedCount_ += flag == Committed;
    if (flag != Pending && savedSourceMisses_.contains(key)) savedMissView_.reset();
    return true;
}

void VoxelStream::unmark(Key key, Flag flag) {
    const auto it = states_.find(key);
    if (it == states_.end() || !(it->second.flags & flag)) return;
    auto& state = it->second;
    state.flags &= ~flag;
    pendingCount_ -= flag == Pending;
    committedCount_ -= flag == Committed;
    if (flag != Pending && savedSourceMisses_.contains(key)) savedMissView_.reset();
    if (!state.flags && state.position == NodeState::noPosition) states_.erase(it);
}

void VoxelStream::queue(Key key) {
    if (!mark(key, Pending)) return;
    traceWatched(key, "queued");
    if (!meshWorkers_ || (!meshWorkers_->inFlight.contains(key) && !meshWorkers_->completed.contains(key)))
        unranked_.insert(key);
}

VoxelStream::Candidate VoxelStream::rankPending(const RankingView& view, Key key) const {
    auto result = view.rank(key);
    if (const auto it = states_.find(key); it != states_.end()) {
        result.requested = (it->second.flags & Requested) != 0;
        result.committedDemand = (it->second.flags & Committed) != 0;
    }
    return result;
}

void VoxelStream::prioritize(Key key, bool committedDemand) {
    queue(key);
    const bool wasRequested = hasFlag(key, Requested);
    const bool wasCommitted = hasFlag(key, Committed);
    const bool boosted = committedDemand && !wasCommitted && committedCount_ < 32;
    if (wasRequested && !boosted) return;
    if (!wasRequested) mark(key, Requested);
    if (boosted) {
        mark(key, Committed);
        priorityRequeue_ = true;
    }
    if (!rankingView_ || unranked_.contains(key)) return;
    // 只计算一次几何排名；提权前后只修改需求标志。
    auto& waiting = resident_.contains(key) ? waitingRefresh_ : waitingMissing_;
    if (auto entry = findWaiting(waiting, key); entry != waiting.end()) {
        entry->requested = true;
        entry->committedDemand = wasCommitted || boosted;
    }
}

void VoxelStream::descendScopedFocus(const RankingView& view, Key seed, std::size_t& budget, bool& newFocusedDemand) {
    if (!store_ || seed.lod == 0 || budget == 0 || pendingCount_ >= 512) return;
    const double focalPx = std::max(1.0, double(view.camera.verticalProjectionScale) * 540.0);
    const double radius = config_.lodRadiusChunks * 16.0;
    std::vector<Key> stack{seed};
    unsigned steps = 0u;
    while (!stack.empty() && budget > 0 && pendingCount_ < 512 && steps < 64u) {
        ++steps;
        const auto cur = stack.back();
        stack.pop_back();
        if (cur.lod == 0) continue;
        std::vector<Key> visibleChildren;
        std::vector<Key> toProbe;
        visibleChildren.reserve(8);
        toProbe.reserve(8);
        std::vector<Candidate> childRanks;
        childRanks.reserve(8);
        for (unsigned oct = 0; oct < 8; ++oct) {
            const auto child = childOf(cur, static_cast<std::uint8_t>(oct));
            if (corrupt_.contains(child) || deferred_.contains(child) || absent_.contains(child)) continue;
            const auto r = view.rank(child);
            if (r.outsideView) continue;
            const auto lo = blockOrigin(child);
            const double side = 32u << child.lod;
            const double dx = view.camera.x - std::clamp(view.camera.x, double(lo[0]), lo[0] + side);
            const double dy = view.camera.y - std::clamp(view.camera.y, double(lo[1]), lo[1] + side);
            const double dz = view.camera.z - std::clamp(view.camera.z, double(lo[2]), lo[2] + side);
            const double distSq = dx * dx + dy * dy + dz * dz;
            if (distSq > radius * radius) continue;
            visibleChildren.push_back(child);
            childRanks.push_back(r);
            if (!resident_.contains(child) && !hasFlag(child, Pending)) {
                toProbe.push_back(child);
            }
        }
        if (visibleChildren.empty()) continue;
        std::unordered_set<Key, lod::v2::NodeKeyHash> existingSet;
        if (!toProbe.empty()) {
            const auto found = store_->existingKeys(toProbe);
            existingSet.insert(found.begin(), found.end());
        }
        for (std::size_t i = 0; i < visibleChildren.size() && budget > 0 && pendingCount_ < 512; ++i) {
            const auto child = visibleChildren[i];
            const bool isResident = resident_.contains(child);
            const bool isPending = hasFlag(child, Pending);
            if (!isResident && !isPending) {
                if (!existingSet.contains(child)) continue;
                const bool wasRequested = hasFlag(child, Requested);
                prioritize(child);
                if (!wasRequested) scopedDescended_.insert(child);
                newFocusedDemand = true;
                --budget;
            }
            if (child.lod > 0) {
                const auto lo = blockOrigin(child);
                const double side = 32u << child.lod;
                const double dx = view.camera.x - std::clamp(view.camera.x, double(lo[0]), lo[0] + side);
                const double dy = view.camera.y - std::clamp(view.camera.y, double(lo[1]), lo[1] + side);
                const double dz = view.camera.z - std::clamp(view.camera.z, double(lo[2]), lo[2] + side);
                const double distSq = std::max(1.0, dx * dx + dy * dy + dz * dz);
                const double scale = double(1u << child.lod);
                const double errPxSq = (scale * focalPx) * (scale * focalPx) / distSq;
                // Only continue descending when the zoomed screen error actually warrants finer detail.
                if (errPxSq > 2.25 && (childRanks[i].focusCenter || child.lod >= 2)) {
                    stack.push_back(child);
                }
            }
        }
    }
}

void VoxelStream::rankWaiting(const Camera& camera) {
    // Recompute geometry in place. Refill only the bounded sorted prefix at dispatch.
    if (!rankingView_ || priorityChanged(rankingView_->camera, camera, 32)) {
        rankingView_.emplace(camera);
        for (auto* waiting : {&waitingMissing_, &waitingRefresh_})
            for (auto& candidate : *waiting) candidate = rankPending(*rankingView_, candidate.key);
    }
    for (const auto key : unranked_)
        addWaiting(rankPending(*rankingView_, key), resident_.contains(key));
    unranked_.clear();
}

VoxelStream::Ranked::iterator VoxelStream::findWaiting(Ranked& waiting, Key key) {
    const auto state = states_.find(key);
    if (state == states_.end() || state->second.position == NodeState::noPosition ||
        state->second.refresh != (&waiting == &waitingRefresh_)) return waiting.end();
    return waiting.begin() + state->second.position;
}

void VoxelStream::addWaiting(Candidate candidate, bool refresh) {
    auto& waiting = refresh ? waitingRefresh_ : waitingMissing_;
    waiting.push_back(candidate);
    auto& state = states_.at(candidate.key);
    state.position = waiting.size() - 1;
    state.refresh = refresh;
}

void VoxelStream::eraseWaiting(Ranked& waiting, Ranked::iterator position) {
    const auto erased = position->key;
    if (position != std::prev(waiting.end())) {
        *position = waiting.back();
        states_.at(position->key).position = position - waiting.begin();
    }
    waiting.pop_back();
    const auto state = states_.find(erased);
    state->second.position = NodeState::noPosition;
    if (!state->second.flags) states_.erase(state);
}

void VoxelStream::forgetWaiting(Key key) {
    const auto state = states_.find(key);
    if (state == states_.end() || state->second.position == NodeState::noPosition) return;
    auto& waiting = state->second.refresh ? waitingRefresh_ : waitingMissing_;
    eraseWaiting(waiting, waiting.begin() + state->second.position);
}

void VoxelStream::trimMisses(const Camera& camera) {
    constexpr std::size_t highWater = maxAbsent * 3 / 4;
    constexpr std::size_t target = maxAbsent * 2 / 3;
    const double reach = config_.lodRadiusChunks * 16.0 * 1.25;
    const auto distanceSq = [&](Key key) {
        const auto origin = blockOrigin(key);
        const double width = 32u << key.lod;
        const auto gap = [width](double eye, double low) { return eye - std::clamp(eye, low, low + width); };
        const double x = gap(camera.x, origin[0]), y = gap(camera.y, origin[1]), z = gap(camera.z, origin[2]);
        return x*x + y*y + z*z;
    };
    const auto trim = [&](KeySet& keys, auto onErase) {
        if (keys.size() <= highWater) return;
        std::erase_if(keys, [&](Key key) {
            if (distanceSq(key) <= reach * reach) return false;
            onErase(key);
            return true;
        });
        if (keys.size() <= highWater) return;
        // Keep the closest entries, with enough headroom to amortize the next pass.
        std::vector<std::pair<double, Key>> byDistance;
        byDistance.reserve(keys.size());
        for (const auto key : keys) byDistance.emplace_back(distanceSq(key), key);
        const auto firstEviction = byDistance.begin() + target;
        std::nth_element(byDistance.begin(), firstEviction, byDistance.end());
        for (auto it = firstEviction; it != byDistance.end(); ++it) {
            keys.erase(it->second);
            onErase(it->second);
        }
    };
    trim(absent_, [&](Key key) {
        if (!hasFlag(key, Pending)) unmark(key, Requested);
    });
    trim(directLeafRequests_, [](Key) {});
    if (absent_.size() < maxAbsent) absenceOverflow_ = false;
}

bool VoxelStream::hasSavedSourceDetailMiss() const {
    return std::ranges::any_of(savedSourceMisses_, [](Key key) { return key.lod != kMaxNodeLod; });
}

bool VoxelStream::savedMissBefore(const Candidate& a, const Candidate& b) {
    const bool aDetail = a.key.lod != kMaxNodeLod, bDetail = b.key.lod != kMaxNodeLod;
    return aDetail != bDetail ? aDetail : CandidateOrder{}(a, b);
}

void VoxelStream::rebuildSavedHeap(const RankingView& view) {
    savedMissHeap_.clear();
    savedMissHeap_.reserve(1024);
    for (const auto key : savedSourceMisses_) savedMissHeap_.push_back(rankPending(view, key));
    std::ranges::make_heap(savedMissHeap_, savedMissBefore);
    savedMissView_ = view.camera;
}

void VoxelStream::offerSavedMiss(const RankingView& view, Key key) {
    constexpr std::size_t maxSourceMisses = 1024;
    if (savedSourceMisses_.contains(key)) return;
    if (savedSourceMisses_.size() < maxSourceMisses) {
        savedSourceMisses_.insert(key);
        savedMissView_.reset();
        return;
    }
    const auto rankInputs = [](const Camera& camera) {
        return std::tie(camera.x, camera.y, camera.z, camera.forwardX, camera.forwardY, camera.forwardZ,
                        camera.verticalProjectionScale, camera.aspectRatio);
    };
    if (!savedMissView_ || rankInputs(*savedMissView_) != rankInputs(view.camera)) rebuildSavedHeap(view);
    auto candidate = rankPending(view, key);
    if (!savedMissBefore(candidate, savedMissHeap_.front())) return;
    savedSourceMisses_.insert(key);
    savedSourceMisses_.erase(savedMissHeap_.front().key);
    std::ranges::pop_heap(savedMissHeap_, savedMissBefore);
    savedMissHeap_.back() = candidate;
    std::ranges::push_heap(savedMissHeap_, savedMissBefore);
}

std::vector<lod::v2::NodeKey> VoxelStream::takeSavedSourceMisses(const Camera& camera, std::vector<Key>* directLeafMisses) {
    const RankingView view(camera);
    // 每个缺页只计算一次排名，排序比较不再查需求集合或重算视锥。
    std::vector<Candidate> ranked;
    ranked.reserve(savedSourceMisses_.size());
    for (const auto key : savedSourceMisses_) ranked.push_back(rankPending(view, key));
    std::ranges::sort(ranked, savedMissBefore);
    std::vector<Key> keys;
    keys.reserve(ranked.size());
    for (const auto& candidate : ranked) keys.push_back(candidate.key);
    savedSourceMisses_.clear();
    savedMissView_.reset();
    if (directLeafMisses) {
        directLeafMisses->clear();
        std::ranges::copy_if(keys, std::back_inserter(*directLeafMisses),
            [&](Key key) { return directLeafRequests_.contains(key); });
    }
    return keys;
}

void VoxelStream::restoreSavedSourceMisses(const Camera& camera, std::span<const Key> keys) {
    const RankingView view(camera);
    for (const auto key : keys) offerSavedMiss(view, key);
}

void VoxelStream::invalidateDimension(bool clear) {
    // Join builders and the sidecar writer before invalidating their output.
    meshWorkers_.reset();
    invalidatedMeshes_.clear();
    states_.clear();
    pendingCount_ = committedCount_ = 0;
    priorityRequeue_ = false;
    unranked_.clear();
    waitingMissing_.clear();
    waitingRefresh_.clear();
    victimCache_.clear();
    victimView_.reset();
    rankingView_.reset();
    roots_.clear();
    rootBounds_.reset();
    clearingResidents_ |= clear && !resident_.empty();
    if (clear) {
        absent_.clear();
        corrupt_.clear();
        retiring_.clear();
    }
    reset();
    if (config_.dbPath != ":memory:") {
        auto path = config_.dbPath;
        path += ".meshes";
        lod_storage::MeshPageCache(path).invalidateDimension(config_.worldHash, config_.dimension, !clear);
    }
}

void VoxelStream::reset() {
    deferred_.clear();
    victimCache_.clear();
    victimView_.reset();
    for (const auto key : corrupt_) queue(key);
    corrupt_.clear();
    savedSourceMisses_.clear();
    savedMissView_.reset();
    directLeafRequests_.clear();
    for (const auto key : absent_) queue(key);
    absent_.clear();
    absenceOverflow_ = false;
    for (const auto& [key, _] : resident_)
        if (!clearingResidents_ && !retiring_.contains(key)) queue(key);
}

void VoxelStream::prepareSavedLights(std::span<const lod::SubChunkSnapshot* const> sections,
                                    const Camera& camera, const lod::ColorLut& colors) {
    const RankingView view(camera);
    // Preserve single-block lights in the same 64-chunk detail region as the live source.
    const double reach = 16.0 * std::min(64u, config_.lodRadiusChunks);
    std::set<Key> inspected;
    for (const auto* section : sections) {
        const auto leaf = leafKey(config_.worldHash, config_.dimension, *section);
        if (inspected.contains(leaf) || resident_.contains(leaf) || !roots_.contains(rootOf(leaf))) continue;
        const auto candidate = view.rank(leaf);
        if (candidate.outsideView || candidate.distanceInCellsSq > reach * reach) continue;
        if (std::ranges::none_of(section->materialPalette, [&](const auto& name) { return colors.emission(name) != 0; }))
            continue;
        inspected.insert(leaf);
        // A distant lamp can disappear in a coarse cell. Prepare its branch from the
        // committed save, even when the current coarse mesh yields no GPU demand for it.
        for (auto key = leaf; !resident_.contains(key); key = parentKey(key)) {
            if (pendingCount_ >= 1024 && !hasFlag(key, Pending)) break;
            prioritize(key);
            if (key.lod == kMaxNodeLod) break;
        }
    }
}

void VoxelStream::changed(std::span<const Key> keys, const Camera* generatedNear,
                          std::span<const std::array<int, 2>> requestedColumns,
                          const lod_storage::NodeStore::BoundaryMasks& boundaries) {
    const auto refresh = [&](Key key) {
        deferred_.erase(key);
        if (resident_.contains(key) && roots_.contains(rootOf(key))) queue(key);
        if (!meshWorkers_) return;
        if (meshWorkers_->inFlight.contains(key)) invalidatedMeshes_.insert(key);
        if (meshWorkers_->completed.erase(key) && hasFlag(key, Pending)) unranked_.insert(key);
    };
    const double radius = config_.lodRadiusChunks * 16.0;
    const double reach = std::min(128.0, radius);
    unsigned requestedBudget = 32;
    for (auto key : keys) {
        // 提交后唤醒缺键请求；槽满时未记录的请求也不能漏掉提交通知。
        const bool absent = (absent_.erase(key) | corrupt_.erase(key)) != 0;
        if (savedSourceMisses_.erase(key)) savedMissView_.reset();
        if (roots_.contains(rootOf(key))) {
            if (key.lod == kMaxNodeLod || absent || absenceOverflow_) queue(key);
            // 单列请求只提权本次提交涉及的低阶页，不扩大常规预取半径。
            if (generatedNear && requestedBudget && key.lod <= 2 && !requestedColumns.empty()) {
                const auto lo = blockOrigin(key);
                const double side = 32u << key.lod;
                const double dx = generatedNear->x - std::clamp(generatedNear->x, double(lo[0]), lo[0] + side);
                const double dz = generatedNear->z - std::clamp(generatedNear->z, double(lo[2]), lo[2] + side);
                if (dx*dx + dz*dz <= radius*radius && std::ranges::any_of(requestedColumns, [&](const auto& column) {
                    const auto x = std::int64_t{column[0]} * 16, z = std::int64_t{column[1]} * 16;
                    return x >= lo[0] && x < lo[0] + side && z >= lo[2] && z < lo[2] + side;
                })) {
                    prioritize(key, true);
                    traceWatched(key, hasFlag(key, Committed) ? "commit-priority" : "commit-priority-cap");
                    --requestedBudget;
                }
            }
            // 预生成事务完成后直接准备有变化的近端细页，不等绘制端发现缺页。
            if (generatedNear && key.lod <= 2 && pendingCount_ < 256 && !resident_.contains(key)) {
                const auto lo = blockOrigin(key);
                const double side = 32u << key.lod;
                const auto gap = [side](double eye, double low) { return eye - std::clamp(eye, low, low + side); };
                const double x = gap(generatedNear->x, lo[0]), z = gap(generatedNear->z, lo[2]);
                if (x*x + z*z <= reach*reach) prioritize(key);
            }
        }
        refresh(key);
        for (auto parent = key; parent.lod < kMaxNodeLod && parent.lod - key.lod < 3;) {
            parent = parentKey(parent);
            if (residentWater_.contains(parent) || (meshWorkers_ &&
                (meshWorkers_->inFlight.contains(parent) || meshWorkers_->completed.contains(parent))))
                refresh(parent);
        }
        const auto mask = boundaries.find(key);
        const unsigned dirty = mask == boundaries.end() ? 0x3ff : mask->second;
        for (unsigned face = 0; face < 6; ++face) if (dirty & (1u<<face)) refresh(neighbor(key, face));
        if (key.lod <= 1) {
            for (unsigned xFace : {0u,1u}) for (unsigned zFace : {4u,5u})
                if (dirty & (64u << (xFace + 2*(zFace-4)))) refresh(neighbor(neighbor(key,xFace),zFace));
        }
    }
}

bool VoxelStream::publish(const Camera& camera, const lod::ColorLut& colors) {
    // Drain removals through the normal backpressure-aware GPU queue before admitting fresh pages.
    if (clearingResidents_) {
        for (unsigned i = 0; i < 24 && !resident_.empty(); ++i) {
            const auto key = resident_.begin()->first;
            const bool accepted = config_.hasMeshOutput() ? config_.deliverMesh(config_.worldEpoch, key, nullptr, {}, colors)
                                                     : config_.nodeOutput(config_.worldEpoch, key, nullptr, {}, colors);
            if (!accepted) return false;
            resident_.erase(resident_.begin());
        }
        if (!resident_.empty()) return true;
        residentWater_.clear();
        bytes_ = 0;
        clearingResidents_ = false;
    }
    constexpr double side = 32u << kMaxNodeLod;
    const double radius = config_.lodRadiusChunks * 16.0;
    const auto grid = [](double block) { return static_cast<int>(std::floor(block / side)); };
    const int minY = config_.sectionRange ? config_.sectionRange->first * 16 : std::clamp(camera.minY, -524288, 524287);
    const int maxY = config_.sectionRange
                         ? (config_.sectionRange->last + 1) * 16 - 1
                         : static_cast<int>(std::clamp<std::int64_t>(std::int64_t{camera.maxY} - 1, -524288, 524287));
    const std::array bounds{grid(camera.x - radius), grid(camera.x + radius), grid(minY), grid(maxY),
                            grid(camera.z - radius), grid(camera.z + radius)};
    if (rootBounds_ != bounds) {
        rootBounds_ = bounds;
        KeySet roots;
        for (int y = bounds[2]; y <= bounds[3]; ++y)
            for (int z = bounds[4]; z <= bounds[5]; ++z)
                for (int x = bounds[0]; x <= bounds[1]; ++x)
                    roots.insert({config_.worldHash, config_.dimension, kMaxNodeLod, x, y, z});
        for (auto key : roots)
            if (!roots_.contains(key)) queue(key);
        // 回到范围内时，尚未成功撤下的页可能错过了范围外的编辑。
        for (const auto key : retiring_)
            if (roots.contains(rootOf(key)) && !roots_.contains(rootOf(key))) queue(key);
        roots_ = std::move(roots);
        const auto outside = [&](Key key) { return !roots_.contains(rootOf(key)); };
        for (const auto& [key, _] : resident_)
            if (outside(key)) retiring_.insert(key);
        std::erase_if(retiring_, [&](Key key) { return !outside(key); });
        std::erase_if(states_, [&](const auto& entry) {
            if (!outside(entry.first)) return false;
            pendingCount_ -= (entry.second.flags & Pending) != 0;
            committedCount_ -= (entry.second.flags & Committed) != 0;
            return true;
        });
        std::erase_if(absent_, outside);
        std::erase_if(corrupt_, outside);
        if (std::erase_if(savedSourceMisses_, outside)) savedMissView_.reset();
        std::erase_if(deferred_, outside);
        std::erase_if(unranked_, outside);
        std::erase_if(directLeafRequests_, outside);
        std::erase_if(scopedDescended_, outside);
        for (auto* waiting : {&waitingMissing_, &waitingRefresh_}) {
            std::erase_if(*waiting, [&](const Candidate& candidate) { return outside(candidate.key); });
            for (std::size_t i = 0; i < waiting->size(); ++i) states_.at((*waiting)[i].key).position = i;
        }
        if (meshWorkers_) meshWorkers_->discardQueuedOutside(roots_);
    }
    trimMisses(camera);
    const auto now = std::chrono::steady_clock::now();
    const bool scoped = camera.verticalProjectionScale > kScopedProjectionScale;
    const bool viewChanged = priorityChanged(admissionView_, camera, 64);
    if (viewChanged) {
        deferred_.clear();
        admissionView_ = camera;
    }
    const RankingView view(camera);
    const bool boosted = std::exchange(priorityRequeue_, false);
    if (meshWorkers_ && (viewChanged || boosted)) meshWorkers_->returnQueuedJobs(unranked_);
    // Prune stale spyglass-descended speculative pages when panning away or exiting spyglass.
    if (!scopedDescended_.empty() && (!scoped || viewChanged)) {
        for (auto it = scopedDescended_.begin(); it != scopedDescended_.end();) {
            const auto key = *it;
            const bool drop = !scoped || view.rank(key).outsideView;
            if (!drop) { ++it; continue; }
            if (hasFlag(key, Pending) && !resident_.contains(key) &&
                (!meshWorkers_ || (!meshWorkers_->inFlight.contains(key) && !meshWorkers_->completed.contains(key)))) {
                forgetWaiting(key);
                unranked_.erase(key);
                unmark(key, Pending);
                unmark(key, Requested);
            } else if (!scoped) {
                unmark(key, Requested);
            }
            it = scopedDescended_.erase(it);
        }
    }
    bool newFocusedDemand = false;
    std::size_t scopedDescentBudget = (scoped && config_.prefetchCachedChildren) ? 192u : 0u;
    if (config_.nodeRequests)
        for (auto key : config_.nodeRequests(config_.worldEpoch)) {
            if (key.lod > kMaxNodeLod || !roots_.contains(rootOf(key))) continue;
            const auto initialKey = key;
            // 只记直接细页反馈；祖先与预取页仍可补读，但不能触发宿主生成。
            const bool newDirectLeaf = config_.savedColumnsWithoutRecords && savedSourceDemand_ && key.lod == 0 &&
                !deferred_.contains(key) && directLeafRequests_.size() < maxAbsent &&
                directLeafRequests_.insert(key).second;
            // A resident mesh can still be missing source samples at a shore or chunk edge.
            if (newDirectLeaf && (absent_.contains(key) || resident_.contains(key)))
                offerSavedMiss(view, key);
            while (!resident_.contains(key)) {
                if (corrupt_.contains(key)) {
                    if (key.lod == kMaxNodeLod) break;
                    key = parentKey(key);
                    continue;
                }
                if (absent_.contains(key)) {
                    // 首次 GPU 需求可提升已确认的预取缺键，但重复反馈不重开存档补读。
                    if (savedSourceDemand_ && mark(key, Requested))
                        offerSavedMiss(view, key);
                } else if (!deferred_.contains(key)) {
                    newFocusedDemand |= scoped && !hasFlag(key, Requested) && !view.rank(key).outsideView;
                    scopedDescended_.erase(key);
                    prioritize(key);
                }
                if (key.lod == kMaxNodeLod) break;
                key = parentKey(key);
            }
            // Voxy-style direct descent: when zoomed in with a spyglass, immediately descend
            // down the crosshair cone in LMDB metadata so LOD4 -> LOD0 queues in 1 tick instead of 4 round-trips.
            if (scopedDescentBudget > 0 && initialKey.lod > 0 && !view.rank(initialKey).outsideView) {
                descendScopedFocus(view, initialKey, scopedDescentBudget, newFocusedDemand);
            }
        }
    if (meshWorkers_) {
        // 放大或新焦点反馈可以让未开工页重排，不必排在旧视角的 FIFO 后面。
        if (newFocusedDemand) meshWorkers_->returnQueuedJobs(unranked_);
        meshWorkers_->collect();
        for (auto it = meshWorkers_->completed.begin(); it != meshWorkers_->completed.end();) {
            const auto key = it->first;
            const bool invalid = invalidatedMeshes_.erase(key) != 0;
            const bool pending = hasFlag(key, Pending);
            if (invalid && pending) {
                traceWatched(key, "build-invalidated");
                unranked_.insert(key);
            } else if (pending) traceWatched(key, "build-complete");
            if (invalid || !pending) it = meshWorkers_->completed.erase(it);
            else ++it;
        }
        std::erase_if(invalidatedMeshes_, [&](Key key) { return !meshWorkers_->inFlight.contains(key); });
    }

    const auto retire = [&](Key key) {
        const bool accepted = meshWorkers_ ? config_.deliverMesh(config_.worldEpoch, key, nullptr, {}, colors)
                                           : config_.nodeOutput(config_.worldEpoch, key, nullptr, {}, colors);
        if (!accepted) return false;
        residentWater_.erase(key);
        if (auto entry = resident_.extract(key); entry) {
            bytes_ -= entry.mapped();
            if (auto rank = findWaiting(waitingRefresh_, key); rank != waitingRefresh_.end()) {
                const auto candidate = *rank;
                eraseWaiting(waitingRefresh_, rank);
                addWaiting(candidate, false);
            }
        }
        return true;
    };
    bool deliveryBlocked = false;
    for (unsigned i = 0; i < 24 && !retiring_.empty(); ++i) {
        const auto key = *retiring_.begin();
        if (!retire(key)) {
            if (!meshWorkers_) return false;
            // 保持退役与交付顺序，但允许空闲网格槽继续准备新页。
            deliveryBlocked = true;
            break;
        }
        retiring_.erase(key);
        deferred_.clear();
    }

    // An ancestor covers its descendants at a lower distance in cell units and wins ties.
    const auto evictionPriority = [](const Candidate& a, const Candidate& b) {
        if (a.outsideView != b.outsideView) return !a.outsideView;
        if (a.distanceInCellsSq != b.distanceInCellsSq) return a.distanceInCellsSq < b.distanceInCellsSq;
        return a.key.lod > b.key.lod;
    };
    const auto keepBefore = [&](const Candidate& a, const Candidate& b) {
        if (evictionPriority(a, b)) return true;
        if (evictionPriority(b, a)) return false;
        return a.key < b.key;
    };
    if (victimView_ && priorityChanged(*victimView_, camera, 64)) {
        victimCache_.clear();
        victimView_.reset();
    }
    constexpr std::size_t kVictimWindow = 1024;
    const auto ensureVictims = [&] {
        // Trim stale entries from the tail first.
        while (!victimCache_.empty() && !resident_.contains(victimCache_.back().key)) {
            victimCache_.pop_back();
        }
        if (!victimCache_.empty()) return;
        victimCache_.clear();
        victimCache_.reserve(resident_.size());
        for (const auto& [key, _] : resident_) {
            if (key.lod < kMaxNodeLod) victimCache_.push_back(view.rank(key));
        }
        victimWindowTruncated_ = victimCache_.size() > kVictimWindow;
        if (victimWindowTruncated_) {
            // Move the worst kVictimWindow candidates to the prefix in O(N), then sort them
            // so back() is always the worst victim (matching full sort order).
            auto worseFirst = [&](const Candidate& a, const Candidate& b) { return keepBefore(b, a); };
            std::nth_element(victimCache_.begin(), victimCache_.begin() + kVictimWindow, victimCache_.end(), worseFirst);
            victimCache_.resize(kVictimWindow);
        }
        std::ranges::sort(victimCache_, keepBefore);
        victimView_ = camera;
    };
    const auto maxNodes = config_.nodeStreamMaxNodes;
    const auto overLimit = [&] {
        return bytes_ > config_.nodeStreamBudgetBytes || resident_.size() > maxNodes;
    };

    // A lower live budget or node-count cap must also retire idle fine pages. Keep roots and cap queue work per tick.
    // For large resident sets (>= 1024 nodes), trim a 3% headroom band to prevent thrashing every tick.
    if (overLimit() && !deliveryBlocked) {
        const bool largeSet = resident_.size() >= 1024 && maxNodes >= 1024;
        const std::size_t targetNodes = largeSet ? (maxNodes - maxNodes / 32) : maxNodes;
        const std::size_t targetBytes = largeSet ? (config_.nodeStreamBudgetBytes - config_.nodeStreamBudgetBytes / 32)
                                                 : config_.nodeStreamBudgetBytes;
        const auto needsTrim = [&] { return bytes_ > targetBytes || resident_.size() > targetNodes; };
        const unsigned trimCap = largeSet ? 64u : 24u;
        for (unsigned i = 0; i < trimCap && needsTrim(); ++i) {
            ensureVictims();
            if (victimCache_.empty()) break;
            const auto victim = victimCache_.back().key;
            victimCache_.pop_back();
            if (!resident_.contains(victim)) continue;
            if (!retire(victim)) return false;
        }
        if (overLimit()) {
            ensureVictims();
            if (!victimCache_.empty()) return true;
        }
    }
    const auto canAdmit = [&](Key key, std::size_t size) {
        const auto budget = config_.nodeStreamBudgetBytes;
        if (key.lod == kMaxNodeLod || resident_.contains(key) ||
            (bytes_ <= budget && size <= budget - bytes_ && resident_.size() < maxNodes)) return true;
        const auto incoming = view.rank(key);
        for (int attempt = 0; attempt < 2; ++attempt) {
            ensureVictims();
            auto projectedBytes = bytes_ + size;
            auto projectedNodes = resident_.size() + 1;
            bool stoppedEarly = false;
            std::size_t validVictims = 0;
            for (auto victim = victimCache_.rbegin(); victim != victimCache_.rend(); ++victim) {
                if (!evictionPriority(incoming, *victim)) {
                    stoppedEarly = true;
                    break;
                }
                if (auto r = resident_.find(victim->key); r != resident_.end()) {
                    ++validVictims;
                    projectedBytes -= r->second;
                    --projectedNodes;
                }
                if (projectedBytes <= budget && projectedNodes <= maxNodes) return true;
            }
            // If we exhausted a shrunk victimCache_ without hitting a higher-priority node, rebuild once.
            if (stoppedEarly || (victimWindowTruncated_ && validVictims == kVictimWindow) ||
                victimCache_.size() >= resident_.size()) break;
            victimCache_.clear();
        }
        return false;
    };
    const auto defer = [&](Key key) {
        deferred_.insert(key);
        unmark(key, Pending);
        unmark(key, Requested);
        unmark(key, Committed);
        directLeafRequests_.erase(key);
        scopedDescended_.erase(key);
    };
    const auto hasWaiting = [&] { return !unranked_.empty() || !waitingMissing_.empty() || !waitingRefresh_.empty(); };
    if ((!meshWorkers_ || meshWorkers_->completed.empty()) &&
        (!hasWaiting() || (meshWorkers_ && !meshWorkers_->jobSlots())))
        return (!deliveryBlocked && !retiring_.empty()) || (meshWorkers_ && meshWorkers_->ready());

    const auto deliver = [&](const Candidate& candidate, MeshWorkers::Result* built) {
        const auto key = candidate.key;
        if (built && built->error) std::rethrow_exception(built->error);
        const auto node = built ? std::optional<VoxelNode>{} : store_->get(key);
        const bool present = built ? bool(built->page) : bool(node);
        if (!present) {
            if (resident_.contains(key)) {
                if (!retire(key)) return false;
                deferred_.clear();
            }
            const bool corrupt = built ? built->corrupt : store_->contains(key);
            if (corrupt) {
                if (corrupt_.insert(key).second && config_.log)
                    config_.log(std::format("LOD cache record unreadable: lod={} x={} y={} z={}", key.lod, key.x, key.y, key.z));
            } else {
                traceWatched(key, "missing");
                // 损坏不是缺键，不能因为坏缓存而要求宿主生成区块。
                if (absent_.size() < maxAbsent) absent_.insert(key);
                else absenceOverflow_ = true;
                if (savedSourceDemand_) offerSavedMiss(view, key);
            }
        } else {
            const auto size = built ? built->bytes : nodeBytes(*node);
            const auto budget = config_.nodeStreamBudgetBytes;
            if (!canAdmit(key,size)) {
                traceWatched(key,"budget-deferred");
                if (built) meshWorkers_->completed.erase(key);
                else forgetWaiting(candidate.key);
                defer(key);
                return true;
            }
            if (built) {
                const auto& page = *built->page;
                const bool highPriority = scoped && !candidate.outsideView && (candidate.focusCenter || candidate.requested);
                if (!config_.deliverMesh(config_.worldEpoch, key, std::shared_ptr<const lod::v2::NodeQuadMesh>(built->page, &page.mesh), page.styles, colors, highPriority)) {
                    traceWatched(key, "delivery-backpressure");
                    return false;
                }
                traceWatched(key, page.mesh.hasGeometry() ? "delivered" : "delivered-meshless");
                if (config_.traceLodStreaming && config_.log && (key.lod >= 3 || watches(key))) {
                    const auto us = [](auto duration) { return std::chrono::duration_cast<std::chrono::microseconds>(duration).count(); };
                    config_.log(std::format("lod page lod={} x={} y={} z={} hit={} read_us={} mesh_us={} enqueue_us={} quads={}",
                        key.lod, key.x, key.y, key.z, built->cacheHit, us(built->read), us(built->mesh),
                        us(MeshWorkers::Clock::now() - built->requested), page.mesh.totalQuads()));
                }
            } else {
                std::array<std::optional<VoxelNode>, 6> owned;
                NodeNeighbors halo;
                if (!node->knownEmpty) {
                    for (unsigned face = 0; face < owned.size(); ++face) {
                        owned[face] = store_->get(neighbor(key, face));
                        if (!owned[face]) continue;
                        halo.presentMask |= static_cast<std::uint8_t>(1u << face);
                        halo.faces[face] = &*owned[face];
                    }
                }
                if (!config_.nodeOutput(config_.worldEpoch, key, &*node, halo, colors)) return false;
                forgetWaiting(candidate.key);
            }
            if (built && key.lod) {
                if (!built->page->mesh.channels[static_cast<unsigned>(MaterialChannel::Water)].empty()) residentWater_.insert(key);
                else residentWater_.erase(key);
            }
            auto& prior = resident_[key];
            if (size < prior) deferred_.clear();
            bytes_ -= prior;
            prior = size;
            bytes_ += prior;

            if (config_.prefetchCachedChildren && key.lod != 0 &&
                bytes_ < budget - budget / 4 && resident_.size() + (resident_.size() / 8) < maxNodes &&
                pendingCount_ < 256) {
                const auto mask = built ? built->page->mesh.childMask : node->childMask;
                const double baseReach = 128.0 * (1u << (key.lod - 1));
                const double width = 32u << (key.lod - 1);
                for (unsigned oct = 0; oct < 8; ++oct) {
                    if (pendingCount_ >= 256) break;
                    if (!(mask & (1u << oct))) continue;
                    const auto child = childOf(key, static_cast<std::uint8_t>(oct));
                    if (resident_.contains(child) || absent_.contains(child) || deferred_.contains(child)) continue;
                    const auto childRank = view.rank(child);
                    if (childRank.outsideView) continue;
                    const auto origin = blockOrigin(child);
                    const auto gap = [width](double eye, double lo) { return eye - std::clamp(eye, lo, lo + width); };
                    const double dx = gap(camera.x, origin[0]), dy = gap(camera.y, origin[1]), dz = gap(camera.z, origin[2]);
                    // Extend look-ahead prefetch slightly along the center sightline so raising a spyglass hits resident/hot detail.
                    const double cx = origin[0] + width * 0.5 - camera.x, cy = origin[1] + width * 0.5 - camera.y, cz = origin[2] + width * 0.5 - camera.z;
                    const double depth = view.forward > 0.01 ? (cx * camera.forwardX + cy * camera.forwardY + cz * camera.forwardZ) / view.forward : 0.0;
                    const double perpSq = std::max(0.0, cx * cx + cy * cy + cz * cz - depth * depth);
                    const double centerLim = std::max(0.0, depth) * view.coneScale * 0.30 + 0.8660254038 * width;
                    const bool onSightline = depth > 0.0 && view.coneScale > 0.0 && perpSq <= centerLim * centerLim;
                    const double reach = std::min(radius, baseReach * (onSightline ? 1.75 : 1.0));
                    // 父页交付即准备视锥内近处细页，不等 GPU 回传；身后与远端按实际屏幕误差请求。
                    if (dx*dx + dy*dy + dz*dz <= reach*reach) queue(child);
                }
            }
        }
        unmark(key, Pending);
        scopedDescended_.erase(key);
        if (built) meshWorkers_->completed.erase(key);
        else if (!node) forgetWaiting(candidate.key);
        unmark(key, Committed);
        // 保留有界负缓存内的需求优先级，等存档导入或预生成提交唤醒。
        if (present || !absent_.contains(key)) {
            unmark(key, Requested);
            directLeafRequests_.erase(key);
        }
        // 接收后再回收预算；回收受阻不能重复提交已接收的页。
        if (present) {
            while (overLimit()) {
                ensureVictims();
                if (victimCache_.empty()) break;
                const auto victim = victimCache_.back().key;
                victimCache_.pop_back();
                if (!resident_.contains(victim)) continue;
                if (!retire(victim)) {
                    retiring_.insert(victim);
                    return false;
                }
            }
        }
        return true;
    };

    const auto select = [](const auto& missing, const auto& refresh, auto& batch, std::size_t capacity) {
        const auto repairs = refreshQuota(capacity, missing.size(), refresh.size());
        const auto admissions = std::min(missing.size(), capacity - repairs);
        auto out = std::copy_n(missing.begin(), admissions, batch.begin());
        out = std::copy_n(refresh.begin(), repairs, out);
        return static_cast<std::size_t>(out - batch.begin());
    };
    const std::size_t activeBatchCap = scoped ? scopedBatchCapacity : batchCapacity;
    std::array<Candidate, scopedBatchCapacity> batch;
    if (!deliveryBlocked && meshWorkers_ && !meshWorkers_->completed.empty()) {
        // 完成表独立且有界；即使提交槽满或下游拒绝，也不用重排等待队列。
        std::vector<Candidate> missing, refresh;
        missing.reserve(meshWorkers_->completed.size());
        refresh.reserve(meshWorkers_->completed.size());
        for (const auto& [key, _] : meshWorkers_->completed) {
            if (resident_.contains(key)) refresh.push_back(rankPending(view, key));
            else missing.push_back(rankPending(view, key));
        }
        const auto order = CandidateOrder{};
        std::ranges::sort(missing, order);
        std::ranges::sort(refresh, order);
        const auto count = select(std::span{missing}, std::span{refresh}, batch, activeBatchCap);
        for (std::size_t i = 0; i < count; ++i) {
            if (!deliver(batch[i], &meshWorkers_->completed.at(batch[i].key))) {
                // 回压阻止本轮继续交付，不应阻止空闲工作槽准备下一页。
                deliveryBlocked = true;
                break;
            }
        }
    }

    std::optional<Key> discarded;
    if (deliveryBlocked && meshWorkers_ && meshWorkers_->resultsSaturated() && hasWaiting()) {
        rankWaiting(camera);
        const auto before = CandidateOrder{};
        const Candidate* best = nullptr;
        for (const auto* waiting : {&waitingMissing_, &waitingRefresh_}) {
            const auto first = std::ranges::min_element(*waiting, before);
            if (first != waiting->end() && (!best || before(*first, *best))) best = &*first;
        }
        std::optional<Candidate> worst;
        for (const auto& [key, result] : meshWorkers_->completed) {
            if (result.error || key.lod == kMaxNodeLod) continue;
            const auto candidate = rankPending(view, key);
            if (!worst || before(*worst, candidate)) worst = candidate;
        }
        if (best && worst && before(*best, *worst)) {
            // Keep the pending request. Rebuild only when it becomes competitive again.
            discarded = worst->key;
            meshWorkers_->completed.erase(worst->key);
        }
    }

    const auto slots = meshWorkers_ ? std::min(meshWorkers_->jobSlots(), activeBatchCap) : activeBatchCap;
    if (slots && hasWaiting()) {
        rankWaiting(camera);
        const auto repairs = refreshQuota(slots, waitingMissing_.size(), waitingRefresh_.size());
        const bool alternate = slots == 1 && !waitingMissing_.empty() && !waitingRefresh_.empty();
        const auto preparePrefix = [&](const Ranked& waiting, std::span<Candidate> target) {
            if (target.empty()) return;
            dispatchScratch_.assign(waiting.begin(), waiting.end());
            const auto end = dispatchScratch_.begin() + target.size();
            if (end != dispatchScratch_.end())
                std::nth_element(dispatchScratch_.begin(), end, dispatchScratch_.end(), CandidateOrder{});
            std::sort(dispatchScratch_.begin(), end, CandidateOrder{});
            std::copy_n(dispatchScratch_.begin(), target.size(), target.begin());
        };
        const auto admissions = std::min(waitingMissing_.size(), slots - repairs);
        const auto count = admissions + repairs;
        if (alternate && singleSlotRefresh_) preparePrefix(waitingRefresh_, std::span(batch).first(1));
        else {
            preparePrefix(waitingMissing_, std::span(batch).first(admissions));
            preparePrefix(waitingRefresh_, std::span(batch).subspan(admissions, repairs));
        }
        if (alternate) singleSlotRefresh_ = !singleSlotRefresh_;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& candidate = batch[i];
            if (meshWorkers_) {
                if (!canAdmit(candidate.key,sizeof(lod_storage::MeshPage))) {
                    forgetWaiting(candidate.key);
                    defer(candidate.key);
                    continue;
                }
                if (!meshWorkers_->submit(candidate.key, now)) break;
                traceWatched(candidate.key, "build-dispatched");
                forgetWaiting(candidate.key);
            } else if (!deliver(candidate, nullptr)) return false;
        }
    }
    if (discarded) unranked_.insert(*discarded);
    trimMisses(camera);
    if (meshWorkers_) {
        const bool burst = scoped && (!meshWorkers_->inFlight.empty() || !waitingMissing_.empty());
        meshWorkers_->setBurstPriority(burst);
    }
    if (!meshWorkers_) return hasPendingWork();
    return meshWorkers_->ready() ||
        (!deliveryBlocked && (!retiring_.empty() || (meshWorkers_->jobSlots() && hasWaiting())));
}
} // namespace horizon::lod_engine
