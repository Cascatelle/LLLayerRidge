#include "client_config.hpp"

#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/probe/frame_probe.hpp"
#include "settings_state.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <system_error>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace horizon::mc::v26_60_9 {
namespace {

using Json = nlohmann::json;
namespace probe = rd::probe;

constexpr std::array filterNames{"fast", "standard", "aniso4x"};
constexpr std::array waterNames{"simple", "standard", "ultra"};
constexpr std::array shadowNames{"off", "low", "high", "ultra"};
constexpr std::array vramNames{"low", "auto", "high", "ultra"};
constexpr std::array uploadNames{"smooth", "balanced", "fast"};
constexpr std::array leavesNames{"follow", "transparent", "opaque"};
constexpr std::array renderScaleNames{"native", "quality75", "performance50"};
constexpr auto& languageNames = ui::languageCodes;

template<class Enum, std::size_t N>
Enum readMode(const Json& json, const char* key, Enum fallback, const std::array<const char*, N>& names) {
    const auto name = json.value(key, std::string{names[static_cast<unsigned>(fallback)]});
    const auto entry = std::ranges::find(names, name);
    if (entry == names.end()) throw std::invalid_argument(std::string("Unknown ") + key + ": " + name);
    return static_cast<Enum>(entry - names.begin());
}

// Keep the original keys editable in existing configs: false/true mean the first two levels.
template<class Enum, std::size_t N>
Enum readLegacyQuality(const Json& json, const char* key, Enum fallback, const std::array<const char*, N>& names) {
    const auto it = json.find(key);
    if (it != json.end() && it->is_boolean()) return static_cast<Enum>(it->get<bool>() ? 1 : 0);
    return readMode(json, key, fallback, names);
}

std::uint64_t readUnsigned(const Json& json, const char* key, std::uint64_t fallback) {
    const auto entry = json.find(key);
    if (entry == json.end()) {
        return fallback;
    }
    if (entry->is_number_unsigned()) {
        return entry->get<std::uint64_t>();
    }
    if (entry->is_number_integer()) {
        const auto value = entry->get<std::int64_t>();
        if (value >= 0) {
            return static_cast<std::uint64_t>(value);
        }
    }
    throw std::invalid_argument(std::string(key) + " must be a non-negative integer");
}

void writeConfigAtomically(const std::filesystem::path& path, const Json& json) {
    if (const auto parent = path.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent);
    }
    // 临时文件放在同一目录，完整写入后才原子替换原配置。
    static std::atomic<std::uint64_t> nextTemporary{0};
    auto temporary = path;
    temporary += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
        std::to_wstring(nextTemporary.fetch_add(1, std::memory_order_relaxed));
    try {
        std::ofstream output;
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(temporary, std::ios::binary | std::ios::trunc);
        output << json.dump(2) << '\n';
        output.close();
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Could not save config.json");
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

} // namespace

Config::Config()
    : hotkeyVk(VK_F8), reloadConfigHotkeyVk(VK_F10), toggleLodHotkeyVk(VK_F9),
      hdrRadianceScale(rd::live::BridgeSettings{}.hdrRadianceScale),
      maxSampledSubChunksPerCapture(probe::kSubChunkCapacity) {}

rd::live::BridgeSettings bridgeSettings(const Config& c) {
    return {c.lodNear, c.lodFar, c.lodFogStart, c.lodFogEnd, c.hdrRadianceScale, c.allowLegacyComposite,
            c.allowArkeComposite, c.quality.uploadBudgetMode, c.blendLodAtVanillaEdge};
}

render::v2::V2PassOptions passSettings(const Config& config, render::v2::V2PassOptions pass) {
    pass.quality = config.quality;
    pass.enableHiZ = config.lodHiZ;
    const auto detail = config.lodSubdividePxSq;
    pass.blockDetailDistance = detail >= 48.0F ? 0.0F : detail >= ui::detailLevels[1].first ? 128.0F :
                               detail >= ui::detailLevels[2].first ? 192.0F : 256.0F;
    // 缺页仍优先加载；移动触发细化时不能在细页到齐前撤掉已有地表。
    pass.waitForFineCoverage = false;
    pass.debugLegacyProjectedError = config.debugLegacyProjectedError;
    pass.debugDisableMeshShaders = config.debugDisableMeshShaders;
    pass.traceSelectedKeys = config.traceLodStreaming;
    pass.watchedNode = config.debugWatchedLodNode;
    pass.subdividePxSq = config.lodSubdividePxSq;
    pass.coarsenPxSq = config.lodCoarsenPxSq;
    return pass;
}

ui::PanelSettings panelSettings(const Config& c) {
    return {c.enableLiveLod, c.lodRadiusChunks, c.lodHiZ, c.lodSubdividePxSq, c.lodCoarsenPxSq,
            c.language, c.hideVanillaDistanceFog, c.blendLodAtVanillaEdge, c.loadingHudPosition, c.quality,
            c.leavesMode, c.lodFogStart,
            c.lodFogEnd, c.hdrRadianceScale, c.meshWorkers};
}

nlohmann::json panelValues(const ui::PanelSettings& s) {
    const auto& q = s.quality;
    return {{"enableLiveLod", s.enabled}, {"lodRadiusChunks", s.radius}, {"lodHiZ", s.hiZ},
            {"lodSubdividePxSq", s.subdividePxSq}, {"lodCoarsenPxSq", s.coarsenPxSq},
            {"lodFogStart", s.fogStart}, {"lodFogEnd", s.fogEnd}, {"hdrRadianceScale", s.hdrRadianceScale},
            {"meshWorkers", s.meshWorkers}, {"loadingHudPosition", unsigned(s.loadingHudPosition)},
            {"uiLanguage", languageNames[unsigned(s.language)]}, {"hideVanillaDistanceFog", s.hideVanillaDistanceFog},
            {"blendLodAtVanillaEdge", s.blendLodAtVanillaEdge}, {"leavesMode", leavesNames[unsigned(s.leavesMode)]},
            {"aoStrength", q.aoStrength}, {"twoTapTerrainFilter", filterNames[unsigned(q.terrainFilter)]},
            {"detailSharpen", q.detailSharpen}, {"fancyWater", waterNames[unsigned(q.waterQuality)]}, {"lodMicroDetail", q.microDetail},
            {"lodSunShadows", shadowNames[unsigned(q.sunShadows)]},
            {"lodRenderScale", renderScaleNames[unsigned(q.lodRenderScale)]},
            {"vramBudgetMode", vramNames[unsigned(q.vramBudgetMode)]},
            {"uploadBudgetMode", uploadNames[unsigned(q.uploadBudgetMode)]}};
}

nlohmann::json panelChanges(const ui::PanelSettings& before, const ui::PanelSettings& after) {
    const auto oldValues = panelValues(before);
    auto changes = panelValues(after);
    for (const auto& [key, value] : oldValues.items())
        if (changes.at(key) == value) changes.erase(key);
    return changes;
}

void saveLodSettings(const std::filesystem::path& path, const Json& changes) {
    Json settings = Json::object();
    if (std::filesystem::exists(path)) {
        std::ifstream input(path, std::ios::binary);
        input >> settings;
        if (!settings.is_object()) throw std::invalid_argument("Expected a config object");
    }
    settings.update(changes);
    writeConfigAtomically(path, settings);
}

Config loadConfig(const std::filesystem::path& path, bool reload) {
    Json json = Json::object();
    const bool exists = std::filesystem::exists(path);
    if (reload && !exists) throw std::invalid_argument("config.json missing during reload");
    if (exists) {
        std::ifstream stream(path, std::ios::binary);
        stream >> json;
        if (!json.is_object()) {
            throw std::invalid_argument("config.json must contain a JSON object");
        }
    }
    Config config;
    config.enableM0CaptureHotkey = json.value("enableM0CaptureHotkey", false);
    config.traceNativeTerrainBuild = json.value("traceNativeTerrainBuild", false);
    config.hotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(readUnsigned(json, "hotkeyVk", config.hotkeyVk), 1, 254));
    config.enableSubChunkProbe = json.value("enableSubChunkProbe", config.enableSubChunkProbe);
    config.enablePixTrigger = json.value("enablePixTrigger", config.enablePixTrigger);
    config.enableD3d12TopologyProbe = json.value("enableD3d12TopologyProbe", config.enableD3d12TopologyProbe);
    config.enableLodBridge = json.value("enableLodBridge", config.enableLodBridge);
    config.enableLiveLod = json.value("enableLiveLod", config.enableLiveLod);
    config.enableSingleplayerPreImport = json.value("enableSingleplayerPreImport", config.enableSingleplayerPreImport);
    config.experimentalAutoRepairColumns = json.value("experimentalAutoRepairColumns", false);
    config.cacheCoarseMeshes = json.value("cacheCoarseMeshes", config.cacheCoarseMeshes);
    config.traceLodStreaming = json.value("traceLodStreaming", config.traceLodStreaming);
    if (const auto it = json.find("debugWatchedLodNode"); it != json.end() && it->is_array() && it->size() == 5 &&
        std::ranges::all_of(*it, [](const auto& v) { return v.is_number_integer() &&
            v.template get<double>() >= INT32_MIN && v.template get<double>() <= INT32_MAX; })) {
        const auto key = it->get<std::array<std::int32_t, 5>>();
        if (key[1] >= 0 && key[1] <= 9) config.debugWatchedLodNode = key;
    }
    auto& q = config.quality;
    q.aoStrength = json.value("aoStrength", q.aoStrength);
    if (!std::isfinite(q.aoStrength) || q.aoStrength < 0 || q.aoStrength > 1)
        throw std::invalid_argument("aoStrength must be between 0 and 1");
    q.terrainFilter = readLegacyQuality(json, "twoTapTerrainFilter", q.terrainFilter, filterNames);
    q.detailSharpen = json.value("detailSharpen", q.detailSharpen);
    q.waterQuality = readLegacyQuality(json, "fancyWater", q.waterQuality, waterNames);
    q.microDetail = json.value("lodMicroDetail", q.microDetail);
    q.sunShadows = readMode(json, "lodSunShadows", q.sunShadows, shadowNames);
    q.lodRenderScale = readMode(json, "lodRenderScale", q.lodRenderScale, renderScaleNames);
    q.vramBudgetMode = readMode(json, "vramBudgetMode", q.vramBudgetMode, vramNames);
    q.uploadBudgetMode = readMode(json, "uploadBudgetMode", q.uploadBudgetMode, uploadNames);
    config.leavesMode = readMode(json, "leavesMode", config.leavesMode, leavesNames);
    config.meshWorkers = static_cast<unsigned>(std::clamp<std::uint64_t>(readUnsigned(json, "meshWorkers", config.meshWorkers), 1, 8));
    config.allowLegacyComposite = json.value(json.contains("allowCompatibilityFallback")
        ? "allowCompatibilityFallback" : "allowLegacyComposite", config.allowLegacyComposite);
    config.lodHiZ = json.value("lodHiZ", config.lodHiZ);
    config.allowArkeComposite = json.value("allowArkeComposite", config.allowArkeComposite);
    // 旧版本自动写入 false；不能把那个默认值迁移成主动启用实验。
    config.debugLegacyProjectedError = json.value("debugLegacyProjectedError", false);
    config.debugDisableMeshShaders = json.value("debugDisableMeshShaders", config.debugDisableMeshShaders);
    config.debugDisableCachedPrefetch = json.value("debugDisableCachedPrefetch", false);
    config.debugDisableDemandImport = json.value("debugDisableDemandImport", false);
    config.hudDetails = json.value("hudDetails", config.hudDetails);
    config.hudLoading = json.value("hudLoading", config.hudLoading);
    config.hudTiming = json.value("hudTiming", config.hudTiming);
    config.hudMemory = json.value("hudMemory", config.hudMemory);
    config.hudRender = json.value("hudRender", config.hudRender);
    config.hudSlowRefresh = json.value("hudSlowRefresh", config.hudSlowRefresh);
    config.language = readMode(json, "uiLanguage", config.language, languageNames);
    config.hideVanillaDistanceFog = json.value("hideVanillaDistanceFog", config.hideVanillaDistanceFog);
    config.blendLodAtVanillaEdge = json.value("blendLodAtVanillaEdge", config.blendLodAtVanillaEdge);
    config.loadingHudPosition = static_cast<ui::LoadingHudPosition>(std::min(
        readUnsigned(json, "loadingHudPosition", static_cast<unsigned>(config.loadingHudPosition)),
        static_cast<std::uint64_t>(ui::LoadingHudPosition::UpperRight)));
    const auto subdivide = json.value("lodSubdividePxSq", config.lodSubdividePxSq);
    const auto coarsen = json.value("lodCoarsenPxSq", config.lodCoarsenPxSq);
    if (!std::isfinite(subdivide) || !std::isfinite(coarsen)) {
        throw std::invalid_argument("LOD thresholds must be finite");
    }
    config.lodSubdividePxSq = std::clamp(subdivide, ui::kMinSubdivide, ui::kMaxSubdivide);
    config.lodCoarsenPxSq = std::clamp(coarsen, ui::kMinCoarsen, config.lodSubdividePxSq * ui::kCoarsenRatio);
    config.lodRadiusChunks = static_cast<unsigned>(std::clamp<std::uint64_t>(
        readUnsigned(json, "lodRadiusChunks", config.lodRadiusChunks), ui::kMinRadiusChunks, ui::kMaxRadiusChunks));
    config.reloadConfigHotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(
        readUnsigned(json, "reloadConfigHotkeyVk", config.reloadConfigHotkeyVk), 1, 254));
    config.toggleLodHotkeyVk = static_cast<int>(std::clamp<std::uint64_t>(
        readUnsigned(json, "toggleLodHotkeyVk", config.toggleLodHotkeyVk), 1, 254));
    config.pocMode = json.value("pocMode", config.pocMode);
    if (config.pocMode != "off" && config.pocMode != "occlusion_ring" && config.pocMode != "sqlite_preview")
        throw std::invalid_argument("Unknown pocMode in config.json");
    config.pocWorldDbPath = json.value("pocWorldDbPath", config.pocWorldDbPath);
    const float lodNear = json.value("lodNear", config.lodNear);
    const float lodFar = json.value("lodFar", config.lodFar);
    const float lodFogStart = json.value("lodFogStart", config.lodFogStart);
    const float lodFogEnd = json.value("lodFogEnd", config.lodFogEnd);
    const float hdrRadianceScale = json.value("hdrRadianceScale", config.hdrRadianceScale);
    if (!std::isfinite(lodNear) || !std::isfinite(lodFar) ||
        !std::isfinite(lodFogStart) || !std::isfinite(lodFogEnd) || !std::isfinite(hdrRadianceScale)) {
        throw std::invalid_argument("LOD clip, fog and HDR settings must be finite");
    }
    config.lodNear = std::clamp(lodNear, 0.1F, 128.0F);
    config.lodFar = std::clamp(lodFar, 256.0F, 65536.0F);
    config.lodFogStart = std::max(0.0F, lodFogStart);
    config.lodFogEnd = std::max(config.lodFogStart + 64.0F, lodFogEnd);
    config.hdrRadianceScale = std::clamp(hdrRadianceScale, 0.005F, 4.0F);
    config.maxSampledSubChunksPerCapture = static_cast<std::size_t>(std::min<std::uint64_t>(
        readUnsigned(json, "maxSampledSubChunksPerCapture", probe::kSubChunkCapacity), probe::kSubChunkCapacity));
    config.autoCaptureOnceAfterFrames = readUnsigned(json, "autoCaptureOnceAfterFrames", 0);

    // Older releases wrote the resolved thresholds even when the player used a stock preset.
    // Only migrate a complete matching preset. Explicit custom combinations keep their values.
    if (!json.contains("lodDetailPresetVersion") && json.contains("lodRadiusChunks") &&
        json.contains("lodSubdividePxSq") && json.contains("lodCoarsenPxSq")) {
        constexpr std::array<ui::ThresholdPair, 4> oldThresholds{{{16, 9}, {4, 2.25F}, {2, 1.25F}, {0.5F, 0.32F}}};
        const auto saved = panelSettings(config);
        for (auto preset : {ui::QualityPreset::Low, ui::QualityPreset::Balanced, ui::QualityPreset::High, ui::QualityPreset::Ultra}) {
            const auto old = oldThresholds[static_cast<unsigned>(preset)];
            if (saved.subdividePxSq != old.first || saved.coarsenPxSq != old.second) continue;
            auto expected = saved;
            ui::applyPreset(expected, preset);
            auto migrated = saved;
            migrated.subdividePxSq = expected.subdividePxSq;
            migrated.coarsenPxSq = expected.coarsenPxSq;
            if (!json.contains("lodMicroDetail")) migrated.quality.microDetail = expected.quality.microDetail;
            if (migrated == expected) {
                config.lodSubdividePxSq = migrated.subdividePxSq;
                config.lodCoarsenPxSq = migrated.coarsenPxSq;
            }
            break;
        }
    }
    if (!json.contains("lodMicroDetail")) {
        // Preserve a saved pre-Ultra Low preset; all other old configurations default to micro-detail on.
        auto legacy = panelSettings(config);
        legacy.quality.microDetail = false;
        q.microDetail = ui::qualityPreset(legacy) != ui::QualityPreset::Low;
    }
    const auto original = json;
    if (!json.contains("lodDetailPresetVersion")) json["lodDetailPresetVersion"] = 1;
    json["enableM0CaptureHotkey"] = config.enableM0CaptureHotkey;
    json["traceNativeTerrainBuild"] = config.traceNativeTerrainBuild;
    json["hotkeyVk"] = config.hotkeyVk;
    json["enableSubChunkProbe"] = config.enableSubChunkProbe;
    json["enablePixTrigger"] = config.enablePixTrigger;
    json["enableD3d12TopologyProbe"] = config.enableD3d12TopologyProbe;
    json["enableLodBridge"] = config.enableLodBridge;
    json["enableLiveLod"] = config.enableLiveLod;
    json["enableSingleplayerPreImport"] = config.enableSingleplayerPreImport;
    json["experimentalAutoRepairColumns"] = config.experimentalAutoRepairColumns;
    json["cacheCoarseMeshes"] = config.cacheCoarseMeshes;
    json["traceLodStreaming"] = config.traceLodStreaming;
    if (config.debugWatchedLodNode) json["debugWatchedLodNode"] = *config.debugWatchedLodNode;
    json["aoStrength"] = q.aoStrength;
    if (!json.contains("twoTapTerrainFilter")) json["twoTapTerrainFilter"] = filterNames[unsigned(q.terrainFilter)];
    json["detailSharpen"] = q.detailSharpen;
    if (!json.contains("fancyWater")) json["fancyWater"] = waterNames[unsigned(q.waterQuality)];
    json["lodMicroDetail"] = q.microDetail;
    json["lodSunShadows"] = shadowNames[unsigned(q.sunShadows)];
    json["lodRenderScale"] = renderScaleNames[unsigned(q.lodRenderScale)];
    json["vramBudgetMode"] = vramNames[unsigned(q.vramBudgetMode)];
    json["uploadBudgetMode"] = uploadNames[unsigned(q.uploadBudgetMode)];
    json["leavesMode"] = leavesNames[unsigned(config.leavesMode)];
    json["meshWorkers"] = config.meshWorkers;
    json.erase("extendVanillaFog");
    json["allowCompatibilityFallback"] = config.allowLegacyComposite;
    json["allowArkeComposite"] = config.allowArkeComposite;
    json.erase("allowLegacyComposite");
    json["lodHiZ"] = config.lodHiZ;
    json.erase("debugLegacyReady");
    json.erase("experimentalCoverageReadiness");
    json["debugLegacyProjectedError"] = config.debugLegacyProjectedError;
    json["debugDisableMeshShaders"] = config.debugDisableMeshShaders;
    json["debugDisableCachedPrefetch"] = config.debugDisableCachedPrefetch;
    json["debugDisableDemandImport"] = config.debugDisableDemandImport;
    json["hudDetails"] = config.hudDetails;
    json["hudLoading"] = config.hudLoading;
    json["hudTiming"] = config.hudTiming;
    json["hudMemory"] = config.hudMemory;
    json["hudRender"] = config.hudRender;
    json["hudSlowRefresh"] = config.hudSlowRefresh;
    json["blendLodAtVanillaEdge"] = config.blendLodAtVanillaEdge;
    json["uiLanguage"] = languageNames[unsigned(config.language)];
    json["hideVanillaDistanceFog"] = config.hideVanillaDistanceFog;
    json["loadingHudPosition"] = static_cast<unsigned>(config.loadingHudPosition);
    json["lodSubdividePxSq"] = config.lodSubdividePxSq;
    json["lodCoarsenPxSq"] = config.lodCoarsenPxSq;
    json["lodRadiusChunks"] = config.lodRadiusChunks;
    json["reloadConfigHotkeyVk"] = config.reloadConfigHotkeyVk;
    json["toggleLodHotkeyVk"] = config.toggleLodHotkeyVk;
    json["pocMode"] = config.pocMode;
    json["pocWorldDbPath"] = config.pocWorldDbPath;
    json["lodNear"] = config.lodNear;
    json["lodFar"] = config.lodFar;
    json["lodFogStart"] = config.lodFogStart;
    json["lodFogEnd"] = config.lodFogEnd;
    json["hdrRadianceScale"] = config.hdrRadianceScale;
    json["maxSampledSubChunksPerCapture"] = config.maxSampledSubChunksPerCapture;
    json["autoCaptureOnceAfterFrames"] = config.autoCaptureOnceAfterFrames;
    if (!reload && (!exists || json != original)) {
        writeConfigAtomically(path, json);
    }
    return config;
}

} // namespace horizon::mc::v26_60_9
