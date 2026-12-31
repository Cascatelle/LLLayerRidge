#include "biome_climate.hpp"
#include "horizon/lod_core/color_lut.hpp"
#include "block_models.hpp"
#include <nlohmann/json.hpp>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 4096
#include <stb/stb_image.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <ranges>
#include <limits>
#include <optional>
#include <span>
#include <set>
#include <tuple>
#include <vector>

namespace horizon::lod {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Bytes = std::vector<unsigned char>;
using Color = std::array<float, 3>;

Bytes read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in.tellg();
    if (size <= 0 || size > 64 * 1024 * 1024) return {};
    Bytes data(static_cast<std::size_t>(size));
    in.seekg(0);
    return in.read(reinterpret_cast<char*>(data.data()), size) ? data : Bytes{};
}

Json jsonFile(const fs::path& path) {
    std::ifstream in(path);
    return in ? Json::parse(in, nullptr, false, true) : Json{};
}

unsigned le32(const unsigned char* p) {
    return unsigned(p[0]) | unsigned(p[1]) << 8 | unsigned(p[2]) << 16 | unsigned(p[3]) << 24;
}

// Bedrock's version-1 directory archive has a 16-byte header followed by fixed
// 256-byte entries. Offsets are relative to the end of that index.
struct Archive {
    Bytes bytes;
    std::map<std::string, std::span<const unsigned char>, std::less<>> entries;
    explicit Archive(const fs::path& path) : bytes(read(path)) {
        if (bytes.size() < 16 || le32(bytes.data()) != 0xb125277d || le32(bytes.data() + 4) != 0x267052a0 ||
            le32(bytes.data() + 12) != 1)
            return;
        const auto count = le32(bytes.data() + 8);
        if (count > (bytes.size() - 16) / 256) return;
        auto payload = std::span<const unsigned char>(bytes).subspan(16 + std::size_t(count) * 256);
        for (unsigned i = 0; i < count; ++i) {
            const auto* entry = bytes.data() + 16 + i * 256;
            const auto offset = le32(entry + 248), length = le32(entry + 252);
            if (entry[0] > 247 || offset > payload.size() || length > payload.size() - offset) continue;
            entries.emplace(std::string(reinterpret_cast<const char*>(entry + 1), entry[0]),
                            payload.subspan(offset, length));
        }
    }
};

struct TextureSample {
    Color average{};
    std::array<std::uint32_t, FaceTextureAtlas::texelsPerFace> mips{};
    bool tintMask{};
    bool hasHoles{};
};

struct TexelSum {
    double rgb[3]{};
    double weight{}, alpha{}, area{};
    void add(const TexelSum& other) {
        for (int c = 0; c < 3; ++c) rgb[c] += other.rgb[c];
        weight += other.weight;
        alpha += other.alpha;
        area += other.area;
    }
};

TextureSample bakeFrame(const unsigned char* pixels, int w, int h, bool tintMask, bool foliage = false) {
    static const auto linear = [] {
        std::array<double, 256> lut{};
        for (std::size_t i = 0; i < lut.size(); ++i) {
            const double v = i / 255.0;
            lut[i] = v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
        }
        return lut;
    }();
    constexpr int width = FaceTextureAtlas::width;
    std::array<TexelSum, width * width> grid{};
    for (int y = 0; y < width; ++y) {
        const double y0 = double(y * h) / width, y1 = double((y + 1) * h) / width;
        for (int x = 0; x < width; ++x) {
            const double x0 = double(x * w) / width, x1 = double((x + 1) * w) / width;
            auto& sum = grid[y * width + x];
            for (int sy = int(y0); sy < y1; ++sy) {
                const auto dy = std::min(y1, sy + 1.0) - std::max(y0, double(sy));
                for (int sx = int(x0); sx < x1; ++sx) {
                    const double area = dy * (std::min(x1, sx + 1.0) - std::max(x0, double(sx)));
                    const auto* p = pixels + 4 * (sy * w + sx);
                    // The native foliage atlas filters straight RGBA. Bedrock leaf sprites
                    // carry shaded RGB even in transparent texels; alpha still controls coverage.
                    const double weight = area * (tintMask || foliage ? 255 : p[3]);
                    sum.area += area;
                    sum.alpha += area * p[3];
                    sum.weight += weight;
                    for (int c = 0; c < 3; ++c)
                        sum.rgb[c] += (foliage ? p[c] / 255.0 : linear[p[c]]) * weight;
                }
            }
        }
    }
    TextureSample sample;
    sample.tintMask = tintMask;
    std::size_t offset{};
    for (int n = width; ; n /= 2) {
        for (int i = 0; i < n*n; ++i) {
            const auto& sum = grid[i];
            auto pixel = static_cast<std::uint32_t>(std::lround(sum.alpha / sum.area)) << 24;
            if (sum.weight > 0) {
                for (int c = 0; c < 3; ++c) {
                    const auto value = std::clamp(sum.rgb[c] / sum.weight, 0.0, 1.0);
                    const auto srgb = foliage ? value : value <= 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1 / 2.4) - 0.055;
                    const auto channel = static_cast<std::uint32_t>(std::lround(srgb * 255));
                    pixel |= channel << (8 * c);
                    if (n == 1) sample.average[c] = float(foliage ? linear[channel] : value);
                }
            }
            sample.mips[offset++] = pixel;
        }
        if (n == 1) break;
        for (int y = 0; y < n/2; ++y) {
            for (int x = 0; x < n/2; ++x) {
                TexelSum sum;
                const auto i = 2*y*n + 2*x;
                for (const auto j : {i, i+1, i+n, i+n+1}) sum.add(grid[j]);
                grid[y*(n/2)+x] = sum;
            }
        }
    }
    sample.hasHoles = !tintMask && std::count_if(sample.mips.begin(), sample.mips.begin() + width * width,
        [](auto pixel) { return (pixel >> 24) < 128; }) >= 4;
    return sample;
}

using Pixels = std::unique_ptr<stbi_uc, decltype(&stbi_image_free)>;

struct DecodedImage {
    Pixels pixels{nullptr, stbi_image_free};
    int width{}, height{};
};

DecodedImage decodeTexture(std::span<const unsigned char> bytes) {
    if (bytes.empty()) return {};
    DecodedImage image;
    int channels{};
    const auto size = static_cast<int>(bytes.size());
    auto& [pixels, w, h] = image;
    if (!stbi_info_from_memory(bytes.data(), size, &w, &h, &channels) || w <= 0 || h <= 0 ||
        std::int64_t(w) * h > 4194304) return {};
    pixels.reset(stbi_load_from_memory(bytes.data(), size, &w, &h, &channels, 4));
    return image;
}

