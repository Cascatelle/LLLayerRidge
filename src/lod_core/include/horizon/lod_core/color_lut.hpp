#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace horizon::lod {

// Optional visuals supplied by Tessera's API 5. 3LR asks for one block's six face
// targets directly; Tessera resolves its rules and returns baked texture PNGs.
struct TesseraVisuals {
    using FaceQuery    = std::function<std::array<std::string, 6>(std::string_view)>;
    using TextureQuery = std::function<std::vector<unsigned char>(std::string_view)>;
    using CtmQuery     = std::function<std::string(std::string_view, unsigned, std::uint8_t, int, int, int, bool)>;
    using CtmRawQuery = std::function<int(const char*, unsigned, std::uint8_t, int, int, int, bool, char*, int)>;
    using CtmTextures  = std::function<std::vector<std::string>()>;
    FaceQuery        faces;
    TextureQuery     texture;
    CtmQuery         ctm;
    CtmTextures      ctmTextures;
    std::uint64_t    revision{};
    // Returns the number of bytes (excluding NUL), including when capacity is insufficient.
    CtmRawQuery ctmRaw;
    [[nodiscard]] bool hasCtmQuery() const noexcept { return bool(ctmRaw) || bool(ctm); }
    [[nodiscard]] bool probesCtm(const std::string& material, unsigned face, std::uint8_t mask,
                                 int x, int y, int z, bool above) const;
};

// Five mip levels per 16x16 face, stored largest first, with sRGB bytes and linear alpha.
struct FaceTextureAtlas {
    static constexpr unsigned width = 16;
    static constexpr unsigned texelsPerFace = 341;
    std::vector<std::array<std::uint32_t, texelsPerFace>> faces;
    // One-based first frame -> sequence length, ticks per frame, and interpolation bit.
    std::map<std::uint32_t, std::uint32_t> animations;
    // One-based first frame -> first opaque leaf frame, in the same playback order.
    std::map<std::uint32_t, std::uint32_t> distantLeaves;
};

// Low 16 bits contain a one-based atlas index. Zero selects the flat color.
inline constexpr std::uint32_t kFaceTint = 1u << 16;
inline constexpr std::uint32_t kFaceTintMask = 1u << 17;
inline constexpr std::uint32_t kFaceCutout = 1u << 18;
inline constexpr std::uint32_t kFaceGlass = 1u << 19;
inline constexpr std::uint32_t kFaceAnimated = 1u << 28;
inline constexpr std::uint32_t kFaceModelUv = 1u << 31;

struct BlockModelFace {
    std::array<std::array<std::int16_t,3>,4> corners; // Block-local sixteenths, including the rotated pivot.
    std::array<std::int8_t,3> normal;
    std::uint32_t texture{};
    bool doubleSided{};
    std::array<std::array<std::uint8_t,2>,4> uv{{{0,0},{255,0},{255,255},{0,255}}};
};
using BlockModel = std::vector<BlockModelFace>;

// Templates use normalized sprite UVs. Resolve the current pack's atlas index at draw time.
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
    std::array<std::uint32_t, 6> faces{}; // -X, +X, -Y, +Y, -Z, +Z.
    std::array<float, 3> textureTint{1, 1, 1};
    // Negative for ordinary materials. Coverage is independent of atlas capacity.
    std::int8_t bakedFaces{-1};
    bool bakedOpaqueBoundary{};
    [[nodiscard]] bool sealsCell() const noexcept { return bakedFaces < 0 || bakedOpaqueBoundary; }
};

// Return selected, locally installed world/global resource-pack folders in overlay order.
std::vector<std::filesystem::path> activeWorldResourcePacks(const std::filesystem::path& world);
std::vector<std::filesystem::path> activeGlobalResourcePacks(const std::filesystem::path& common);
std::vector<std::filesystem::path> activeWorldBehaviorPacks(const std::filesystem::path& world);

class ColorLut {
public:
    using Table = std::map<std::string, MaterialStyle, std::less<>>;
    using Emissions = std::map<std::string, std::uint8_t, std::less<>>;

