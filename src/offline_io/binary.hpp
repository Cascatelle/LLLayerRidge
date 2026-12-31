#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace horizon::offline_io {

using Bytes = std::span<const std::uint8_t>;

inline Bytes bytes(std::string_view value) {
    return {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()};
}

inline std::string_view stringView(Bytes value) {
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

class Cursor {
public:
    explicit Cursor(Bytes data) : data_(data) {}

    [[nodiscard]] std::size_t remaining() const { return data_.size() - position_; }
    [[nodiscard]] std::size_t position() const { return position_; }

    Bytes take(std::size_t size) {
        if (size > remaining()) {
            throw std::runtime_error("Truncated binary data");
        }
        const auto part = data_.subspan(position_, size);
        position_ += size;
        return part;
    }

    template <class T>
    T le() {
        const auto part = take(sizeof(T));
        if constexpr (std::endian::native == std::endian::little) {
            T value;
            std::memcpy(&value, part.data(), sizeof(value));
            return value;
        }
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            value |= static_cast<std::uint64_t>(part[i]) << (i * 8);
        }
        return std::bit_cast<T>(static_cast<std::make_unsigned_t<T>>(value));
    }

    template <class T>
    T varint() {
        static_assert(std::is_unsigned_v<T>);
        constexpr auto bits = sizeof(T) * 8;
        std::uint64_t result = 0;
        for (std::size_t shift = 0; shift < bits; shift += 7) {
            const auto byte = le<std::uint8_t>();
            const auto payload = static_cast<std::uint64_t>(byte & 0x7f);
            if (bits - shift < 7 && payload >= (std::uint64_t{1} << (bits - shift))) {
                break;
            }
            result |= payload << shift;
            if (byte < 0x80) {
                return static_cast<T>(result);
            }
        }
        throw std::runtime_error("Invalid LevelDB varint");
    }

    Bytes lengthPrefixed() { return take(varint<std::uint32_t>()); }

private:
    Bytes data_;
    std::size_t position_{};
};

template <class T>
void appendLe(std::vector<std::uint8_t>& dest, T value) {
    if constexpr (std::endian::native == std::endian::little) {
        const auto offset = dest.size();
        dest.resize(offset + sizeof(value));
        std::memcpy(dest.data() + offset, &value, sizeof(value));
        return;
    }
    const auto bits = static_cast<std::uint64_t>(std::bit_cast<std::make_unsigned_t<T>>(value));
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dest.push_back(static_cast<std::uint8_t>(bits >> (i * 8)));
    }
}

} // namespace horizon::offline_io
