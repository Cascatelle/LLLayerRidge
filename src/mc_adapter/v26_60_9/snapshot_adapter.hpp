#pragma once

#include "rd_bridge/probe/frame_probe.hpp"

class LevelChunk;
struct SubChunk;

namespace horizon::mc::v26_60_9 {

using rd::probe::SubChunkCopyStats;

// Call on the client callback thread while the section and its storage are valid.
void captureSubChunkSnapshot(const LevelChunk& chunk, const SubChunk& subChunk,
                             std::int32_t dimensionId, std::int64_t worldEpoch, std::uint64_t revision,
                             lod::SubChunkSnapshot& outSnapshot, SubChunkCopyStats& stats);

} // namespace horizon::mc::v26_60_9
