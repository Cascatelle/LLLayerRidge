#pragma once

#include "rd_bridge/probe/frame_probe.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "section_read_lock.hpp"
#include <array>
#include <memory>

class LevelChunk;
struct SubChunk;

namespace horizon::mc::v26_60_9 {

using rd::probe::SubChunkCopyStats;
using LightNeighbors = std::array<std::shared_ptr<LevelChunk>,4>;

// Call on the client callback thread while the section and its storage are valid.
void captureSubChunkSnapshot(const LevelChunk& chunk, const SubChunk& subChunk,
                             std::int32_t dimensionId, std::int64_t worldEpoch, std::uint64_t revision,
                             lod::SubChunkSnapshot& outSnapshot, SubChunkCopyStats& stats,
                             SectionReadLock& guard, const LightNeighbors& neighbors = {}, bool readBorderLight = true);

// Native V2 light comes from the captured cell; adjacent air is resolved by the mesher.
[[nodiscard]] lod_engine::LodEngine::SnapshotPtr captureLiveSubChunk(
    const LevelChunk& chunk, const SubChunk& section, SectionReadLock& guard);
void captureGeneratedSubChunk(const LevelChunk& chunk, const SubChunk& section,
                              lod::SubChunkSnapshot& out, SubChunkCopyStats& stats, SectionReadLock& guard);
void clearSnapshotPool();

} // namespace horizon::mc::v26_60_9
