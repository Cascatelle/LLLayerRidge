#pragma once

#include <nlohmann/json_fwd.hpp>
#include "settings_state.hpp"

#include <array>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace horizon::rd::live { struct BridgeSettings; }
namespace horizon::render::v2 { struct V2PassOptions; }

namespace horizon::mc::v26_60_9 {

struct Config {
    Config();

    int hotkeyVk;
    bool enableSubChunkProbe = false; // Continuous sampling is diagnostic only.
    bool enableM0CaptureHotkey = false;
    bool traceNativeTerrainBuild = false;
    bool enablePixTrigger = true;
    bool enableD3d12TopologyProbe = false;
    bool enableLodBridge = true;
    bool enableLiveLod = true;
    bool enableSingleplayerPreImport = true;
    bool experimentalAutoRepairColumns = false;
    bool cacheCoarseMeshes = true;
    bool traceLodStreaming = false;
    std::optional<std::array<std::int32_t, 5>> debugWatchedLodNode;
    unsigned meshWorkers = 2;
    render::v2::QualityOptions quality{};
    ui::LeavesMode leavesMode{ui::LeavesMode::Follow};
    bool allowLegacyComposite = true;
    bool allowArkeComposite = true;
    bool lodHiZ = true;
    bool debugLegacyProjectedError{};
    bool debugDisableMeshShaders{};
    bool debugDisableCachedPrefetch{};
    bool debugDisableDemandImport{};
    bool hudDetails{};
    bool hudLoading{true}, hudTiming{true}, hudMemory{true}, hudRender{true};
    bool hudSlowRefresh{};
    ui::Language language{ui::Language::Auto};
    bool hideVanillaDistanceFog{true};
    bool blendLodAtVanillaEdge{};
    ui::LoadingHudPosition loadingHudPosition{ui::LoadingHudPosition::UpperLeft};
    float lodSubdividePxSq = ui::detailLevels[1].first;
    float lodCoarsenPxSq = ui::detailLevels[1].second;
    unsigned lodRadiusChunks = 128;
    int reloadConfigHotkeyVk;
    int toggleLodHotkeyVk;
    std::string pocMode = "off"; // "off", "occlusion_ring", "sqlite_preview"
    std::string pocWorldDbPath;
    float lodNear = 1.0F;
    float lodFar = 8192.0F;
    float lodFogStart = 280.0F;
    float lodFogEnd = 2400.0F;
    float hdrRadianceScale;
    std::size_t maxSampledSubChunksPerCapture;
    std::uint64_t autoCaptureOnceAfterFrames = 0;
};

rd::live::BridgeSettings bridgeSettings(const Config& config);
render::v2::V2PassOptions passSettings(const Config& config, render::v2::V2PassOptions pass);
ui::PanelSettings panelSettings(const Config& config);
nlohmann::json panelValues(const ui::PanelSettings& settings);
nlohmann::json panelChanges(const ui::PanelSettings& before, const ui::PanelSettings& after);
Config loadConfig(const std::filesystem::path& path, bool reload = false);
void saveLodSettings(const std::filesystem::path& path, const nlohmann::json& changes);

} // namespace horizon::mc::v26_60_9
