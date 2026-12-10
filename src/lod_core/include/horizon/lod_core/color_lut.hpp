#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <map>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace horizon::lod {

struct FaceTextureAtlas {
    static constexpr unsigned width = 16;
    static constexpr unsigned texelsPerFace = 341;
    std::vector<std::array<std::uint32_t, texelsPerFace>> faces;

    std::map<std::uint32_t, std::uint32_t> animations;

    std::map<std::uint32_t, std::uint32_t> distantLeaves;
};

inline constexpr std::uint32_t kFaceTint = 1u << 16;
inline constexpr std::uint32_t kFaceTintMask = 1u << 17;
inline constexpr std::uint32_t kFaceCutout = 1u << 18;
inline constexpr std::uint32_t kFaceGlass = 1u << 19;
inline constexpr std::uint32_t kFaceAnimated = 1u << 28;
inline constexpr std::uint32_t kFaceModelUv = 1u << 31;

struct BlockModelFace {
    std::array<std::array<std::int16_t,3>,4> corners;
    std::array<std::int8_t,3> normal;
    std::uint32_t texture{};
    bool doubleSided{};
    std::array<std::array<std::uint8_t,2>,4> uv{{{0,0},{255,0},{255,255},{0,255}}};
};
using BlockModel = std::vector<BlockModelFace>;

struct NativeBlockModels {
    std::map<unsigned,BlockModel> models;
    std::array<std::uint8_t,256> stairOccupancy{};
};
inline constexpr unsigned nativeFenceKey(unsigned connections) { return 0x100 + connections; }
inline constexpr unsigned nativeStairKey(unsigned shape, unsigned occupancy) { return 0x200 + (shape & 7)*256 + occupancy; }

struct MaterialStyle {
    std::array<float, 3> topLinear{};
    std::array<float, 3> sideLinear{};
    SpanFlags surface{SpanFlags::Opaque};
    float alpha{1.0F};
    std::array<std::uint32_t, 6> faces{};
    std::array<float, 3> textureTint{1, 1, 1};

    std::int8_t bakedFaces{-1};
    bool bakedOpaqueBoundary{};
    [[nodiscard]] bool sealsCell() const noexcept { return bakedFaces < 0 || bakedOpaqueBoundary; }
};

std::vector<std::filesystem::path> activeWorldResourcePacks(const std::filesystem::path& world);
std::vector<std::filesystem::path> activeGlobalResourcePacks(const std::filesystem::path& common);
std::vector<std::filesystem::path> activeWorldBehaviorPacks(const std::filesystem::path& world);

class ColorLut {
public:
    using Table = std::map<std::string, MaterialStyle, std::less<>>;
    using Emissions = std::map<std::string, std::uint8_t, std::less<>>;

    ColorLut();
    [[nodiscard]] MaterialStyle lookup(std::string_view material) const;
    [[nodiscard]] bool blocksLight(std::string_view name) const {
        const auto style = lookup(name);
        return style.surface == SpanFlags::Opaque && style.sealsCell() && !model(name);
    }
    [[nodiscard]] std::uint8_t emission(std::string_view material, std::uint8_t shape = 0) const noexcept;
    [[nodiscard]] MaterialStyle tinted(std::string_view material, std::string_view biome) const;
    [[nodiscard]] std::uint64_t meshFingerprint() const;

    std::size_t loadResourcePack(const std::filesystem::path& root,
                                 std::span<const std::filesystem::path> overlays = {},
                                 std::span<const std::filesystem::path> behaviors = {}, bool transparentLeaves = true);
    [[nodiscard]] const BlockModel* model(std::string_view name) const noexcept {
        const auto it = models_.find(name);
        return it == models_.end() ? nullptr : it->second.get();
    }
    [[nodiscard]] std::uint32_t wheatFace(unsigned stage) const noexcept { return wheatFaces_[stage & 7]; }
    std::shared_ptr<const NativeBlockModels> nativeModels;
    [[nodiscard]] const BlockModel* nativeModel(unsigned key) const noexcept {
        if (!nativeModels) return nullptr;
        const auto it = nativeModels->models.find(key);
        return it == nativeModels->models.end() ? nullptr : &it->second;
    }
    [[nodiscard]] std::uint32_t snowyGrassFace() const noexcept { return snowyGrassFace_; }
    void replaceOverrides(Table overrides);
    [[nodiscard]] const auto& atlas() const noexcept { return atlas_; }

private:
    std::shared_ptr<const FaceTextureAtlas> atlas_;
    std::map<std::string, std::uint32_t, std::less<>> waterColors_;
    std::vector<std::array<std::uint32_t,3>> biomeColors_;
    std::uint32_t snowyGrassFace_{};
    std::uint32_t lilyPadTint_{0x208030};
    std::array<std::uint32_t,8> wheatFaces_{};
    Table defaults_;
    Table overrides_;
    Emissions emissions_;
    std::map<std::string, std::shared_ptr<const BlockModel>, std::less<>> models_;
    MaterialStyle fallback_;
};

}
