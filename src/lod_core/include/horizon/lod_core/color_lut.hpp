#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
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
    // True only when every rule for the material is independent of x/y/z.
    // Providers without rule metadata leave this empty.
    std::function<bool(std::string_view)> ctmPositionIndependent;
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
    ColorLut(const ColorLut&) = default;
    ColorLut& operator=(const ColorLut&) = default;
    struct MaterialLookup {
        MaterialStyle style;
        const BlockModel* model{};
        std::optional<std::uint8_t> emissionOverride;
        std::uint32_t index{};

        [[nodiscard]] std::uint8_t emission(std::string_view material, std::uint8_t shape) const noexcept;
        [[nodiscard]] std::uint32_t blockKey(std::string_view material, std::uint8_t shape) const noexcept;
    };

    [[nodiscard]] MaterialLookup describe(std::string_view material) const;
    [[nodiscard]] MaterialStyle lookup(std::string_view material) const;
    [[nodiscard]] bool blocksLight(std::string_view name) const {
        const auto material = describe(name);
        return material.style.surface == SpanFlags::Opaque && material.style.sealsCell() && !material.model;
    }
    [[nodiscard]] std::uint8_t emission(std::string_view material, std::uint8_t shape = 0) const noexcept;
    [[nodiscard]] MaterialStyle tinted(std::string_view material, std::string_view biome) const;
    [[nodiscard]] MaterialStyle tinted(MaterialStyle style, std::string_view material, std::string_view biome) const;
    [[nodiscard]] std::uint64_t meshFingerprint() const;
    [[nodiscard]] std::uint64_t styleGeneration() const noexcept { return data_->styleGeneration; }
    [[nodiscard]] std::uint32_t blockKey(std::string_view material, std::uint8_t shape) const noexcept;
    [[nodiscard]] bool ctmEnabled() const noexcept { return data_->tesseraVisuals && data_->tesseraVisuals->hasCtmQuery() && !data_->ctmFaces.empty(); }
    [[nodiscard]] bool ctmEnabledFor(std::string_view material) const noexcept { return ctmId(material) != 0; }
    // Dense, stable id of a material with CTM rules (zero when it has none).
    [[nodiscard]] std::uint16_t ctmId(std::string_view material) const noexcept;
    [[nodiscard]] std::uint32_t ctmFaceId(std::uint16_t ctmId, unsigned face, std::uint8_t neighbours,
                                          int x, int y, int z, bool aboveSame, std::uint32_t original) const;
    [[nodiscard]] std::uint32_t ctmFace(std::string_view material, unsigned face, std::uint8_t neighbours,
                                         int x, int y, int z, bool aboveSame, std::uint32_t original) const;
    [[nodiscard]] std::vector<std::pair<std::string, std::uint32_t>> blockKeys() const;
    struct ResourcePackLoadStats {
        std::size_t blockArchivesRead{};
        std::size_t textureCandidatesTried{};
    };

    // Returns the number of block definitions with usable texture samples.
    std::size_t loadResourcePack(const std::filesystem::path& root,
                                 std::span<const std::filesystem::path> overlays = {},
                                 std::span<const std::filesystem::path> behaviors = {}, bool transparentLeaves = true);
    std::size_t loadResourcePack(const std::filesystem::path& root,
                                 std::span<const std::filesystem::path> overlays,
                                 std::span<const std::filesystem::path> behaviors, bool transparentLeaves,
                                 std::shared_ptr<const TesseraVisuals> const& external,
                                 ResourcePackLoadStats* stats = nullptr);
    [[nodiscard]] const BlockModel* model(std::string_view name) const noexcept;
    [[nodiscard]] std::uint32_t wheatFace(unsigned stage) const noexcept { return data_->wheatFaces[stage & 7]; }
    std::shared_ptr<const NativeBlockModels> nativeModels;
    [[nodiscard]] const BlockModel* nativeModel(unsigned key) const noexcept {
        if (!nativeModels) return nullptr;
        const auto it = nativeModels->models.find(key);
        return it == nativeModels->models.end() ? nullptr : &it->second;
    }
    [[nodiscard]] std::uint32_t snowyGrassFace() const noexcept { return data_->snowyGrassFace; }
    void replaceOverrides(Table overrides);
    [[nodiscard]] const auto& atlas() const noexcept { return data_->atlas; }

private:
    struct TransparentHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
    };

    struct NameParts {
        std::string_view prefix, name, suffix;
    };
    struct BlockNameHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept { return (*this)(NameParts{{}, name, {}}); }
        std::size_t operator()(NameParts key) const noexcept {
            std::uint64_t hash = 14695981039346656037ULL;
            for (const auto part : {key.prefix, key.name, key.suffix})
                for (const unsigned char byte : part) hash = (hash ^ byte) * 1099511628211ULL;
            return static_cast<std::size_t>(hash);
        }
    };
    struct BlockNameEqual {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
        bool operator()(std::string_view a, NameParts b) const noexcept {
            return a.size() == b.prefix.size() + b.name.size() + b.suffix.size() &&
                   a.starts_with(b.prefix) && a.ends_with(b.suffix) &&
                   a.substr(b.prefix.size(), b.name.size()) == b.name;
        }
        bool operator()(NameParts a, std::string_view b) const noexcept { return (*this)(b, a); }
    };

    struct BlockEntry {
        std::optional<MaterialStyle> defaults;
        std::optional<MaterialStyle> overrideStyle;
        std::optional<std::uint8_t> emission;
        std::shared_ptr<const BlockModel> model;
        std::uint32_t index{};
        std::uint16_t ctmId{};
    };

    struct Data {
        std::unordered_map<std::string, BlockEntry, BlockNameHash, BlockNameEqual> blocks;
        std::size_t longestBlockName{};
        std::shared_ptr<const FaceTextureAtlas> atlas;
        std::unordered_map<std::string, std::uint32_t, TransparentHash, std::equal_to<>> waterColors;
        std::vector<std::array<std::uint32_t, 3>> biomeColors;
        std::uint32_t snowyGrassFace{};
        std::uint32_t lilyPadTint{0x208030};
        std::array<std::uint32_t, 8> wheatFaces{};
        std::shared_ptr<const TesseraVisuals> tesseraVisuals;
        std::unordered_map<std::string, std::uint32_t, TransparentHash, std::equal_to<>> ctmFaces;
        std::vector<std::string> ctmIdNames;
        std::vector<bool> ctmPositionIndependent;
        std::uint64_t ctmCacheGeneration{};
        std::uint64_t styleGeneration{nextStyleGeneration()};
        MaterialStyle fallback;

        [[nodiscard]] const BlockEntry* find(std::string_view name) const noexcept {
            const auto it = blocks.find(name);
            return it == blocks.end() ? nullptr : &it->second;
        }
        [[nodiscard]] const BlockEntry* findAlias(std::string_view prefix, std::string_view name, std::string_view suffix) const noexcept {
            const auto it = blocks.find(NameParts{prefix, name, suffix});
            return it == blocks.end() ? nullptr : &it->second;
        }
        void indexBlocks();
        void setOverrides(const Table& overrides);
    };

    static std::shared_ptr<const Data> makeDefaults();
    static std::uint64_t nextStyleGeneration() noexcept;
    [[nodiscard]] static MaterialStyle lookup(const Data& data, const BlockEntry* entry, std::string_view material);
    std::shared_ptr<const Data> data_;
};

} // namespace horizon::lod
