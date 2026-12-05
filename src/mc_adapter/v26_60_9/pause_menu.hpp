#pragma once

#include "settings_state.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_render_d3d12/render_mode.hpp"

#include <cstdint>
#include <optional>

namespace horizon::ui {

enum class PauseMenuAction { Apply, Generate, Stop, RebuildCoarse, ClearDimension };

struct PauseMenuDebugOptions {
    bool debugLegacyProjectedError{};
    bool debugDisableCachedPrefetch{};
    bool debugDisableDemandImport{};
    bool operator==(const PauseMenuDebugOptions&) const = default;
};

struct PauseMenuSnapshot {
    PanelSettings settings;
    GenerationProgress progress;
    std::int64_t generationEpoch; // 0 表示没有可用于预生成的远景会话。
    PauseMenuDebugOptions debug{};
    lod_engine::CacheStatus cache{};
    std::optional<render::RenderMode> pipeline;
    bool maintenanceRejected{};
    bool operator==(const PauseMenuSnapshot&) const = default;
};

struct PauseMenuCallbacks {
    // 游戏 UI 线程调用；提交只入队，不能阻塞等工作线程。
    std::optional<PauseMenuSnapshot> (*read)(){};
    // Apply 不依赖远景会话，表单传 0；只有预生成操作验证会话。
    bool (*submit)(PauseMenuAction, const PanelSettings& initial, const PanelSettings& draft, std::int64_t generationEpoch){};
    bool (*submitDebug)(const PauseMenuDebugOptions&){};
};

[[nodiscard]] bool installPauseMenu(PauseMenuCallbacks callbacks);
// 禁用入口并移除 Hook。false 时原生 UI 仍可能持有 DLL 内的回调，不能热卸载。
[[nodiscard]] bool uninstallPauseMenu() noexcept;

} // namespace horizon::ui
