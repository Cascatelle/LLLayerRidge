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

class AutoColumnRepair {
public:
    using Column = std::pair<std::int32_t, std::int32_t>;
    using Time = std::chrono::steady_clock::time_point;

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

    std::optional<Column> ready(Time now, bool enabled, Column center, unsigned radius) {
        if (pending_ && (!enabled || now >= expires_ || !inRange(*pending_, center, radius))) discard();
        return now >= next_ && count_ < attempts_.size() ? pending_ : std::nullopt;
    }

    void discard() { pending_.reset(); }

    void accepted(Time now) {
        if (!pending_ || count_ == attempts_.size()) return;
        attempts_[count_++] = *pending_;
        next_ = now + std::chrono::seconds(10);
        discard();
    }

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
}
