#pragma once

#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "quality_options.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <utility>

namespace horizon::render::v2 {

inline constexpr unsigned kFrameRingCount = 6;

struct MegaBufferStats {
    std::uint64_t capacityBytes{};
    std::uint64_t liveUsedBytes{};
    std::uint64_t pendingRecycleBytes{};
    std::uint64_t uploadedBytesTotal{};
    std::uint64_t stagingAllocations{};
    std::uint64_t recycledBytesTotal{};
    std::uint64_t uploadCapacityBytes{}, indexedArgumentBytes{};
    std::uint64_t temporaryUploads{}, compactedNodes{}, compactionBatches{};
    std::uint32_t pageCount{};
    std::uint32_t residentNodes{};
    std::uint32_t residentQuads{};
    std::uint64_t replacementCopyBytes{};
    bool reservedResource{};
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
    bool usedOpaqueHistory{}, usedTwoPhaseHiZ{};
    std::uint32_t candidateNodes{};
    std::uint32_t frustumCulled{};
    std::uint32_t lodSkipped{};
    std::uint32_t hiZCulled{};
    std::uint32_t drawnNodes{};
    std::uint32_t pageMissCount{};
    std::array<std::uint32_t, lod::v2::kChannelCount> indirectDraws{};
    std::array<std::uint32_t, lod::v2::kChannelCount> drawnQuads{};
    std::array<std::uint32_t, 10> selectedNodesByLod{};
    double gpuHiZMs{};
    double gpuSelectMs{};
    double gpuDrawMs{};
    double gpuCompositeMs{};
    double gpuTotalMs{};
    std::uint64_t submissionFence{};
    std::int64_t worldEpoch{}, depthCameraQpc{}, latestCameraQpc{};
    std::array<double, 3> cameraPosition{};
    std::optional<std::array<std::uint32_t, 2>> selectedKeyFingerprint;
    // dimension, LOD, x, y, z in the current world.
    std::optional<std::array<std::int32_t, 5>> watchedNode;
    bool watchedResident{}, watchedSelected{};
    std::uint8_t watchedSkipReason{}; // Matches the GPU cull diagnostic codes.
    std::array<std::uint8_t, 5> watchedChildMasks{}; // Required, ready, resident, selected direct, selected deeper.
    std::uint32_t hierarchyLodPruned{};
};

struct PageMissRequest {
    std::int64_t worldEpoch{};
    lod::v2::NodeKey nodeKey{};
    std::uint8_t missingChildMask{};
    float priorityPxSq{};
    bool prefetch{};
    [[nodiscard]] auto rank() const noexcept { return std::pair{!prefetch, priorityPxSq}; }
};

struct V2PassOptions {
    bool enableHiZ{true};
    bool enableLodSelection{true};
    float subdividePxSq{4.0F};
    float coarsenPxSq{2.25F};
    float maxRadiusBlocks{65536.0F}; // Up to 4096 chunks
    bool useHostDepthForHiZ{true};
    bool compositeToHost{true};
    float blockDetailDistance{}; // Target distance for block-sized terrain detail at the default pixel tolerance.
    bool debugLegacyReady{}; // Standalone viewer comparison with historical captures only.
    bool debugLegacyProjectedError{};
    bool waitForFineCoverage{};
    bool traceSelectedKeys{};
    bool retainCaptureStats{};
    bool debugForceHierarchicalTraversal{};
    bool debugForceTwoPhaseHiZ{};
    bool debugDisableMeshShaders{};
    std::optional<std::array<std::int32_t, 5>> watchedNode;
    QualityOptions quality{};
};

} // namespace horizon::render::v2
