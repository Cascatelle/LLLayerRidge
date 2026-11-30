#pragma once

#include "horizon/lod_core/v2_quad_mesher.hpp"

#include <array>
#include <cstdint>

namespace horizon::render::v2 {

struct MegaBufferStats {
    std::uint64_t capacityBytes{};
    std::uint64_t liveUsedBytes{};
    std::uint64_t pendingRecycleBytes{};
    std::uint64_t uploadedBytesTotal{};
    std::uint64_t recycledBytesTotal{};
    std::uint32_t pageCount{};
    std::uint32_t residentNodes{};
    std::uint32_t residentQuads{};
};

struct BudgetFeedback {
    std::uint64_t localBudgetBytes{};
    std::uint64_t localUsageBytes{};
    std::uint64_t poolTargetBytes{};
    float errorScale{1.0F}; // > 1.0 relaxes distant subdivision under VRAM pressure
    bool simulated{};
    bool underPressure{};
};

struct GpuFrameStats {
    std::uint32_t candidateNodes{};
    std::uint32_t frustumCulled{};
    std::uint32_t lodSkipped{};
    std::uint32_t hiZCulled{};
    std::uint32_t drawnNodes{};
    std::uint32_t pageMissCount{};
    std::array<std::uint32_t, lod::v2::kChannelCount> indirectDraws{};
    std::array<std::uint32_t, lod::v2::kChannelCount> drawnQuads{};
    double gpuHiZMs{};
    double gpuSelectMs{};
    double gpuDrawMs{};
    double gpuTotalMs{};
};

struct PageMissRequest {
    std::int64_t worldEpoch{};
    lod::v2::NodeKey nodeKey{};
    std::uint8_t missingChildMask{};
    float priorityPxSq{};
};

struct V2PassOptions {
    bool enableHiZ{true};
    bool enableLodSelection{true};
    float subdividePxSq{4.0F};
    float coarsenPxSq{2.25F};
    float maxRadiusBlocks{65536.0F}; // Up to 4096 chunks
    bool useHostDepthForHiZ{true};
    bool compositeToHost{true};
};

} // namespace horizon::render::v2
