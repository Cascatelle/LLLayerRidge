#pragma once

#include <nlohmann/json_fwd.hpp>
#include "settings_state.hpp"

#include <array>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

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
    bool allowLegacyComposite = true;
    bool allowArkeComposite = false;
    bool lodHiZ = true;
    bool debugLegacyReady{true};
    bool debugLegacyProjectedError{};
    bool debugDisableCachedPrefetch{};
    bool debugDisableDemandImport{};
    bool panelEnglish{};
    ui::LoadingHudPosition loadingHudPosition{ui::LoadingHudPosition::UpperLeft};
    float lodSubdividePxSq = 4.0F;
    float lodCoarsenPxSq = 2.25F;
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

Config loadConfig(const std::filesystem::path& path, bool reload = false);
void saveLodSettings(const std::filesystem::path& path, const nlohmann::json& changes);

} // namespace horizon::mc::v26_60_9
