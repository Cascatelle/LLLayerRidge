#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace horizon::rd::probe {

inline constexpr std::size_t kFrameCapacity = 32;
inline constexpr std::size_t kHookEventCapacity = 128;
inline constexpr std::size_t kSubChunkCapacity = 64;

using Float3 = std::array<float, 3>;
using Float4 = std::array<float, 4>;
using Matrix = std::array<float, 16>;

struct ModEnvironmentSnapshot {
    bool arkeInstalled{};
    bool arkeEnabled{};
    bool arkeDllLoaded{};
    std::string arkeVersion;
    bool lamiumEnabled{};
    bool ysmEnabled{};
    bool lamiumInstalled{};
    bool ysmInstalled{};
};

struct SampleStamp {
    std::int64_t qpc{};
    std::uint32_t threadId{};
    std::int64_t worldEpoch{};
};

[[nodiscard]] SampleStamp stamp(std::int64_t worldEpoch) noexcept;

struct CameraParameters {
    float fov{};
    float aspectRatio{};
    Float3 cameraForward{};
    Float3 cameraUp{};
    Float3 worldOrigin{};
    Matrix view{};
    Matrix proj{};
    std::optional<Matrix> itemInHandView;
    std::optional<Matrix> itemInHandProj;
};

struct ViewSample {
    Float3 cameraPos{};
    Float3 cameraTargetPos{};
    Float4 fogColor{};
    Float4 skyColor{};
    Float4 skyZenithColor{};
    Float4 skyHorizonColor{};
    Float4 sunriseColor{};
    float renderDistance{};
    float skyBrightnessScalar{};
    bool cameraAboveClouds{};
    bool cameraUnderLiquid{};
    bool drawClouds{};
    bool isFancyRendering{};
    bool drawSky{};
    bool drawSkyObjects{};
    bool isShadowPass{};
    bool isEndDimension{};
    float timeOfDay{};
    float sunAngleOne{};
    float fogLevel{};
    float ambientBrightness{};
    float skyDarken{};
};

struct CameraFrameSample {
    SampleStamp stamp;
    std::uint64_t frameSeq{};
    std::optional<CameraParameters> camera;
    Float4 clearBufferColor{};
    std::optional<std::size_t> mainViewIndex;
    std::vector<ViewSample> views;
};

enum class HookEvent { SetupCamera, SetupFog, RenderLevel, WillChangeDimension };

struct HookEventSample {
    SampleStamp stamp;
    HookEvent event{};
    std::optional<std::uint64_t> frameSeq;
    std::optional<CameraParameters> camera;
    std::optional<float> cameraSetupArgument;
    std::optional<float> skyIntensityOverride;
    std::optional<float> underwaterVisionClarity;
};

struct SubChunkCopyStats {
    std::int32_t dimensionId{};
    std::int64_t worldEpoch{};
    std::uint64_t revision{};
    std::int32_t subChunkState{};
    std::uint8_t renderTrackingVersion{};
    std::uint32_t mainAirBlocks{};
    std::uint32_t unknownBlocks{};
    std::uint32_t mainWaterBlocks{};
    std::uint32_t extraWaterBlocks{};
    bool initialized{};
    bool hasMainLayer{};
    bool hasExtraLayer{};
    bool hasSkyLight{};
    bool hasBlockLight{};
    bool hasMaxSkyLight{};
    bool borderLightContended{};
    bool knownAir{};
};

struct SampledSubChunk {
    lod::SubChunkSnapshot snapshot;
    SubChunkCopyStats stats;
};

struct SubChunkProbeDetail {
    std::int32_t chunkX{};
    std::int32_t chunkZ{};
    std::int16_t sectionY{};
    bool isPlaceholder{};
    SubChunkCopyStats stats;
};

struct SubChunkProbeReport {
    std::size_t total{};
    std::size_t negativeY{};
    std::size_t waterExtraLayer{};
    std::size_t placeholders{};
    std::size_t knownAir{};
    std::size_t tileCount{};
    std::size_t totalSpans{};
    std::size_t opaqueQuads{};
    std::size_t waterQuads{};
    std::size_t estimatedVertexBytes{};
    std::size_t estimatedIndexBytes{};
    std::vector<SubChunkProbeDetail> samples;
};

class FrameProbe {
public:
    using ErrorHandler = std::function<void(std::string_view)>;

    FrameProbe();
    ~FrameProbe();
    FrameProbe(const FrameProbe&) = delete;
    FrameProbe& operator=(const FrameProbe&) = delete;

    // Lifecycle calls are serialized by the owner.
    void start(std::filesystem::path triggerFile = {}, std::size_t subChunkLimit = kSubChunkCapacity,
               ErrorHandler onError = {});
    void stop();
    void setEnvironment(ModEnvironmentSnapshot environment);
    [[nodiscard]] std::int64_t worldEpoch() const noexcept;
    [[nodiscard]] std::int64_t advanceWorldEpoch() noexcept;
    [[nodiscard]] bool fileTriggerPending() const noexcept;
    void acknowledgeFileTrigger() noexcept;

    // Producers never wait for buffer ownership. Evictions and recording failures are counted separately.
    void recordFrame(CameraFrameSample sample) noexcept;
    void recordEvent(HookEventSample sample) noexcept;
    void recordSubChunk(std::unique_ptr<SampledSubChunk> sample) noexcept;
    void recordDrop() noexcept;

    struct CompletedLodDraw {
        std::uint64_t fence{};
        std::int64_t epoch{}, depthCameraQpc{}, latestCameraQpc{};
        std::array<double, 3> eye{};
        std::uint32_t drawnNodes{};
        std::array<std::uint32_t, 10> selectedNodesByLod{};
        std::optional<std::array<std::uint32_t, 2>> selectedKeyFingerprint{};
        std::optional<std::array<std::int32_t, 5>> watchedNode{};
        bool watchedResident{}, watchedSelected{};
        std::uint8_t watchedSkipReason{}; // Matches the GPU cull diagnostic codes.
        std::array<std::uint8_t, 5> watchedChildMasks{}; // Required, ready, resident, selected direct, selected deeper.
    };
    // Returns an ID when queued. An empty result means the producer can retry next frame.
    [[nodiscard]] std::string requestCapture(std::string_view reason,
        const std::filesystem::path& captureDir, bool enablePixTrigger,
        std::optional<CompletedLodDraw> completedDraw = std::nullopt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::rd::probe
