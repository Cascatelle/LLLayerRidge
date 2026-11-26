#pragma once

#include "horizon/lod_core/types.hpp"

namespace horizon::lod_storage {

inline constexpr std::uint32_t kTileFormatVersion = 1;
inline constexpr std::size_t kMaxTileBytes = 64 * 1024 * 1024;

struct EncodedTile {
    std::vector<std::uint8_t> payload;
    std::size_t uncompressedBytes{};
};

class TileCodec {
public:
    [[nodiscard]] static EncodedTile encode(const lod::LodTile& tile);
    // Invalid frames, unsupported formats and inconsistent tile fields throw.
    [[nodiscard]] static lod::LodTile decode(
        std::span<const std::uint8_t> payload, std::size_t uncompressedBytes);
};

} // namespace horizon::lod_storage
