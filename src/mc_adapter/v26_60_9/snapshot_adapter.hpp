#pragma once

#include "rd_bridge/probe/frame_probe.hpp"
#include <array>
#include <memory>

class LevelChunk;
class ChunkPos;
class ChunkSource;
struct SubChunk;

namespace horizon::mc::v26_60_9 {

class SectionReadLock;
using rd::probe::SubChunkCopyStats;
using LightNeighbors = std::array<std::shared_ptr<LevelChunk>,4>;
LightNeighbors lightNeighbors(ChunkSource& source, const ChunkPos& position);

// Call on the client callback thread while the section and its storage are valid.
void captureSubChunkSnapshot(const LevelChunk& chunk, const SubChunk& subChunk,
                             std::int32_t dimensionId, std::int64_t worldEpoch, std::uint64_t revision,
                             lod::SubChunkSnapshot& outSnapshot, SubChunkCopyStats& stats,
                             SectionReadLock& guard, const LightNeighbors& neighbors = {}, bool readBorderLight = true);

} // namespace horizon::mc::v26_60_9
