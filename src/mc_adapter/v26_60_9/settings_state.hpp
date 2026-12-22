#pragma once

#include "horizon/lod_render_d3d12/quality_options.hpp"
#include "game_language.hpp"

#include <array>
#include <optional>
#include <cstdint>
#include <chrono>

namespace horizon::ui {

inline constexpr unsigned kMinRadiusChunks = 16;
inline constexpr unsigned kMaxRadiusChunks = 4096;
inline constexpr unsigned kBlocksPerChunk = 16;
inline constexpr float kMinSubdivide = 0.25F;
inline constexpr float kMaxSubdivide = 144.0F;
inline constexpr float kMinCoarsen = 0.0625F;
inline constexpr float kCoarsenRatio = 0.95F;

enum class LoadingHudPosition { Off, UpperLeft, UpperCenter, UpperRight };

enum class LeavesMode { Follow, Transparent, Opaque };
enum class QualityPreset { Low, Balanced, High, Ultra, Custom };

inline bool transparentLeaves(LeavesMode mode, bool gameSetting) {
    return mode == LeavesMode::Follow ? gameSetting : mode == LeavesMode::Transparent;
}

struct ThresholdPair {
    float first, second;
    bool operator==(const ThresholdPair&) const = default;
};
inline constexpr std::array<ThresholdPair, 5> detailLevels{{{64, 36}, {24, 13.5F}, {10, 5.6F}, {4, 2.25F}, {1.5F, 0.85F}}};
inline constexpr std::array<ThresholdPair, 4> fogLevels{{{180, 1200}, {280, 2400}, {420, 3800}, {640, 6000}}};
inline constexpr std::array<float, 4> aoLevels{0, 0.30F, render::v2::kStandardAoStrength, 0.78F};

struct PanelSettings {
    bool enabled{true};
    unsigned radius{128};
    bool hiZ{true};
    float subdividePxSq{detailLevels[1].first};
    float coarsenPxSq{detailLevels[1].second};
    Language language{Language::Auto};
    bool hideVanillaDistanceFog{true};
    bool blendLodAtVanillaEdge{};
    LoadingHudPosition loadingHudPosition{LoadingHudPosition::UpperLeft};
    render::v2::QualityOptions quality{};
    LeavesMode leavesMode{LeavesMode::Follow};
    float fogStart{280}, fogEnd{2400};
    float hdrRadianceScale{0.24F};
    unsigned meshWorkers{2};
    bool operator==(const PanelSettings&) const = default;
};

inline void applyPreset(PanelSettings& s, QualityPreset preset) {
    using namespace render::v2;
    if (preset == QualityPreset::Custom) return;
    const auto index = static_cast<unsigned>(preset);
    constexpr std::array<unsigned, 4> radii{64, 128, 256, 384};
    constexpr std::array leaves{LeavesMode::Opaque, LeavesMode::Follow, LeavesMode::Transparent, LeavesMode::Transparent};
    s.radius = radii[index];
    const auto detail = preset == QualityPreset::Ultra ? detailLevels.back() : detailLevels[index];
    s.subdividePxSq = detail.first;
    s.coarsenPxSq = detail.second;
    s.leavesMode = leaves[index];
    s.quality = {};
    if (preset == QualityPreset::Low) {
        s.quality = {0.0F, TerrainFilterMode::Fast, false, WaterQuality::Simple, VramBudgetMode::Low,
                     UploadBudgetMode::Smooth, SunShadowQuality::Off, false};
    } else if (preset == QualityPreset::High || preset == QualityPreset::Ultra) {
        s.quality.aoStrength = aoLevels.back();
        s.quality.sunShadows = SunShadowQuality::High;
        s.quality.vramBudgetMode = VramBudgetMode::High;
        s.quality.uploadBudgetMode = UploadBudgetMode::Fast;
        if (preset == QualityPreset::Ultra) {
            s.quality.terrainFilter = TerrainFilterMode::Aniso4x;
            s.quality.waterQuality = WaterQuality::Ultra;
            s.quality.sunShadows = SunShadowQuality::Ultra;
            s.quality.vramBudgetMode = VramBudgetMode::Ultra;
        }
    }
}

inline QualityPreset qualityPreset(const PanelSettings& s) {
    for (auto preset : {QualityPreset::Low, QualityPreset::Balanced, QualityPreset::High, QualityPreset::Ultra}) {
        auto candidate = s;
        applyPreset(candidate, preset);
        if (candidate == s) return preset;
    }
    return QualityPreset::Custom;
}

struct ClearConfirmation {
    using Clock = std::chrono::steady_clock;
    std::int64_t epoch{};
    Clock::time_point until{};
    bool armed(std::int64_t current, Clock::time_point now) const {
        return current && current == epoch && now < until;
    }
    bool click(std::int64_t current, Clock::time_point now) {
        if (armed(current, now)) { *this = {}; return true; }
        epoch = current;
        until = now + std::chrono::seconds(5);
        return false;
    }
};

enum class GenerationState { Idle, Running, Complete, Cancelled, NoWorld, Unavailable, Failed };

struct GenerationProgress {
    GenerationState state{};
    unsigned completed{}, total{}, radius{};
    bool waitingForSimulation{};
    // 诊断补列或自动补列的单元任务：进度只写日志，不占用用户的预生成面板和 HUD。
    bool background{};
    std::uint64_t activeMilliseconds{};
    std::optional<std::uint64_t> etaSeconds() const {
        if (state != GenerationState::Running || waitingForSimulation || completed < 2 ||
            completed >= total || activeMilliseconds < 2000) return {};
        return static_cast<std::uint64_t>((activeMilliseconds / 1000.0) * (total - completed) / completed + 0.5);
    }
    bool operator==(const GenerationProgress&) const = default;
};

} // namespace horizon::ui