    ColorLut();
    ColorLut(ColorLut const& other);
    ColorLut& operator=(ColorLut const& other);
    [[nodiscard]] MaterialStyle lookup(std::string_view material) const;
    [[nodiscard]] bool blocksLight(std::string_view name) const {
        const auto style = lookup(name);
        return style.surface == SpanFlags::Opaque && style.sealsCell() && !model(name);
    }
    [[nodiscard]] std::uint8_t emission(std::string_view material, std::uint8_t shape = 0) const noexcept;
    [[nodiscard]] MaterialStyle tinted(std::string_view material, std::string_view biome) const;
    [[nodiscard]] std::uint64_t meshFingerprint() const;
    [[nodiscard]] std::uint64_t styleGeneration() const noexcept { return styleGeneration_; }
    [[nodiscard]] std::uint32_t blockKey(std::string_view material, std::uint8_t shape) const noexcept;
    [[nodiscard]] bool ctmEnabled() const noexcept { return tesseraVisuals_ && tesseraVisuals_->hasCtmQuery() && !ctmFaces_.empty(); }
    [[nodiscard]] bool ctmEnabledFor(std::string_view material) const noexcept { return ctmIds_.contains(material); }
    // Dense, stable id of a material with CTM rules (zero when it has none).
    [[nodiscard]] std::uint16_t ctmId(std::string_view material) const noexcept;
    [[nodiscard]] std::uint32_t ctmFaceId(std::uint16_t ctmId, unsigned face, std::uint8_t neighbours,
                                          int x, int y, int z, bool aboveSame, std::uint32_t original) const;
    [[nodiscard]] std::uint32_t ctmFace(std::string_view material, unsigned face, std::uint8_t neighbours,
                                         int x, int y, int z, bool aboveSame, std::uint32_t original) const;
    [[nodiscard]] std::vector<std::pair<std::string, std::uint32_t>> blockKeys() const;
    // Returns the number of block definitions with usable texture samples.
    std::size_t loadResourcePack(const std::filesystem::path& root,
                                 std::span<const std::filesystem::path> overlays = {},
                                 std::span<const std::filesystem::path> behaviors = {}, bool transparentLeaves = true);
    std::size_t loadResourcePack(const std::filesystem::path& root,
                                 std::span<const std::filesystem::path> overlays,
                                 std::span<const std::filesystem::path> behaviors, bool transparentLeaves,
                                 std::shared_ptr<const TesseraVisuals> const& external);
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
    void indexBlocks();

    std::shared_ptr<const FaceTextureAtlas> atlas_;
    std::map<std::string, std::uint32_t, std::less<>> waterColors_;
    std::vector<std::array<std::uint32_t,3>> biomeColors_;
    std::uint32_t snowyGrassFace_{};
    std::uint32_t lilyPadTint_{0x208030}; // Vanilla terrain atlas tint for waterlily.
    std::array<std::uint32_t,8> wheatFaces_{};
    Table defaults_;
    Table overrides_;
    Emissions emissions_;
    std::map<std::string, std::shared_ptr<const BlockModel>, std::less<>> models_;
    std::map<std::string, std::uint32_t, std::less<>> blockIndex_;
    std::shared_ptr<const TesseraVisuals> tesseraVisuals_;
    std::set<std::string> ctmTextureNames_;
    std::map<std::string, std::uint16_t, std::less<>> ctmIds_;
    std::vector<std::string> ctmIdNames_;
    // Immutable structure after load: one atomic slot per (ctm id, face, mask+above).
    // Identifies the loaded atlas mappings across copies of the same LUT.
    std::uint64_t ctmCacheGeneration_{};
    struct TextureNameHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
    };
    std::unordered_map<std::string, std::uint32_t, TextureNameHash, std::equal_to<>> ctmFaces_;
    static std::uint64_t nextStyleGeneration() noexcept;
    std::uint64_t styleGeneration_{nextStyleGeneration()};
    MaterialStyle fallback_;
};

} // namespace horizon::lod
