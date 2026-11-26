#pragma once

#include "horizon/leveldb_importer/bedrock_leveldb.hpp"
#include "horizon/lod_core/types.hpp"

namespace horizon::leveldb_importer {

class SubChunkDecodeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct DecodedSubChunk {
    lod::SubChunkSnapshot snapshot;
    bool hasWaterOverlay{};
};

// Unsupported versions and runtime-ID palettes return nullopt. Malformed persistent data throws.
[[nodiscard]] std::optional<DecodedSubChunk> decodeSubChunk(const RawSubChunkRecord& record);

} // namespace horizon::leveldb_importer
