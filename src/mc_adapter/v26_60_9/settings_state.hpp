#pragma once

namespace horizon::ui {

inline constexpr unsigned kMinRadiusChunks = 16;
inline constexpr unsigned kMaxRadiusChunks = 4096;
inline constexpr unsigned kBlocksPerChunk = 16;
inline constexpr float kMinSubdivide = 0.25F;
inline constexpr float kMaxSubdivide = 64.0F;
inline constexpr float kMinCoarsen = 0.0625F;
inline constexpr float kCoarsenRatio = 0.95F;

enum class LoadingHudPosition { Off, UpperLeft, UpperCenter, UpperRight };

struct PanelSettings {
    bool enabled{true};
    unsigned radius{128};
    bool hiZ{true};
    float subdividePxSq{4.0F};
    float coarsenPxSq{2.25F};
    bool english{};
    LoadingHudPosition loadingHudPosition{LoadingHudPosition::UpperLeft};
    bool operator==(const PanelSettings&) const = default;
};

enum class GenerationState { Idle, Running, Complete, Cancelled, NoWorld, Unavailable, Failed };

struct GenerationProgress {
    GenerationState state{};
    unsigned completed{}, total{}, radius{};
    bool waitingForSimulation{};
    // 诊断补列或自动补列的单元任务：进度只写日志，不占用用户的预生成面板和 HUD。
    bool background{};
    bool operator==(const GenerationProgress&) const = default;
};

} // namespace horizon::ui
