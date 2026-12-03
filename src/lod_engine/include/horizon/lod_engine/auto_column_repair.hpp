#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <utility>

namespace horizon::lod_engine {

/**
 * @brief Bounded policy for requesting host-generated columns in a singleplayer world.
 * @details Decides only *when* one column may be requested. Session identity, save path and generation receipts
 * stay with the caller, which also owns the lock and the tick that consumes the request.
 * Limits per session: one pending column, 10 s between accepted requests, 20 s evidence lifetime,
 * 16 attempts total.
 */
class AutoColumnRepair {
public:
    using Column = std::pair<std::int32_t, std::int32_t>;
    using Time = std::chrono::steady_clock::time_point;

    /**
     * @brief Offers repair candidates from one saved-data read.
     * @param columns Columns whose saved record was absent; out-of-range and already tried columns are dropped.
     */
    /**
     * @brief Offers repair candidates from one saved-data read.
     * @param columns Columns whose saved record was absent; out-of-range and already tried columns are dropped.
     */
    void offer(std::span<const Column> columns, Time now, Column center, unsigned radius) {
        if (count_ == attempts_.size() || (pending_ && now < expires_)) return;
        pending_.reset();
        const auto attempted = std::span{attempts_}.first(count_);
        for (const auto& column : columns) {
            if (!inRange(column, center, radius) || std::ranges::find(attempted, column) != attempted.end()) continue;
            pending_ = column;
            expires_ = now + std::chrono::seconds(20);
            break;
        }
    }

    /**
     * @brief Returns the column that may be requested now, if any.
     * @details Drops the pending column when disabled, expired or out of range.
     */
    std::optional<Column> ready(Time now, bool enabled, Column center, unsigned radius) {
        if (pending_ && (!enabled || now >= expires_ || !inRange(*pending_, center, radius))) discard();
        return now >= next_ && count_ < attempts_.size() ? pending_ : std::nullopt;
    }

    void discard() { pending_.reset(); }
    /// @brief Records the requested column and starts the cooldown.
    void accepted(Time now) {
        if (!pending_ || count_ == attempts_.size()) return;
        attempts_[count_++] = *pending_;
        next_ = now + std::chrono::seconds(10);
        discard();
    }
    /// @brief User stop: also suppresses new requests for 20 s.
    void stop(Time now) {
        discard();
        next_ = now + std::chrono::seconds(20);
    }
    void reset() { *this = {}; }

private:
    static bool inRange(Column column, Column center, unsigned radius) {
        const auto dx = std::abs(std::int64_t{column.first} - center.first);
        const auto dz = std::abs(std::int64_t{column.second} - center.second);
        return std::max(dx, dz) <= radius;
    }
    std::array<Column, 16> attempts_{};
    std::size_t count_{};
    std::optional<Column> pending_;
    Time next_{}, expires_{};
};
} // namespace horizon::lod_engine