std::vector<TextureSample> bakeTexture(const DecodedImage& image, bool tintMask, bool animated,
                                       std::vector<TextureSample>* foliageFrames = nullptr) {
    const auto& [pixels, w, h] = image;
    if (!pixels) return {};
    const int frameHeight = h > w && h % w == 0 ? w : h;
    const int count = animated ? h / frameHeight : 1;
    std::vector<TextureSample> frames;
    frames.reserve(count);
    for (int i = 0; i < count; ++i) {
        const auto* frame = pixels.get() + std::size_t(i) * frameHeight * w * 4;
        frames.push_back(bakeFrame(frame, w, frameHeight, tintMask));
        if (foliageFrames) foliageFrames->push_back(bakeFrame(frame, w, frameHeight, false, true));
    }
    return frames;
}

void applyTesseraVisuals(std::map<std::string, std::array<std::string, 6>>& faces,
                         std::map<std::string, std::string>& paths,
                         std::map<std::string, std::vector<TextureSample>>& samples,
                         TesseraVisuals const& visuals) {
    if (!visuals.faces) return;
    for (auto& [block, blockFaces] : faces) {
        auto const targets = visuals.faces(block);
        for (unsigned face = 0; face < 6; ++face) {
            auto const& target = targets[face];
            if (target.empty() || target == blockFaces[face]) continue;
            if (!paths.contains(target)) {
                auto png = visuals.texture ? visuals.texture(target) : std::vector<unsigned char>{};
                if (png.empty()) continue;
                std::string const key = "tessera/" + target;
                auto frames = bakeTexture(decodeTexture(png), false, false);
                if (frames.empty()) continue;
                samples[key] = std::move(frames);
                paths[target] = key;
            }
            blockFaces[face] = target;
        }
    }
}

// Keep a pack's own leaf colors when it supplies only the cutout texture.
// Fill the gaps with shaded foliage before filtering so every mip stays opaque.
auto denseLeafMips(const TextureSample& frame) {
    constexpr auto width = FaceTextureAtlas::width;
    std::array<unsigned char, width * width * 4> pixels{};
    for (unsigned i = 0; i < width * width; ++i) {
        const auto rgba = frame.mips[i];
        const unsigned coverage = rgba >> 24;
        for (unsigned c = 0; c < 3; ++c) {
            const auto color = (rgba >> (8 * c)) & 255;
            const auto shade = ((frame.mips.back() >> (8 * c)) & 255) / 2;
            pixels[i * 4 + c] = (coverage * color + (255 - coverage) * shade) / 255;
        }
        pixels[i * 4 + 3] = 255;
    }
    return bakeFrame(pixels.data(), width, width, false).mips;
}

std::string imageSuffix(const fs::path& path) {
    auto ext = path.extension().u8string();
    for (auto& c : ext) if (c >= u8'A' && c <= u8'Z') c += u8'a' - u8'A';
    if (ext == u8".png") return ".png";
    if (ext == u8".tga") return ".tga";
    return {};
}

fs::path utf8FilePath(std::string_view s) {
    if (s.empty()) return {};
    const auto* bytes = reinterpret_cast<const char8_t*>(s.data());
    return fs::path(std::u8string_view(bytes, s.size()));
}

std::string textureKey(std::string name) {
    auto path = utf8FilePath(name);
    if (path.empty() || path.has_root_path() || std::ranges::find(path, fs::path("..")) != path.end()) return {};
    if (!imageSuffix(path).empty()) path.replace_extension();
    auto bytes = path.lexically_normal().generic_u8string();
    return {bytes.begin(),bytes.end()};
}

struct Flipbook {
    std::string path;
    std::vector<unsigned> order;
    unsigned ticks{1};
    bool blend{true};
};

std::map<std::string, Flipbook> readFlipbooks(std::span<const fs::path> layers) {
    std::map<std::string, Flipbook> result;
    for (const auto& layer : layers) {
        const auto list = jsonFile(layer / "textures" / "flipbook_textures.json");
        if (!list.is_array()) continue;
        for (const auto& item : list) {
            if (!item.is_object() || !item.contains("atlas_tile") || !item["atlas_tile"].is_string() ||
                !item.contains("flipbook_texture") || !item["flipbook_texture"].is_string()) continue;
            // The block palette currently resolves variant zero of a terrain texture array.
            if (item.value("atlas_tile_variant", Json(0)) != 0) continue;
            Flipbook anim;
            anim.path = textureKey(item["flipbook_texture"].get<std::string>());
            if (anim.path.empty()) continue;
            const auto ticks = item.value("ticks_per_frame", Json(1));
            if (!ticks.is_number_integer() || ticks < 1 || ticks > 32767) continue;
            anim.ticks = ticks.get<unsigned>();
            anim.blend = item.value("blend_frames", Json(false)) == true;
            if (item.contains("frames")) {
                const auto& sequence = item["frames"];
                if (!sequence.is_array() || sequence.empty() || sequence.size() > 65535 ||
                    !std::ranges::all_of(sequence, [](const Json& f) {
                        return f.is_number_unsigned() && f <= 65535;
                    })) continue;
                anim.order = sequence.get<std::vector<unsigned>>();
            }
            result.insert_or_assign(item["atlas_tile"].get<std::string>(), std::move(anim));
        }
    }
    return result;
}

std::string textureName(const Json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_array() && !value.empty()) return textureName(value.front());
    if (value.contains("path")) return textureName(value["path"]);
    return {};
}

std::vector<unsigned> version(std::string_view name) {
    std::vector<unsigned> result;
    if (!name.starts_with("vanilla_")) return result;
    name.remove_prefix(8);
    while (!name.empty()) {
        unsigned part{};
        const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), part);
        if (error != std::errc{}) return {};
        result.push_back(part);
        name.remove_prefix(end - name.data());
        if (name.empty()) break;
        if (name.front() != '.') return {};
        name.remove_prefix(1);
    }
    return result;
}

std::string utf8Path(const fs::path& path) {
    const auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
}

