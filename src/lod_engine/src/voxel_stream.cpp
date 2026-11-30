#include "horizon/lod_engine/voxel_stream.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace horizon::lod_engine {
using namespace lod::v2;
namespace {
constexpr std::array<std::array<int, 3>, 6> delta{
    {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}}};
NodeKey neighbor(NodeKey key, unsigned face) {
    key.x += delta[face][0];
    key.y += delta[face][1];
    key.z += delta[face][2];
    return key;
}
NodeKey rootOf(NodeKey key) {
    while (key.lod < kMaxNodeLod)
        key = parentKey(key);
    return key;
}
std::size_t nodeBytes(const VoxelNode& node) {
    auto bytes = sizeof(node) + node.words.size() * 8 + node.palette.size() * sizeof(Voxel);
    for (const auto* names : {&node.materialPalette, &node.biomePalette})
        for (const auto& s : *names)
            bytes += sizeof(s) + s.size();
    return bytes;
}
} // namespace
VoxelStream::VoxelStream(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config)
    : store_(std::move(store)), config_(config) {
}
void VoxelStream::reset() {
    deferred_.clear();
    for (const auto& [k, _] : resident_)
        pending_.insert(k);
}
void VoxelStream::changed(std::span<const Key> keys) {
    for (auto k : keys) {
        deferred_.erase(k);
        if (resident_.contains(k) || roots_.contains(k))
            pending_.insert(k);
        for (unsigned f = 0; f < 6; ++f) {
            auto adjacent = neighbor(k, f);
            if (resident_.contains(adjacent))
                pending_.insert(adjacent);
        }
    }
}
bool VoxelStream::publish(const Camera& camera, const lod::ColorLut& colors) {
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
        std::set<Key> roots;
        for (int y = bounds[2]; y <= bounds[3]; ++y)
            for (int z = bounds[4]; z <= bounds[5]; ++z)
                for (int x = bounds[0]; x <= bounds[1]; ++x)
                    roots.insert({config_.worldHash, config_.dimension, kMaxNodeLod, x, y, z});
        for (auto k : roots)
            if (!roots_.contains(k))
                pending_.insert(k);
        roots_ = std::move(roots);
        for (const auto& [k, _] : resident_)
            if (!roots_.contains(rootOf(k)))
                retiring_.insert(k);
        std::erase_if(retiring_, [&](auto k) { return roots_.contains(rootOf(k)); });
        std::erase_if(pending_, [&](auto k) { return !roots_.contains(rootOf(k)); });
    }
    const auto now = std::chrono::steady_clock::now();
    // The GPU repeats unsatisfied misses every frame. Retry promptly on re-aim or movement,
    // otherwise periodically recheck denials without re-reading the same disk page every frame.
    if (now >= nextAdmission_ || std::abs(admissionView_.verticalProjectionScale-camera.verticalProjectionScale)>0.1 ||
        std::hypot(camera.x-admissionView_.x,camera.y-admissionView_.y,camera.z-admissionView_.z)>8 ||
        std::hypot(camera.forwardX-admissionView_.forwardX,camera.forwardY-admissionView_.forwardY,
                   camera.forwardZ-admissionView_.forwardZ)>0.015) {
        deferred_.clear();
        admissionView_=camera;
        nextAdmission_=now+std::chrono::milliseconds(500);
    }
    if (config_.nodeRequests)
        for (auto k : config_.nodeRequests(config_.worldEpoch)) {
            if (k.lod > kMaxNodeLod || !roots_.contains(rootOf(k)) || resident_.contains(k) || deferred_.contains(k))
                continue;
            while (!resident_.contains(k)) {
                pending_.insert(k);
                if (k.lod == kMaxNodeLod)
                    break;
                k = parentKey(k);
            }
        }
    const auto retire = [&](Key k) {
        if (!config_.nodeOutput(config_.worldEpoch, k, nullptr, {}, colors))
            return false;
        if (auto entry = resident_.extract(k); entry)
            bytes_ -= entry.mapped();
        return true;
    };
    for (unsigned i = 0; i < 24 && !retiring_.empty(); ++i) {
        const auto k = *retiring_.begin();
        if (!retire(k))
            return false;
        retiring_.erase(k);
    }
    // Prioritize whole sibling groups. While scoping, a distant group intersecting the
    // view cone must be able to displace equally fine detail behind the player.
    const double forward = std::hypot(camera.forwardX, camera.forwardY, camera.forwardZ);
    const bool scoped = camera.verticalProjectionScale > 3.0F && forward > 0.01;
    const auto distanceToGroup = [&](Key k) {
        if (k.lod == kMaxNodeLod) return -1.0;
        const auto group = parentKey(k);
        const auto start = blockOrigin(group);
        const double width = 32u << group.lod;
        const auto gap = [width](double eye, double lo) {return eye - std::clamp(eye,lo,lo+width);};
        const double dx = gap(camera.x,start[0]), dy = gap(camera.y,start[1]), dz = gap(camera.z,start[2]);
        double distance = dx*dx + dy*dy + dz*dz;
        if (scoped) {
            const double x = start[0] + width*0.5 - camera.x, y = start[1] + width*0.5 - camera.y;
            const double z = start[2] + width*0.5 - camera.z;
            const double depth = (x*camera.forwardX + y*camera.forwardY + z*camera.forwardZ) / forward;
            const double sphere = 0.8660254038 * width;
            const double cone = std::max(0.0, depth + sphere) * std::hypot(1.0, double(camera.aspectRatio)) /
                                camera.verticalProjectionScale + sphere;
            if (depth < -sphere || x*x + y*y + z*z - depth*depth > cone*cone)
                distance += 16.0 * radius * radius;
        }
        return distance;
    };
    // Reserve capacity for both newly requested terrain and repairs. An import can keep
    // dirtying the same coarse ancestors for seconds while their visible children wait.
    struct Candidate { Key key; double distance; };
    std::vector<Candidate> missing, refresh;
    for (auto key : pending_)
        (resident_.contains(key) ? refresh : missing).push_back({key, distanceToGroup(key)});
    constexpr std::size_t capacity = 12;
    const auto refreshCount = std::min(refresh.size(), std::max(capacity / 3, capacity - std::min(missing.size(), capacity)));
    const auto missingCount = std::min(missing.size(), capacity - refreshCount);
    std::array<Key, capacity> batch;
    auto out = batch.begin();
    const auto select = [&](auto& candidates, std::size_t count) {
        const auto end = candidates.begin() + count;
        std::partial_sort(candidates.begin(), end, candidates.end(), [](const Candidate& a, const Candidate& b) {
            if (a.distance != b.distance) return a.distance < b.distance;
            if (a.key.lod != b.key.lod) return a.key.lod > b.key.lod;
            return a.key < b.key;
        });
        for (auto it = candidates.begin(); it != end; ++it) *out++ = it->key;
    };
    select(missing, missingCount);
    select(refresh, refreshCount);
    // Rank existing allocations only when an admission needs space. Do not upload a
    // lower-priority leaf only to evict it and collapse its entire sibling group again.
    std::vector<Candidate> victims;
    bool ranked = false;
    auto rankVictims = [&] {
        if (ranked) return;
        for (const auto& [key, size] : resident_)
            if (key.lod < kMaxNodeLod) victims.push_back({key, distanceToGroup(key)});
        std::ranges::sort(victims, [](const Candidate& a, const Candidate& b) {
            if (a.key.lod != b.key.lod) return a.key.lod > b.key.lod;
            if (a.distance != b.distance) return a.distance < b.distance;
            return a.key < b.key;
        });
        ranked = true;
    };
    for (auto it = batch.begin(); it != out; ++it) {
        const auto k = *it;
        auto n = store_->get(k);
        if (n) {
            const auto size = nodeBytes(*n);
            const auto existing = resident_.find(k);
            const auto projected = bytes_ - (existing == resident_.end() ? 0 : existing->second) + size;
            if (existing == resident_.end() && k.lod < kMaxNodeLod && projected > config_.nodeStreamBudgetBytes) {
                rankVictims();
                const double distance = distanceToGroup(k);
                std::size_t freed = 0;
                for (auto victim = victims.rbegin(); victim != victims.rend(); ++victim) {
                    if (victim->key.lod > k.lod || (victim->key.lod == k.lod && victim->distance <= distance)) break;
                    if (auto r = resident_.find(victim->key); r != resident_.end()) freed += r->second;
                    if (freed >= projected - config_.nodeStreamBudgetBytes) break;
                }
                if (freed < projected - config_.nodeStreamBudgetBytes) {
                    deferred_.insert(k);
                    pending_.erase(k);
                    continue;
                }
            }
            std::array<std::optional<VoxelNode>, 6> owned;
            NodeNeighbors halo;
            if (!n->knownEmpty)
                for (unsigned f = 0; f < 6; ++f) {
                    owned[f] = store_->get(neighbor(k, f));
                    if (owned[f]) {
                        halo.presentMask |= static_cast<std::uint8_t>(1u << f);
                        halo.faces[f] = &*owned[f];
                    }
                }
            if (!config_.nodeOutput(config_.worldEpoch, k, &*n, halo, colors))
                return false;
            auto& prior = resident_[k];
            bytes_ -= prior;
            prior = size;
            bytes_ += prior;
            // Slots admitted in this batch outrank the victims they replaced.
            while (bytes_ > config_.nodeStreamBudgetBytes) {
                rankVictims();
                if (victims.empty()) break; // Roots are mandatory.
                const auto key = victims.back().key;
                victims.pop_back();
                if (!resident_.contains(key)) continue;
                if (!retire(key)) {
                    retiring_.insert(key);
                    return false;
                }
            }
        }
        pending_.erase(k);
    }
    return hasPendingWork();
}
} // namespace horizon::lod_engine
