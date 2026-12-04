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
    config.meshWorkers = static_cast<unsigned>(std::clamp<std::uint64_t>(readUnsigned(json, "meshWorkers", config.meshWorkers), 1, 4));
    config.allowLegacyComposite = json.value(json.contains("allowCompatibilityFallback")
        ? "allowCompatibilityFallback" : "allowLegacyComposite", config.allowLegacyComposite);
    config.lodHiZ = json.value("lodHiZ", config.lodHiZ);
    config.allowArkeComposite = json.value("allowArkeComposite", config.allowArkeComposite);
    // 旧版本自动写入 false；不能把那个默认值迁移成主动启用实验。
    config.debugLegacyReady = !json.value("experimentalCoverageReadiness", false);
    config.debugLegacyProjectedError = json.value("debugLegacyProjectedError", false);
    config.debugDisableCachedPrefetch = json.value("debugDisableCachedPrefetch", false);
    config.debugDisableDemandImport = json.value("debugDisableDemandImport", false);
    config.panelEnglish = json.value("panelLanguage", std::string{"zh-CN"}) == "en-US";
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
    config.lodNear = std::clamp(json.value("lodNear", config.lodNear), 0.1F, 128.0F);
    config.lodFar = std::clamp(json.value("lodFar", config.lodFar), 256.0F, 65536.0F);
    config.lodFogStart = std::max(0.0F, json.value("lodFogStart", config.lodFogStart));
    config.lodFogEnd = std::max(config.lodFogStart + 64.0F, json.value("lodFogEnd", config.lodFogEnd));
    config.hdrRadianceScale = std::clamp(json.value("hdrRadianceScale", config.hdrRadianceScale), 0.005F, 4.0F);
    config.maxSampledSubChunksPerCapture = static_cast<std::size_t>(std::min<std::uint64_t>(
        readUnsigned(json, "maxSampledSubChunksPerCapture", probe::kSubChunkCapacity), probe::kSubChunkCapacity));
    config.autoCaptureOnceAfterFrames = readUnsigned(json, "autoCaptureOnceAfterFrames", 0);

    const auto original = json;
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
    json["meshWorkers"] = config.meshWorkers;
    json.erase("extendVanillaFog");
    json["allowCompatibilityFallback"] = config.allowLegacyComposite;
    json["allowArkeComposite"] = config.allowArkeComposite;
    json.erase("allowLegacyComposite");
    json["lodHiZ"] = config.lodHiZ;
    json.erase("debugLegacyReady");
    json["experimentalCoverageReadiness"] = !config.debugLegacyReady;
    json["debugLegacyProjectedError"] = config.debugLegacyProjectedError;
    json["debugDisableCachedPrefetch"] = config.debugDisableCachedPrefetch;
    json["debugDisableDemandImport"] = config.debugDisableDemandImport;
    json["panelLanguage"] = config.panelEnglish ? "en-US" : "zh-CN";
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
