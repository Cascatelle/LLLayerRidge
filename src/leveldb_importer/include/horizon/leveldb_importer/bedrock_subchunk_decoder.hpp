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

[[nodiscard]] std::optional<DecodedSubChunk> decodeSubChunk(const RawSubChunkRecord& record);

}