std::string packUuid(std::string value) {
    for (char& c : value) if (c >= 'A' && c <= 'F') c += 'a' - 'A';
    return value;
}
std::vector<fs::path> selectedPacks(const fs::path& world, const fs::path& common, const std::string& kind, bool globalPacks) {
    const auto global = common / "minecraftpe" / "global_resource_packs.json";
    const auto worldList = world / ("world_" + kind + ".json");
    const auto globalSelection = globalPacks ? jsonFile(global) : Json{}, worldSelection = world.empty() ? Json{} : jsonFile(worldList);
    if ((!globalSelection.is_array() || globalSelection.empty()) && (!worldSelection.is_array() || worldSelection.empty()))
        return {};
    // Resolve UUID AND version; embedded packs take precedence over other installed copies.
    std::vector<fs::path> roots{common / ("development_" + kind), common / kind};
    if (!world.empty()) roots.insert(roots.begin(),world / kind);
    if (common.filename() == "com.mojang" && common.parent_path().filename() == "games") {
        auto shared = common.parent_path().parent_path().parent_path() / "Shared" / "games" / "com.mojang";
        roots.push_back(shared / ("development_" + kind));
        roots.push_back(shared / kind);
    }
    using PackId = std::pair<std::string, std::string>;
    std::map<PackId, fs::path> installed;
    for (const auto& base : roots) {
        std::error_code ec;
        for (fs::directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            const auto manifest = jsonFile(it->path() / "manifest.json");
            if (!manifest.contains("header")) continue;
            const auto& header = manifest["header"];
            if (header.contains("uuid") && header["uuid"].is_string() && header.contains("version"))
                installed.try_emplace({packUuid(header["uuid"].get<std::string>()), header["version"].dump()}, it->path());
        }
    }
    std::vector<fs::path> result;
    for (const Json* selection : {&globalSelection, &worldSelection}) {
        if (!selection->is_array()) continue;
        for (auto it = selection->rbegin(); it != selection->rend(); ++it) {
            if (!it->contains("pack_id") || !(*it)["pack_id"].is_string() || !it->contains("version")) continue;
            const auto found = installed.find({packUuid((*it)["pack_id"].get<std::string>()), (*it)["version"].dump()});
            if (found == installed.end()) continue;
            result.push_back(found->second);
            if (it->contains("subpack") && (*it)["subpack"].is_string()) {
                const auto sub = utf8FilePath((*it)["subpack"].get<std::string>());
                if (!sub.empty() && sub == sub.filename() && sub != "." && sub != "..")
                    result.push_back(found->second / "subpacks" / sub);
            }
        }
    }
    return result;
}

} // namespace

std::vector<fs::path> activeWorldResourcePacks(const fs::path& world) {
    return selectedPacks(world,world.parent_path().parent_path(),"resource_packs",true);
}
std::vector<fs::path> activeGlobalResourcePacks(const fs::path& common) {
    return common.empty() ? std::vector<fs::path>{} : selectedPacks({},common,"resource_packs",true);
}
std::vector<fs::path> activeWorldBehaviorPacks(const fs::path& world) {
    return selectedPacks(world,world.parent_path().parent_path(),"behavior_packs",false);
}

