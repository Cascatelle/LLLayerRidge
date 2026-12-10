#pragma once

#include "settings_state.hpp"
#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_render_d3d12/render_mode.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

class IClientInstance;

namespace horizon::ui {

enum class PauseMenuAction { Apply, Generate, Stop, RebuildCoarse, ClearDimension };

struct PauseMenuDebugOptions {
    bool debugLegacyProjectedError{};
    bool debugDisableCachedPrefetch{};
    bool debugDisableDemandImport{};
    bool hudDetails{};
    bool hudLoading{true};
    bool hudTiming{true};
    bool hudMemory{true};
    bool hudRender{true};
    bool hudSlowRefresh{};
    bool operator==(const PauseMenuDebugOptions&) const = default;
};

struct PauseMenuSnapshot {
    PanelSettings settings;
    GenerationProgress progress;
    std::int64_t generationEpoch;
    PauseMenuDebugOptions debug{};
    lod_engine::CacheStatus cache{};
    std::optional<render::RenderMode> pipeline;
    bool maintenanceRejected{};
    std::shared_ptr<const std::string> diagnosticText{};
    bool operator==(const PauseMenuSnapshot&) const = default;
};

struct PauseMenuCallbacks {

    std::optional<PauseMenuSnapshot> (*read)(){};

    bool (*submit)(PauseMenuAction, const PanelSettings& initial, const PanelSettings& draft, std::int64_t generationEpoch){};
    bool (*submitDebug)(const PauseMenuDebugOptions&){};
};

[[nodiscard]] bool installPauseMenu(PauseMenuCallbacks callbacks);

void pollPauseMenuHotkey(IClientInstance& client) noexcept;

[[nodiscard]] bool settingsDiagnosticsVisible() noexcept;

[[nodiscard]] bool uninstallPauseMenu() noexcept;

}
