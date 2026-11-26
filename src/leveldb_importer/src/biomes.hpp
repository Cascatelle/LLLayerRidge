#pragma once
#include "horizon/lod_core/types.hpp"
#include <span>
#include <vector>

namespace horizon::leveldb_importer {
struct ChunkBiomes {
    using Grid = std::array<std::uint32_t,256>;
    std::vector<Grid> sections;
    bool flat{};
    void apply(lod::SubChunkSnapshot& snapshot, int dimension) const;
};
ChunkBiomes decodeBiomes(unsigned tag, std::span<const std::uint8_t> payload);
}
