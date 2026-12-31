#pragma once

#include "horizon/lod_core/voxel_node.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace horizon::lod_storage::detail {

// A power-of-two open-addressed table with clock eviction once it reaches its cap.
// Occupancy is explicit so every packed coordinate and sequence (including zero) is valid.
class LiveSectionRevisions {
    struct Entry { std::uint64_t key{}, revision{}; };
    enum State : std::uint8_t { Empty, Cold, Recent };
    std::vector<Entry> entries_;
    std::vector<State> state_;
    std::size_t size_{}, clock_{};

    static std::size_t hash(std::uint64_t key) noexcept {
        key ^= key >> 30;
        key *= 0xbf58476d1ce4e5b9ULL;
        key ^= key >> 27;
        return static_cast<std::size_t>(key ^ (key >> 31));
    }
    std::size_t home(std::uint64_t key) const noexcept { return hash(key) & (entries_.size() - 1); }
    std::size_t next(std::size_t at) const noexcept { return (at + 1) & (entries_.size() - 1); }
    std::size_t locate(std::uint64_t key) const noexcept {
        auto at = home(key);
        while (state_[at] != Empty && entries_[at].key != key) at = next(at);
        return at;
    }
    void insert(Entry e, State state) noexcept {
        const auto at = locate(e.key);
        size_ += state_[at] == Empty;
        entries_[at] = e;
        state_[at] = state;
    }
    void evict() noexcept {
        // Second chance for recently accepted live sections. Close the hole by
        // moving only entries whose linear probe crossed it.
        while (state_[clock_] != Cold) {
            if (state_[clock_] == Recent) state_[clock_] = Cold;
            clock_ = next(clock_);
        }
        auto hole = clock_;
        const auto mask = entries_.size() - 1;
        for (auto at = next(hole); state_[at] != Empty; at = next(at)) {
            const auto origin = home(entries_[at].key);
            if (((hole - origin) & mask) >= ((at - origin) & mask)) continue;
            entries_[hole] = entries_[at];
            state_[hole] = state_[at];
            hole = at;
        }
        state_[hole] = Empty;
        --size_;
        clock_ = next(clock_);
    }

public:
    static constexpr std::size_t capacity = 262144;

    static std::optional<std::uint64_t> pack(int x, int z, int y) noexcept {
        constexpr int horizontal = 1 << 25, vertical = 1 << 11;
        if (x < -horizontal || x >= horizontal || z < -horizontal || z >= horizontal ||
            y < -vertical || y >= vertical) return {};
        constexpr auto xzMask = (std::uint64_t{1} << 26) - 1;
        return ((static_cast<std::uint64_t>(x) & xzMask) << 38) |
               ((static_cast<std::uint64_t>(z) & xzMask) << 12) | (static_cast<unsigned>(y) & 0xfffu);
    }
    [[nodiscard]] std::optional<std::uint64_t> find(std::uint64_t key) const noexcept {
        if (entries_.empty()) return {};
        const auto at = locate(key);
        return state_[at] == Empty ? std::optional<std::uint64_t>{} : entries_[at].revision;
    }
    // Allocate before committing records. Publishing accepted revisions is noexcept.
    void prepare(std::size_t incoming) {
        const auto target = std::bit_ceil(2 * std::max<std::size_t>(32, std::min(capacity, size_ + incoming)));
        if (target <= entries_.size()) return;
        std::vector<Entry> entries(target);
        std::vector<State> states(target);
        entries_.swap(entries);
        state_.swap(states);
        size_ = 0;
        for (std::size_t i = 0; i < states.size(); ++i)
            if (states[i] != Empty) insert(entries[i], states[i]);
    }
    void publish(std::uint64_t key, std::uint64_t revision) noexcept {
        if (size_ == capacity && state_[locate(key)] == Empty) evict();
        insert({key, revision}, Recent);
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
};

class GeneratedRegions {
    using Key = lod::v2::NodeKey;
    using Hash = lod::v2::NodeKeyHash;
    struct Region {
        std::bitset<4096> positive, negative;
        std::uint64_t epoch{};
    };
    struct Shard {
        std::shared_mutex mutex;
        std::unordered_map<Key, Region, Hash> regions;
    };
    static constexpr std::size_t maxRegionsPerShard = 1024;
    std::array<Shard, 32> shards_;

    static Key region(Key column) noexcept {
        column.x >>= 6;
        column.z >>= 6;
        return column;
    }
    static unsigned offset(Key column) noexcept {
        return (static_cast<unsigned>(column.z) & 63u) * 64 + (static_cast<unsigned>(column.x) & 63u);
    }

public:
    std::optional<bool> find(Key column, std::uint64_t epoch) {
        const auto key = region(column);
        auto& shard = shards_[Hash{}(key) % shards_.size()];
        std::shared_lock lock(shard.mutex, std::try_to_lock);
        if (!lock) return {};
        if (const auto it = shard.regions.find(key); it != shard.regions.end() && it->second.epoch == epoch) {
            if (it->second.positive[offset(column)]) return true;
            if (it->second.negative[offset(column)]) return false;
        }
        return {};
    }

    void remember(Key column, bool present, std::uint64_t epoch, const std::atomic_uint64_t& currentEpoch,
                  std::uint64_t version, const std::atomic_uint64_t& currentVersion) {
        const auto key = region(column);
        auto& shard = shards_[Hash{}(key) % shards_.size()];
        std::unique_lock lock(shard.mutex, std::try_to_lock);
        if (!lock || currentEpoch.load(std::memory_order_acquire) != epoch ||
            currentVersion.load(std::memory_order_acquire) != version) return;
        auto it = shard.regions.find(key);
        if (it == shard.regions.end()) {
            if (shard.regions.size() >= maxRegionsPerShard) shard.regions.erase(shard.regions.begin());
            it = shard.regions.try_emplace(key).first;
        }
        auto& entry = it->second;
        if (entry.epoch != epoch) entry = {{}, {}, epoch};
        entry.positive[offset(column)] = present;
        entry.negative[offset(column)] = !present;
    }

    void publish(Key column, std::uint64_t epoch) {
        const auto key = region(column);
        auto& shard = shards_[Hash{}(key) % shards_.size()];
        std::unique_lock lock(shard.mutex);
        if (const auto it = shard.regions.find(key); it != shard.regions.end() && it->second.epoch == epoch) {
            it->second.positive.set(offset(column));
            it->second.negative.reset(offset(column));
        }
    }
};

} // namespace horizon::lod_storage::detail
