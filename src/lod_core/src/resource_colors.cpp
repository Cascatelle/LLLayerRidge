#include "horizon/lod_core/color_lut.hpp"
#include <nlohmann/json.hpp>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 4096
#include <stb/stb_image.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <optional>
#include <span>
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

std::optional<Color> average(std::span<const unsigned char> bytes) {
    if (bytes.empty()) return {};
    int w{}, h{}, channels{};
    const auto size = static_cast<int>(bytes.size());
    if (!stbi_info_from_memory(bytes.data(), size, &w, &h, &channels) || w <= 0 || h <= 0 ||
        static_cast<long long>(w) * h > 4194304)
        return {};
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(bytes.data(), size, &w, &h, &channels, 4), stbi_image_free);
    if (!pixels) return {};
    static const auto linear = [] {
        std::array<double, 256> lut{};
        for (std::size_t i = 0; i < lut.size(); ++i) {
            const double v = i / 255.0;
            lut[i] = v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
        }
        return lut;
    }();
    double alpha{}, sum[3]{};
    for (int i = 0; i < w * h; ++i) {
        const auto* pixel = pixels.get() + 4 * i;
        alpha += pixel[3];
        for (int c = 0; c < 3; ++c)
            sum[c] += linear[pixel[c]] * pixel[3];
    }
    if (!alpha) return {};
    return Color{float(sum[0] / alpha), float(sum[1] / alpha), float(sum[2] / alpha)};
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
} // namespace

std::size_t ColorLut::loadResourcePack(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return 0;
    std::map<std::vector<unsigned>, fs::path> layers{{{}, root}};
    if (root.filename() == "vanilla") {
        for (const auto& entry : fs::directory_iterator(root.parent_path(), ec)) {
            auto parts = version(entry.path().filename().string());
            if (!parts.empty() && entry.is_directory(ec)) layers.emplace(std::move(parts), entry.path());
        }
    }
    std::map<std::string, std::pair<std::string, std::string>> faces;
    std::map<std::string, std::string> paths;
    std::map<std::string, Color> samples;
    waterColors_.clear();
    for (const auto& [_, layer] : layers) {
        const auto terrain = jsonFile(layer / "textures" / "terrain_texture.json");
        if (terrain.contains("texture_data")) {
            for (const auto& [id, item] : terrain["texture_data"].items()) {
                if (item.contains("textures")) paths[id] = textureName(item["textures"]);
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
                auto top = face({"up", "all", "side", "north"}), side = face({"side", "north", "all", "up"});
                faces[id.find(':') == id.npos ? "minecraft:" + id : id] = {top, side};
            }
        const auto biomes = jsonFile(layer / "biomes_client.json");
        if (biomes.contains("biomes"))
            for (const auto& [id, item] : biomes["biomes"].items()) {
                if (!item.contains("water_surface_color")) continue;
                const auto value = textureName(item["water_surface_color"]);
                if (value.size() != 7 || value.front() != '#') continue;
                unsigned rgb{};
                if (std::from_chars(value.data() + 1, value.data() + 7, rgb, 16).ec == std::errc{})
                    waterColors_[id.starts_with("minecraft:") ? id.substr(10) : id] = rgb;
            }
        const auto accept = [&](const std::string& filename, std::span<const unsigned char> data) {
            const fs::path path(filename);
            if (path.extension() != ".png" && path.extension() != ".tga") return;
            if (auto color = average(data)) samples["textures/blocks/" + path.stem().string()] = *color;
        };
        Archive archive(layer / "__brarchive" / "textures" / "blocks.brarchive");
        for (const auto& [name, data] : archive.entries)
            accept(name, data);
        const auto loose = layer / "textures" / "blocks";
        if (fs::is_directory(loose, ec))
            for (const auto& file : fs::directory_iterator(loose, ec)) {
                if (file.is_regular_file(ec)) accept(file.path().filename().string(), read(file.path()));
            }
    }
    Table table;
    for (const auto& [id, pair] : faces) {
        auto result = lookup(id);
        if (result.surface == SpanFlags::None || result.surface == SpanFlags::Water) continue;
        const auto sample = [&](const std::string& key, Color& dest) {
            const auto path = paths.find(key);
            if (path == paths.end()) return false;
            const auto found = samples.find(path->second);
            if (found == samples.end()) return false;
            dest = found->second;
            return true;
        };
        // Uncolored grass tops and leaf masks need their vegetation albedo.
        if (id.ends_with("_leaves") || id.ends_with("_leaves_flowered")) continue;
        bool found = id != "minecraft:grass" && id != "minecraft:grass_block" && sample(pair.first, result.topLinear);
        found |= sample(pair.second, result.sideLinear);
        if (found) table.emplace(id, result);
    }
    const auto count = table.size();
    replaceOverrides(std::move(table));
    return count;
}
} // namespace horizon::lod