std::size_t ColorLut::loadResourcePack(const fs::path& root, std::span<const fs::path> overlays,
                                       std::span<const fs::path> behaviors, bool transparentLeaves,
                                       std::shared_ptr<const TesseraVisuals> const& tesseraVisuals,
                                       ResourcePackLoadStats* stats) {
    if (stats) *stats = {};
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return 0;
    auto data = std::make_shared<Data>();
    data->fallback = data_->fallback;
    for (const auto& [name, value] : data_->blocks)
        if (value.defaults) data->blocks[name].defaults = value.defaults;
    std::map<std::vector<unsigned>, fs::path> versions{{{}, root}};
    if (root.filename() == "vanilla") {
        for (fs::directory_iterator it(root.parent_path(),fs::directory_options::skip_permission_denied,ec),end;
             !ec && it != end; it.increment(ec)) {
            const auto& entry = *it;
            auto parts = version(utf8Path(entry.path().filename()));
            if (!parts.empty() && entry.is_directory(ec)) versions.emplace(std::move(parts), entry.path());
        }
    }
    std::vector<fs::path> layers;
    for (const auto& [_, path] : versions) layers.push_back(path);
    layers.insert(layers.end(), overlays.begin(), overlays.end());
    data->tesseraVisuals = tesseraVisuals;
    std::set<std::string> ctmTextureNames;
    std::map<std::string, std::array<std::string, 6>> faces;
    std::map<std::string, std::string> paths;
    std::map<std::string, std::string> opaquePaths;
    std::map<std::string, std::vector<std::string>> variantPaths;
    const auto flipbooks = readFlipbooks(layers);
    std::set<std::string, std::less<>> animatedPaths;
    for (const auto& [_, anim] : flipbooks) animatedPaths.insert(anim.path);
    std::map<std::string, std::vector<TextureSample>> samples;
    struct ImageSource { fs::path path; std::string entry; std::size_t layer; };
    std::map<std::string, ImageSource> sources;
    for (const auto& climate : detail::biomeClimates) data->biomeColors.push_back(climate.fallback);
    for (const auto& layer : layers) {
        const auto terrain = jsonFile(layer / "textures" / "terrain_texture.json");
        if (terrain.contains("texture_data")) {
            for (const auto& [id, item] : terrain["texture_data"].items()) {
                if (item.contains("textures")) {
                    const auto& variants = item["textures"];
                    auto resolved = textureKey(textureName(variants));
                    if (resolved.empty()) continue;
                    opaquePaths.erase(id);
                    if (id == "grass_side" && variants.is_array() && variants.size() >= 17)
                        paths["horizon:snowed_side"] = textureKey(textureName(variants.back()));
                    if (variants.is_array()) {
                        // Legacy atlases group species. Match the opaque image to this species' texture.
                        for (const auto& variant : variants) {
                            if (textureKey(textureName(variant)) == resolved + "_opaque") {
                                opaquePaths[id] = resolved + "_opaque";
                                break;
                            }
                        }
                        if (variants.size() == 2) opaquePaths[id] = textureKey(textureName(variants[1]));
                    }
                    variantPaths.erase(id);
                    if (variants.is_array() && variants.size()>1) {
                        auto& stages = variantPaths[id];
                        for (std::size_t i=0;i<std::min(variants.size(),data->wheatFaces.size());++i)
                            stages.push_back(textureKey(textureName(variants[i])));
                    }
                    if (id == "waterlily") {
                        const auto& variant = variants.is_array() ? variants.front() : variants;
                        if (variant.is_object() && variant.contains("tint_color") && variant["tint_color"].is_string()) {
                            const auto& hex = variant["tint_color"].get_ref<const std::string&>();
                            if (hex.size() == 7 && hex.front() == '#') {
                                std::uint32_t rgb{};
                                const auto [end,error] = std::from_chars(hex.data()+1,hex.data()+7,rgb,16);
                                if (error == std::errc{} && end == hex.data()+7) data->lilyPadTint = rgb;
                            }
                        }
                    }
                    paths[id] = std::move(resolved);
                    if (id == "chorus_flower" && item["textures"].is_array() && item["textures"].size()>1)
                        paths["horizon:dead_chorus"] = textureKey(textureName(item["textures"][1]));
                }
            }
        }
        const auto blocks = jsonFile(layer / "blocks.json");
        if (blocks.is_object())
            for (const auto& [id, entry] : blocks.items()) {
                if (!entry.contains("textures")) continue;
                const auto& tex = entry["textures"];
                auto face = [&](std::initializer_list<const char*> names) {
                    for (auto key : names)
                        if (tex.contains(key)) return textureName(tex[key]);
                    return textureName(tex);
                };
                faces[id.find(':') == id.npos ? "minecraft:" + id : id] = {
                    face({"west","side","all","north","up"}), face({"east","side","all","north","up"}),
                    face({"down","all","side","up"}), face({"up","all","side","north"}),
                    face({"north","side","all","up"}), face({"south","side","all","north","up"})};
            }
        const auto biomes = jsonFile(layer / "biomes_client.json");
        if (biomes.contains("biomes"))
            for (const auto& [id, item] : biomes["biomes"].items()) {
                if (!item.contains("water_surface_color")) continue;
                const auto value = textureName(item["water_surface_color"]);
                if (value.size() != 7 || value.front() != '#') continue;
                unsigned rgb{};
                if (std::from_chars(value.data() + 1, value.data() + 7, rgb, 16).ec == std::errc{})
                    data->waterColors[id.starts_with("minecraft:") ? id.substr(10) : id] = rgb;
            }
    }
    if (const auto wheat=faces.find("minecraft:wheat"); wheat!=faces.end()) {
        const auto& key=wheat->second[0];
        if (const auto base=paths.find(key); base!=paths.end()) {
            const auto stages=variantPaths.find(key);
            for (unsigned i=0;i<data->wheatFaces.size();++i) {
                paths["horizon:wheat_" + std::to_string(i)] = stages==variantPaths.end() ? base->second :
                    stages->second[std::min<std::size_t>(i,stages->second.size()-1)];
            }
        }
    }
    if (tesseraVisuals) applyTesseraVisuals(faces, paths, samples, *tesseraVisuals);
    if (tesseraVisuals && tesseraVisuals->ctmTextures) {
        for (auto const& name : tesseraVisuals->ctmTextures()) {
            if (name.empty()) continue;
            if (paths.contains(name)) {
                ctmTextureNames.insert(name);
                continue;
            }
            auto png = tesseraVisuals->texture ? tesseraVisuals->texture(name) : std::vector<unsigned char>{};
            if (png.empty()) continue;
            std::string const key = "tessera/" + name;
            auto frames = bakeTexture(decodeTexture(png), false, false);
            if (frames.empty()) continue;
            samples[key] = std::move(frames);
            paths[name]  = key;
            ctmTextureNames.insert(name);
        }
    }
    if (tesseraVisuals && tesseraVisuals->hasCtmQuery() && !ctmTextureNames.empty()) {
        for (auto const& [id, _] : faces) {
            constexpr std::array probePositions{std::array{0, 0, 0}, std::array{1, 2, 3},
                std::array{-31, -64, 17}, std::array{29, 128, -23}, std::array{19, 319, 11}};
            bool has = false;
            for (unsigned face = 0; face < 6 && !has; ++face) {
                for (auto const& [x, y, z] : probePositions) {
                    if (tesseraVisuals->probesCtm(id, face, 0xFF, x, y, z, true) ||
                        tesseraVisuals->probesCtm(id, face, 0x00, x, y, z, false) ||
                        tesseraVisuals->probesCtm(id, face, 0x00, x, y, z, true)) {
                        has = true;
                        break;
                    }
                }
            }
            if (has && data->ctmIdNames.size() < std::numeric_limits<std::uint16_t>::max()) {
                const auto next = static_cast<std::uint16_t>(data->ctmIdNames.size() + 1u);
                data->blocks[id].ctmId = next;
                data->ctmPositionIndependent.push_back(tesseraVisuals->ctmPositionIndependent &&
                                                       tesseraVisuals->ctmPositionIndependent(id));
                data->ctmIdNames.push_back(id);
            }
        }
    }
    if (!data->ctmIdNames.empty()) {
        static std::atomic_uint64_t nextCtmGeneration{1};
        data->ctmCacheGeneration = nextCtmGeneration.fetch_add(1, std::memory_order_relaxed);
    }
    // Declarations and image overrides may come from different pack layers.
    std::set<std::string> foliagePaths;
    std::map<std::string, std::vector<TextureSample>> foliageSamples;
    for (const auto& [id, keys] : faces) {
        if (!isLeafBlock(id)) continue;
        for (const auto& key : keys) {
            if (auto it = paths.find(key); it != paths.end()) foliagePaths.insert(it->second);
            if (auto it = flipbooks.find(key); it != flipbooks.end()) foliagePaths.insert(it->second.path);
        }
    }
    std::set<std::string, std::less<>> referenced;
    for (const auto& [_, path] : paths)
        if (!path.empty()) referenced.insert(path);
    for (const auto& [_, path] : opaquePaths)
        if (!path.empty()) referenced.insert(path);
    referenced.insert(animatedPaths.begin(), animatedPaths.end());
    referenced.emplace("textures/blocks/grass_side_snowed");

    // Index each archive once. The entry spans remain valid until both cube
    // faces and model UV crops have been baked.
    std::map<fs::path, Archive> archives;
    std::map<std::string, std::vector<ImageSource>, std::less<>> candidates;
    std::set<std::string_view> loadedMaps;
    for (const auto& layer : layers | std::views::reverse) {
        if (loadedMaps.size() == 6) break;
        const Archive colormaps(layer / "__brarchive" / "textures" / "colormap.brarchive");
        for (const std::string_view file : {"grass.png", "foliage.png", "dry_foliage.png", "swamp_grass.png",
                                            "swamp_foliage.png", "mangrove_swamp_foliage.png"}) {
            if (loadedMaps.contains(file)) continue;
            const auto loose = read(layer / "textures" / "colormap" / file);
            std::span<const unsigned char> bytes = loose;
            if (bytes.empty()) {
                const auto entry = colormaps.entries.find(file);
                if (entry == colormaps.entries.end()) continue;
                bytes = entry->second;
            }
            int w{}, h{}, channels{};
            if (!stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels)
                || w != 256 || h != 256) continue;
            std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
                stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 3), stbi_image_free);
            if (!pixels) continue;
            loadedMaps.insert(file);
            for (std::size_t i = 0; i < data->biomeColors.size(); ++i) {
                const auto& climate = detail::biomeClimates[i];
                const unsigned x = static_cast<unsigned>(255 * (1 - climate.temperature));
                const unsigned y = static_cast<unsigned>(255 * (1 - climate.temperature * climate.downfall));
                const auto* c = pixels.get() + 3 * (256 * y + x);
                const unsigned rgb = (unsigned(c[0]) << 16) | (unsigned(c[1]) << 8) | c[2];
                for (unsigned channel = 0; channel < 3; ++channel)
                    if (climate.maps[channel] == file)
                        data->biomeColors[i][channel] = channel == 0 && climate.shadedGrass
                            ? ((rgb & 0xfefefeU) + 0x28340aU) >> 1 : rgb;
            }
        }
    }
    for (std::size_t layerIndex = 0; layerIndex < layers.size(); ++layerIndex) {
        const auto& layer = layers[layerIndex];
        const auto archivePath = layer / "__brarchive" / "textures" / "blocks.brarchive";
        const auto loose = layer / "textures" / "blocks";
        const auto addCandidate = [&](std::string key, const fs::path& file, const std::string& entry) {
            if (referenced.contains(key)) candidates[std::move(key)].push_back({file, entry, layerIndex});
        };
        if (fs::is_regular_file(archivePath, ec)) {
            const auto [source, opened] = archives.try_emplace(archivePath, archivePath);
            if (opened && stats) ++stats->blockArchivesRead;
            const auto& archive = source->second;
            for (const auto& [name, _] : archive.entries)
                if (!imageSuffix(utf8FilePath(name)).empty())
                    addCandidate(textureKey("textures/blocks/" + name), archivePath, name);
        }
        for (const auto& key : referenced) {
            if (key.starts_with("textures/blocks/") || samples.contains(key)) continue;
            for (const char* ext : {".png", ".tga"}) {
                const auto file = layer / utf8FilePath(key + ext);
                if (fs::is_regular_file(file, ec)) {
                    addCandidate(key, file, {});
                    break;
                }
            }
        }
        if (fs::is_directory(loose, ec))
            for (fs::recursive_directory_iterator it(loose, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) && !imageSuffix(it->path()).empty())
                    addCandidate(textureKey(utf8Path(it->path().lexically_relative(layer))), it->path(), {});
            }
    }
    const auto imageBytes = [&](const ImageSource& source, Bytes& looseData) -> std::span<const unsigned char> {
        if (source.entry.empty()) {
            looseData = read(source.path);
            return looseData;
        }
        const auto& entries = archives.at(source.path).entries;
        const auto found = entries.find(source.entry);
        return found == entries.end() ? std::span<const unsigned char>{} : found->second;
    };
    // Preserve full pixels only for model crops. With behavior packs loaded a
    // model may refer to any registered key, so keep each used source until baking ends.
    std::set<std::string, std::less<>> cropSources;
    const auto requestCrop = [&](std::string_view key) {
        if (const auto path = paths.find(std::string(key)); path != paths.end()) cropSources.insert(path->second);
    };
    requestCrop("end_rod");
    for (const char* key : {"end_portal", "end_gateway", "conduit", "hopper_top", "hopper_inside",
                            "cauldron_top", "cauldron_bottom", "cauldron_inner", "still_lava",
                            "composter_top", "composter_bottom"})
        requestCrop(key);
    for (unsigned i = 0; i < data->wheatFaces.size(); ++i) requestCrop("horizon:wheat_" + std::to_string(i));
    for (auto block : {"minecraft:chain", "minecraft:iron_chain", "minecraft:lantern", "minecraft:soul_lantern"})
        if (const auto face = faces.find(block); face != faces.end()) requestCrop(face->second[0]);
    std::map<std::string, DecodedImage, std::less<>> originals;
    const auto findSample = [&](const std::string& key) {
        if (const auto sample = samples.find(key); sample != samples.end()) return sample;
        const auto pending = candidates.find(key);
        if (pending == candidates.end()) return samples.end();
        auto locations = std::move(pending->second);
        candidates.erase(pending);
        // Later layers win, and loose files override archive entries in the same layer.
        for (const auto& source : locations | std::views::reverse) {
            if (stats) ++stats->textureCandidatesTried;
            Bytes looseData;
            std::vector<TextureSample> foliage;
            auto image = decodeTexture(imageBytes(source, looseData));
            auto frames = bakeTexture(image, key == "textures/blocks/grass_side", animatedPaths.contains(key),
                                     foliagePaths.contains(key) ? &foliage : nullptr);
            if (frames.empty() || (!frames.front().tintMask && std::ranges::none_of(frames, [](const auto& frame) {
                    return (frame.mips.back() >> 24) || std::ranges::any_of(frame.mips, [](auto rgba) { return rgba >> 24; });
                }))) continue;
            if (!foliage.empty()) foliageSamples.emplace(key, std::move(foliage));
            sources.emplace(key, source);
            if (!behaviors.empty() || cropSources.contains(key)) originals.emplace(key, std::move(image));
            return samples.emplace(key, std::move(frames)).first;
        }
        return samples.end();
    };
    Table table;
    auto atlas = std::make_shared<FaceTextureAtlas>();
    std::map<std::tuple<std::string, std::string, std::optional<std::string>>, std::uint32_t> indices;
    for (const auto& [id, texture] : {std::pair{"pink_petals", "pink_petals"}, {"wildflowers", "wildflowers"},
                                          {"leaf_litter", "leaf_litter"}, {"pale_moss_carpet", "pale_moss_block"},
                                          {"moss_carpet", "moss_block"}}) {
        auto [it, fresh] = faces.try_emplace("minecraft:" + std::string(id));
        if (fresh) it->second.fill(texture);
    }
    const auto snowPath = paths.contains("grass_side_snowed") ? paths.at("grass_side_snowed")
        : paths.contains("horizon:snowed_side") ? paths.at("horizon:snowed_side") : "textures/blocks/grass_side_snowed";
    if (const auto snow = findSample(snowPath);
        snow != samples.end()) {
        atlas->faces.push_back(snow->second.front().mips);
        data->snowyGrassFace = static_cast<std::uint32_t>(atlas->faces.size());
    }
    if (faces.contains("minecraft:grass")) faces.try_emplace("minecraft:grass_block", faces.at("minecraft:grass"));
    if (faces.contains("minecraft:short_grass")) faces.try_emplace("minecraft:tallgrass", faces.at("minecraft:short_grass"));
    if (auto flower=faces.find("minecraft:chorus_flower"); flower!=faces.end() && paths.contains("horizon:dead_chorus"))
        flower->second[1]="horizon:dead_chorus"; // Runtime flower meshing selects a single sprite for all six faces.
    if (faces.contains("minecraft:reeds")) faces.try_emplace("minecraft:sugar_cane",faces.at("minecraft:reeds"));
    const auto loadCubeFaces = [&](const std::string& id, const auto& keys) {
        auto result = lookup(*data, data->find(id), id);
        result.faces = {};
        if (result.surface == SpanFlags::None) return;
        const bool grass = id == "minecraft:grass" || id == "minecraft:grass_block";
        const bool leaves = isLeafBlock(id);
        for (unsigned face = 0; face < keys.size(); ++face) {
            const auto path = paths.find(keys[face]);
            if (path == paths.end()) continue;
            const auto animIt = flipbooks.find(keys[face]);
            const Flipbook* anim = animIt == flipbooks.end() ? nullptr : &animIt->second;
            auto found = findSample(anim ? anim->path : path->second);
            if (anim && found == samples.end()) {
                anim = nullptr;
                found = findSample(path->second);
            }
            const auto opaqueEntry = opaquePaths.find(keys[face]);
            const auto dense = leaves && opaqueEntry != opaquePaths.end() ? findSample(opaqueEntry->second) : samples.end();
            if (found == samples.end()) found = dense;
            if (found == samples.end()) continue;
            const auto leaf = leaves ? foliageSamples.find(found->first) : foliageSamples.end();
            const auto& frames = leaf != foliageSamples.end() ? leaf->second : found->second;
            if (anim && std::ranges::any_of(anim->order, [&](unsigned i) { return i >= frames.size(); })) anim = nullptr;
            const auto& sample = frames[anim && !anim->order.empty() ? anim->order.front() : 0];
            std::optional<std::string> opaquePath;
            const TextureSample* opaqueSample = nullptr;
            if (leaves) {
                opaquePath.emplace();
                if (dense != samples.end() && sources.contains(found->first) &&
                    sources.at(dense->first).layer >= sources.at(found->first).layer) {
                    *opaquePath = dense->first;
                    opaqueSample = &dense->second.front();
                }
            }
            auto [it, inserted] = indices.try_emplace({found->first, anim ? keys[face] : std::string{}, opaquePath});
            if (inserted) {
                const auto count = anim ? (anim->order.empty() ? frames.size() : anim->order.size()) : 1;
                const bool paired = leaves && transparentLeaves;
                if (count * (paired ? 2 : 1) > 65535 - atlas->faces.size()) {
                    if (face == 3) result.topLinear = sample.average;
                    if (face == 0) result.sideLinear = sample.average;
                    indices.erase(it);
                    continue;
                }
                const auto base = static_cast<std::uint32_t>(atlas->faces.size() + 1);
                bool hasHoles = false;
                const auto frameAt = [&](unsigned i) -> const TextureSample& {
                    return frames[anim && !anim->order.empty() ? anim->order[i] : i];
                };
                const auto appendDense = [&](const TextureSample& frame) {
                    if (opaqueSample && std::ranges::all_of(opaqueSample->mips, [](auto p) { return (p >> 24) == 255; }))
                        atlas->faces.push_back(opaqueSample->mips);
                    else
                        atlas->faces.push_back(denseLeafMips(opaqueSample ? *opaqueSample : frame));
                };
                for (unsigned i = 0; i < count; ++i) {
                    const auto& frame = frameAt(i);
                    if (leaves && !transparentLeaves) appendDense(frame);
                    else {
                        atlas->faces.push_back(frame.mips);
                        hasHoles |= frame.hasHoles;
                    }
                }
                if (paired) {
                    atlas->distantLeaves[base] = static_cast<std::uint32_t>(atlas->faces.size() + 1);
                    for (unsigned i = 0; i < count; ++i) appendDense(frameAt(i));
                }
                it->second = base | (hasHoles ? kFaceCutout : 0);
                if (anim && count > 1) {
                    it->second |= kFaceAnimated;
                    atlas->animations[base] = std::uint32_t(count) | (anim->ticks << 16) | (std::uint32_t(anim->blend) << 31);
                }
            }
            auto texture = it->second;
            // Binary alpha in an otherwise solid face is a cutout. TGA alpha
            // used as a biome tint mask has a different meaning.
            if (result.surface != SpanFlags::Opaque) texture &= ~kFaceCutout;
            if (result.surface == SpanFlags::Water) texture |= kFaceTint;
            if (leaves) {
                if (transparentLeaves) texture |= kFaceCutout;
                if (id.find("azalea") == std::string::npos && id != "minecraft:cherry_leaves" && id != "minecraft:pale_oak_leaves") texture |= kFaceTint;
            }
            if (isGrassPlant(id) || isReeds(id) || id == "minecraft:waterlily") texture |= kFaceTint | kFaceCutout;
            if (isGroundCover(id)) texture |= kFaceCutout;
            if (id == "minecraft:leaf_litter") texture |= kFaceTint;
            if (id == "minecraft:ladder" || id == "minecraft:iron_bars" || isTrapdoor(id) || isChain(id) || isSingleFlower(id) || id == "minecraft:kelp" ||
                id == "minecraft:kelp_plant" || id == "minecraft:seagrass" || id == "minecraft:tall_seagrass")
                texture |= kFaceCutout;
            if (id == "minecraft:bamboo" && face != 0 && face != 4) texture |= kFaceCutout;
            if (id == "minecraft:beacon" && face != 2 && face != 3) texture |= kFaceGlass;
            if (grass && (face == 3 || sample.tintMask)) texture |= kFaceTint;
            if (sample.tintMask) texture |= kFaceTintMask;
            if (id.ends_with("glass") || id.ends_with("glass_pane") || id == "minecraft:portal") texture |= kFaceGlass;
            result.faces[face] = texture;
            if (face == 3 && !grass && !leaves) result.topLinear = sample.average;
            if (face == 0 && !leaves) result.sideLinear = sample.average;
        }
        if (std::ranges::any_of(result.faces, [](auto face) { return face != 0; })) table.emplace(id, result);
    };
    for (const auto& [id, keys] : faces)
        if (id.starts_with("minecraft:")) loadCubeFaces(id,keys);
    // Bedrock model UVs can refer to a small rectangle in a large sheet. Crop
    // from the source image before building each 16x16 face and its mip chain.
    std::map<std::pair<std::string,std::array<float,4>>,std::uint32_t> regions;
    const auto imageFor = [&](const std::string& texture) -> detail::ImageView {
        const auto entry=paths.find(texture);
        if (entry==paths.end()) return {};
        const auto& name=entry->second;
        const auto relative=utf8FilePath(name);
        if (relative.has_root_path() || std::ranges::find(relative,fs::path(".."))!=relative.end()) return {};
        findSample(name);
        auto [src, inserted] = originals.try_emplace(name);
        auto& original = src->second;
        const bool fromTerrain = sources.contains(name);
        if (inserted && !fromTerrain) {
            // For model-only loose images also allow transparent sheets and alternate extensions.
            for (auto layer = layers.rbegin(); layer != layers.rend() && !original.pixels; ++layer) {
                for (auto ext : {".png", ".tga"}) {
                    const auto bytes = read(*layer / utf8FilePath(name + ext));
                    if (bytes.empty()) continue;
                    if (stats) ++stats->textureCandidatesTried;
                    original = decodeTexture(bytes);
                    if (original.pixels) break;
                }
            }
        }
        if (original.pixels) {
            const int w = original.width, h = original.height;
            const bool strip = fromTerrain && (animatedPaths.contains(name) || name == "textures/blocks/lantern" ||
                                              name == "textures/blocks/soul_lantern");
            const int cropHeight = strip && h > w && h % w == 0 ? w : h;
            return {{original.pixels.get(), std::size_t(w) * cropHeight * 4}, w, cropHeight};
        }
        const auto fallback=samples.find(name);
        if (fallback==samples.end() || fallback->second.empty()) return {};
        // Sample mip words are RGBA in increasing byte order on supported Windows targets.
        const auto* bytes=reinterpret_cast<const std::uint8_t*>(fallback->second.front().mips.data());
        return {{bytes,16*16*4},16,16};
    };
    const auto resolve = [&](const std::string& texture,const std::array<float,4>& rect) -> std::uint32_t {
        const auto entry=paths.find(texture);
        if (entry==paths.end()) return 0;
        const auto key=std::pair{entry->second,rect};
        if (auto it=regions.find(key); it!=regions.end()) return it->second;
        if (atlas->faces.size()>=65535) return 0;
        const auto image=imageFor(texture);
        if (!image) return 0;
        const int w=image.width,h=image.height;
        if (std::ranges::any_of(rect,[](float n){return !std::isfinite(n) || std::abs(n)>65536;})) return 0;
        const int cw=int(std::clamp(std::ceil(std::abs(rect[2])*w),16.f,256.f));
        const int ch=int(std::clamp(std::ceil(std::abs(rect[3])*h),16.f,256.f));
        Bytes rgba(std::size_t(cw)*ch*4);
        const auto coord=[](float uv,int size) {
            return std::min(int((uv-std::floor(uv))*size),size-1);
        };
        for (int y=0;y<ch;++y) for (int x=0;x<cw;++x) {
            const int sx=coord(rect[0]+(x+.5f)/cw*rect[2],w);
            const int sy=coord(rect[1]+(y+.5f)/ch*rect[3],h);
            auto* dest=rgba.data()+4*(y*cw+x);
            std::copy_n(image.rgba.data()+4*(sy*w+sx),4,dest);
        }
        atlas->faces.push_back(bakeFrame(rgba.data(),cw,ch,false).mips);
        const auto index=static_cast<std::uint32_t>(atlas->faces.size());
        regions.emplace(key,index);
        return index;
    };
    // End rods and lanterns have a small model sheet, not a tiled cube texture.
    const auto modelFace = [&](const char* key,std::array<float,4> pixels) {
        for (auto& p : pixels) p /= 16.0F;
        auto face = resolve(key,pixels);
        return face ? face | kFaceModelUv : 0u;
    };
    const auto compositeOver = [&](const char* topKey, const char* bottomKey) -> std::uint32_t {
        if (atlas->faces.size() >= 65535) return 0;
        const auto top = imageFor(topKey);
        const auto bottom = imageFor(bottomKey);
        if (!top || !bottom) return 0;
        constexpr int size = FaceTextureAtlas::width;
        std::array<unsigned char, size * size * 4> rgba{};
        for (int y = 0; y < size; ++y) {
            const int ty = std::min(top.height - 1, (y * top.height) / size);
            const int by = std::min(bottom.height - 1, (y * bottom.height) / size);
            for (int x = 0; x < size; ++x) {
                const int tx = std::min(top.width - 1, (x * top.width) / size);
                const int bx = std::min(bottom.width - 1, (x * bottom.width) / size);
                const auto* t = top.rgba.data() + 4 * (ty * top.width + tx);
                const auto* b = bottom.rgba.data() + 4 * (by * bottom.width + bx);
                auto* out = rgba.data() + 4 * (y * size + x);
                const unsigned a = t[3];
                for (int c = 0; c < 3; ++c) {
                    out[c] = static_cast<unsigned char>((t[c] * a + b[c] * (255u - a) + 127u) / 255u);
                }
                out[3] = 255;
            }
        }
        atlas->faces.push_back(bakeFrame(rgba.data(), size, size, false).mips);
        return static_cast<std::uint32_t>(atlas->faces.size());
    };
    for (auto const& name : ctmTextureNames) {
        const auto& path = paths.at(name);
        if (const auto face = indices.find({path, std::string{}, std::nullopt}); face != indices.end()) {
            data->ctmFaces[name] = face->second & 0xFFFFu;
        } else if (const auto image = findSample(path); image != samples.end() && atlas->faces.size() < 65535) {
            atlas->faces.push_back(image->second.front().mips);
            data->ctmFaces[name] = static_cast<std::uint32_t>(atlas->faces.size());
        }
    }
    for (unsigned stage = 0; stage < data->wheatFaces.size(); ++stage) {
        const auto index = resolve("horizon:wheat_" + std::to_string(stage),{0,0,1,1});
        if (index) data->wheatFaces[stage] = index | kFaceCutout;
    }
    if (auto rod = table.find("minecraft:end_rod"); rod != table.end()) {
        if (auto face = modelFace("end_rod",{0,0,2,14})) rod->second.faces.fill(face);
    }
    for (const char* id : {"minecraft:chain","minecraft:iron_chain"}) {
        if (auto chain = table.find(id); chain != table.end()) {
            const auto& key = faces.at(id)[0];
            if (const auto face = modelFace(key.c_str(),{0,0,3,16})) chain->second.faces.fill(face | kFaceCutout);
        }
    }
    for (auto id : {"minecraft:lantern","minecraft:soul_lantern"}) {
        if (auto lamp = table.find(id); lamp != table.end()) {
            const auto key = faces.find(id);
            if (key != faces.end()) {
                if (auto face = modelFace(key->second[0].c_str(),{0,1,6,7})) lamp->second.faces.fill(face);
            }
        }
    }
    // Bedrock's end_portal / end_gateway block textures are 16x17 oval/crystal icon sprites with
    // transparent corners; crop their opaque starry core and keep them opaque (never cutout discs).
    for (const auto& [id, key] : {std::pair{"minecraft:end_portal", "end_portal"},
                                  std::pair{"minecraft:end_gateway", "end_gateway"}}) {
        if (auto it = table.find(id); it != table.end()) {
            if (const auto core = resolve(key, {0.25F, 0.25F, 0.50F, 0.50F})) {
                it->second.faces.fill(core);
            } else {
                for (auto& face : it->second.faces) face &= ~kFaceCutout;
            }
        }
    }
    // Hoppers, cauldrons and composters have a transparent opening in their top/bottom rim PNGs.
    // Composite the rim over the interior texture so LOD renders solid opaque basins without cutout holes.
    if (auto it = table.find("minecraft:hopper"); it != table.end()) {
        if (const auto top = compositeOver("hopper_top", "hopper_inside")) it->second.faces[3] = top;
        for (auto& face : it->second.faces) face &= ~kFaceCutout;
    }
    for (const char* id : {"minecraft:cauldron", "minecraft:lava_cauldron"}) {
        if (auto it = table.find(id); it != table.end()) {
            const char* fill = std::string_view(id) == "minecraft:lava_cauldron" ? "still_lava" : "cauldron_inner";
            if (const auto top = compositeOver("cauldron_top", fill)) it->second.faces[3] = top;
            else if (const auto fallbackTop = compositeOver("cauldron_top", "cauldron_inner")) it->second.faces[3] = fallbackTop;
            if (const auto bottom = compositeOver("cauldron_bottom", "cauldron_inner")) it->second.faces[2] = bottom;
            for (auto& face : it->second.faces) face &= ~kFaceCutout;
        }
    }
    if (auto it = table.find("minecraft:composter"); it != table.end()) {
        if (const auto top = compositeOver("composter_top", "composter_bottom")) it->second.faces[3] = top;
        for (auto& face : it->second.faces) face &= ~kFaceCutout;
    }
    if (auto it = table.find("minecraft:conduit"); it != table.end()) {
        if (const auto side = resolve("conduit", {0.0F, 0.5F, 0.25F, 0.5F})) it->second.faces.fill(side);
        for (auto& face : it->second.faces) face &= ~kFaceCutout;
    }
    // Partial-height solid blocks carry transparent padding at the top of their side PNGs,
    // which their sub-block box heights already clip via UV without two-sided cutout rendering.
    for (const char* id : {"minecraft:end_portal_frame", "minecraft:enchanting_table", "minecraft:stonecutter_block"}) {
        if (auto it = table.find(id); it != table.end()) {
            for (auto& face : it->second.faces) face &= ~kFaceCutout;
        }
    }
    const auto resolveModel = [&](std::span<const detail::ModelRegion> faces) {
        const auto checkpoint=atlas->faces.size();
        std::vector<std::uint32_t> textures;
        for (const auto& face : faces) {
            if (auto slice=resolve(face.texture,face.rect)) textures.push_back(slice);
            else {
                // No direct geometry will reference this model's provisional rectangles.
                atlas->faces.resize(checkpoint);
                std::erase_if(regions,[&](const auto& pair){return pair.second>checkpoint;});
                textures.clear();
                break;
            }
        }
        return textures;
    };
    // Compare the actual texels after hashing, including alpha and transparent borders.
    std::map<std::uint64_t,std::vector<std::uint32_t>> bakedSlices;
    const auto storeBaked = [&](const detail::BakedFace& face) -> std::uint32_t {
        std::uint64_t hash=14695981039346656037ULL;
        for (const auto byte : face.rgba) hash=(hash^byte)*1099511628211ULL;
        auto& candidates=bakedSlices[hash];
        for (auto index : candidates) {
            if (!std::memcmp(atlas->faces[index-1].data(),face.rgba.data(),face.rgba.size())) return index;
        }
        if (atlas->faces.size()>=65535) return 0;
        atlas->faces.push_back(bakeFrame(face.rgba.data(),16,16,false).mips);
        const auto index=static_cast<std::uint32_t>(atlas->faces.size());
        candidates.push_back(index);
        return index;
    };
    Emissions emissions;
    for (auto& [id,block] : detail::bakePackBlocks(layers,behaviors,imageFor,storeBaked,resolveModel,emissions)) {
        table[id]=block.style;
        if (block.geometry) data->blocks[id].model = std::move(block.geometry);
    }
    // RP-only blocks still use their block textures if no usable behavior geometry was supplied.
    for (const auto& [id, keys] : faces)
        if (!id.starts_with("minecraft:") && !table.contains(id)) loadCubeFaces(id,keys);
    for (const auto& [id, level] : emissions) data->blocks[id].emission = level;
    const auto count = table.size();
    data->setOverrides(table);
    if (!atlas->faces.empty()) data->atlas = std::move(atlas);
    data_ = std::move(data);
    return count;
}

std::size_t ColorLut::loadResourcePack(const fs::path& root, std::span<const fs::path> overlays,
                                       std::span<const fs::path> behaviors, bool transparentLeaves) {
    return loadResourcePack(root, overlays, behaviors, transparentLeaves, {});
}
} // namespace horizon::lod
