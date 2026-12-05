#include "block_models.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <numbers>
#include <set>
#include <stdexcept>

namespace horizon::lod::detail {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using Vec = std::array<float, 3>;
constexpr std::array<const char*, 6> directions{"west", "east", "down", "up", "north", "south"};
constexpr unsigned faceCorners[6][4] = {{2, 6, 4, 0}, {7, 3, 1, 5}, {4, 5, 1, 0},
                                        {2, 3, 7, 6}, {3, 2, 0, 1}, {6, 7, 5, 4}};
constexpr Vec normals[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};

template <std::size_t N> std::array<float, N> tuple(const Json& j) {
    if (!j.is_array() || j.size() != N)
        throw std::invalid_argument("model vector");
    auto result = j.get<std::array<float, N>>();
    for (float value : result)
        if (!std::isfinite(value) || std::abs(value) > 65536)
            throw std::invalid_argument("model range");
    return result;
}
Vec vec(const Json& j, const char* key, Vec fallback = {}) {
    return j.contains(key) ? tuple<3>(j.at(key)) : fallback;
}

struct Transform {
    Vec pivot{}, angles{};
    Vec apply(Vec v) const {
        for (unsigned i = 0; i < 3; ++i)
            v[i] -= pivot[i];
        for (unsigned i = 0; i < 3; ++i) {
            if (!angles[i])
                continue;
            const auto angle = angles[i] * std::numbers::pi_v<float> / 180.f;
            const float c = std::cos(angle), s = std::sin(angle);
            const auto a = (i + 1) % 3, b = (i + 2) % 3;
            const auto x = v[a], y = v[b];
            v[a] = c * x - s * y;
            v[b] = s * x + c * y;
        }
        for (unsigned i = 0; i < 3; ++i)
            v[i] += pivot[i];
        return v;
    }
};

struct BlockTransform {
    Vec scale, scalePivot, translation;
    Transform rotation;

    explicit BlockTransform(const Json& component)
        : scale(vec(component, "scale", {1, 1, 1})), scalePivot(vec(component, "scale_pivot")),
          translation(vec(component, "translation")),
          rotation{vec(component, "rotation_pivot"), vec(component, "rotation")} {
        for (unsigned i = 0; i < 3; ++i) {
            if (scale[i] <= 0)
                throw std::invalid_argument("invalid block scale");
            scalePivot[i] *= 16;
            rotation.pivot[i] *= 16;
            translation[i] *= 16;
        }
        scalePivot[1] += 8;
        rotation.pivot[1] += 8;
    }
    Vec point(Vec p) const {
        for (unsigned i = 0; i < 3; ++i)
            p[i] = scalePivot[i] + (p[i] - scalePivot[i]) * scale[i];
        p = rotation.apply(p);
        for (unsigned i = 0; i < 3; ++i)
            p[i] += translation[i];
        return p;
    }
    Vec normal(Vec n) const {
        for (unsigned i = 0; i < 3; ++i)
            n[i] /= scale[i];
        n = Transform{{}, rotation.angles}.apply(n);
        const auto length = std::hypot(n[0], n[1], n[2]);
        for (auto& value : n)
            value /= length;
        return n;
    }
};

void jsonFiles(const fs::path& dir, const auto& consume) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json" || !it->is_regular_file(ec) || it->file_size(ec) > 8 * 1024 * 1024)
            continue;
        std::ifstream in(it->path());
        if (in)
            consume(Json::parse(in, nullptr, false, true));
    }
}

struct FaceMaterial {
    std::string texture;
    std::uint32_t flags{};
    bool doubleSided{};
};
FaceMaterial materialFor(const Json& instances, const std::string& slot) {
    const auto* value = &instances.at(instances.contains(slot) ? slot : "*");
    std::set<std::string> aliases;
    while (value->is_string()) {
        auto next = value->get<std::string>();
        if (!aliases.insert(next).second)
            throw std::invalid_argument("material alias cycle");
        value = &instances.at(next);
    }
    const auto method = value->value("render_method", std::string("opaque"));
    return {value->at("texture").get<std::string>(),
            method == "blend"                                               ? kFaceGlass
            : method == "alpha_test" || method == "alpha_test_single_sided" ? kFaceCutout
                                                                            : 0u,
            method == "alpha_test" || method == "double_sided" || method == "blend"};
}

std::array<float, 4> boxUv(unsigned side, float u, float v, Vec size) {
    const float x = size[0], y = size[1], z = size[2];
    switch (side) {
    case 0:
        return {u, v + z, z, y};
    case 1:
        return {u + z + x, v + z, z, y};
    case 2:
        return {u + z + x, v + z, x, -z};
    case 3:
        return {u + z, v, x, z};
    case 4:
        return {u + z, v + z, x, y};
    default:
        return {u + 2 * z + x, v + z, x, y};
    }
}

struct GeometryBaker {
    const Json& instances;
    const ModelTexture& resolve;
    float width, height;
    BlockTransform block;
    BlockModel faces;

    void cube(const Json& cube, const Json& bone, std::span<const Transform> parents) {
        auto origin = vec(cube, "origin"), size = tuple<3>(cube.at("size"));
        for (float length : size)
            if (length < 0)
                throw std::invalid_argument("negative cube size");
        const auto inflate = cube.value("inflate", bone.value("inflate", 0.f));
        Vec center{};
        for (unsigned i = 0; i < 3; ++i)
            center[i] = origin[i] + 0.5f * size[i];
        const Transform local{vec(cube, "pivot", center), vec(cube, "rotation")};
        const auto transform = [&](Vec p) {
            p = local.apply(p);
            for (const auto& parent : parents)
                p = parent.apply(p);
            return p;
        };
        std::array<std::array<std::int16_t, 3>, 8> points{};
        for (unsigned n = 0; n < 8; ++n) {
            Vec v{};
            for (unsigned i = 0; i < 3; ++i)
                v[i] = origin[i] + ((n & (1u << i)) ? size[i] + inflate : -inflate);
            v = block.point(transform(v));
            v[0] += 8;
            v[2] += 8;
            for (unsigned i = 0; i < 3; ++i) {
                if (!std::isfinite(v[i]) || std::abs(v[i]) > 256)
                    throw std::invalid_argument("cube outside supported volume");
                points[n][i] = static_cast<std::int16_t>(std::lround(v[i]));
            }
        }
        const auto& uv = cube.at("uv");
        const bool mirror = cube.value("mirror", bone.value("mirror", false));
        for (unsigned d = 0; d < 6; ++d) {
            const unsigned axis = d / 2;
            if (size[(axis + 1) % 3] <= 0 || size[(axis + 2) % 3] <= 0)
                continue;
            std::array<float, 4> rect{};
            std::string slot = directions[d];
            unsigned turns = 0;
            if (uv.is_object()) {
                if (!uv.contains(slot))
                    continue;
                const auto& face = uv.at(slot);
                auto pos = tuple<2>(face.at("uv"));
                std::array<float, 2> extent{d < 2 ? size[2] : size[0], axis == 1 ? size[2] : size[1]};
                if (face.contains("uv_size"))
                    extent = tuple<2>(face.at("uv_size"));
                rect = {pos[0], pos[1], extent[0], extent[1]};
                slot = face.value("material_instance", slot);
                const int rotation = face.value("uv_rotation", 0);
                if (rotation % 90)
                    throw std::invalid_argument("invalid face rotation");
                turns = static_cast<unsigned>((rotation / 90) % 4 + 4) % 4;
            } else {
                const auto p = tuple<2>(uv);
                rect = boxUv(mirror && d < 2 ? d ^ 1u : d, p[0], p[1], size);
                if (mirror) {
                    rect[0] += rect[2];
                    rect[2] = -rect[2];
                }
            }
            rect[0] /= width;
            rect[2] /= width;
            rect[1] /= height;
            rect[3] /= height;
            const auto material = materialFor(instances, slot);
            const auto texture = resolve(material.texture, rect);
            if (!texture)
                throw std::invalid_argument("unresolved model texture");
            BlockModelFace face{};
            face.texture = texture | material.flags | kFaceModelUv;
            face.doubleSided = material.doubleSided;
            const auto base = transform({}), tip = transform(normals[d]);
            auto normal = block.normal({tip[0] - base[0], tip[1] - base[1], tip[2] - base[2]});
            for (unsigned i = 0; i < 3; ++i)
                face.normal[i] = static_cast<std::int8_t>(std::lround(std::clamp(normal[i], -1.f, 1.f) * 127));
            for (unsigned i = 0; i < 4; ++i)
                face.corners[i] = points[faceCorners[d][(i + turns) % 4]];
            if (faces.size() >= 4096)
                throw std::invalid_argument("block model too large");
            faces.push_back(face);
        }
    }
};

bool changesVisual(const Json& components) {
    for (auto key : {"minecraft:geometry", "minecraft:material_instances", "minecraft:transformation"})
        if (components.contains(key))
            return true;
    return false;
}
} // namespace

std::map<std::string, PackBlock> bakePackBlocks(std::span<const fs::path> resources,
                                                std::span<const fs::path> behaviors, const ModelTexture& resolve,
                                                ColorLut::Emissions& emissions) {
    std::map<std::string, Json> blocks, geometry;
    for (const auto& bp : behaviors)
        jsonFiles(bp / "blocks", [&](const Json& j) {
            if (!j.contains("minecraft:block"))
                return;
            const auto& b = j["minecraft:block"];
            if (b.contains("description") && b["description"].contains("identifier") &&
                b["description"]["identifier"].is_string())
                blocks[b["description"]["identifier"].get<std::string>()] = b;
        });
    if (blocks.empty())
        return {};
    std::set<std::string> requestedGeometry;
    for (const auto& [id, block] : blocks) {
        const auto components = block.find("components");
        if (components == block.end() || !components->is_object())
            continue;
        // A rotated display still emits even when its geometry permutations cannot be baked.
        // A state-dependent lamp needs its actual state before it can be marked emissive.
        const auto emitted = components->find("minecraft:light_emission");
        if (emitted != components->end() && emitted->is_number_integer() &&
            (!block.contains("permutations") || std::ranges::none_of(block["permutations"], [](const auto& p) {
                return p.contains("components") && p["components"].contains("minecraft:light_emission");
            }))) {
            const auto level = emitted->get<std::int64_t>();
            if (level >= 0 && level <= 15) emissions.emplace(id, static_cast<std::uint8_t>(level));
        }
        if (!components->contains("minecraft:geometry"))
            continue;
        const auto& geometryRef = components->at("minecraft:geometry");
        const Json* identifier =
            geometryRef.is_string()
                ? &geometryRef
                : (geometryRef.contains("identifier") ? &geometryRef.at("identifier") : nullptr);
        if (identifier && identifier->is_string() && *identifier != "minecraft:geometry.full_block")
            requestedGeometry.insert(identifier->get<std::string>());
    }
    if (!requestedGeometry.empty())
        for (const auto& rp : resources)
            jsonFiles(rp / "models", [&](const Json& j) {
                if (!j.contains("minecraft:geometry") || !j["minecraft:geometry"].is_array())
                    return;
                for (const auto& g : j["minecraft:geometry"])
                    if (g.contains("description") && g["description"].contains("identifier") &&
                        g["description"]["identifier"].is_string()) {
                        const auto& identifier = g["description"]["identifier"].get_ref<const std::string&>();
                        if (requestedGeometry.contains(identifier))
                            geometry[identifier] = g;
                    }
            });
    std::map<std::string, PackBlock> result;
    for (const auto& [id, block] : blocks) {
        try {
            const auto& c = block.at("components");
            const auto& instances = c.at("minecraft:material_instances");
            const auto transform = BlockTransform(c.value("minecraft:transformation", Json::object()));
            if (block.contains("permutations") && std::ranges::any_of(block.at("permutations"), [](const auto& p) {
                    return p.contains("components") && changesVisual(p.at("components"));
                }))
                continue;
            const auto& ref = c.at("minecraft:geometry");
            auto name = ref.is_string() ? ref.get<std::string>() : ref.at("identifier").get<std::string>();
            PackBlock entry{};
            entry.style.topLinear = entry.style.sideLinear = {0.5f, 0.5f, 0.5f};
            if (name == "minecraft:geometry.full_block" && c.contains("minecraft:transformation")) {
                GeometryBaker baker{instances, resolve, 16.f, 16.f, transform, {}};
                Json faceUvs = Json::object();
                for (const auto* dir : directions)
                    faceUvs[dir] = {{"uv", {0, 0}}, {"uv_size", {16, 16}}};
                const Json cube = {{"origin", {-8, 0, -8}}, {"size", {16, 16, 16}}, {"uv", faceUvs}};
                baker.cube(cube, Json::object(), {});
                entry.geometry = std::make_shared<BlockModel>(std::move(baker.faces));
            } else if (name == "minecraft:geometry.full_block") {
                for (unsigned d = 0; d < 6; ++d) {
                    auto material = materialFor(instances, directions[d]);
                    const auto tex = resolve(material.texture, {0, 0, 1, 1});
                    if (!tex)
                        throw std::invalid_argument("missing full block texture");
                    entry.style.faces[d] = tex | material.flags;
                    if (material.flags & kFaceGlass)
                        entry.style.surface = SpanFlags::Translucent;
                }
            } else {
                const auto it = geometry.find(name);
                if (it == geometry.end())
                    continue;
                const auto& g = it->second;
                const auto& desc = g.at("description");
                GeometryBaker baker{
                    instances, resolve, desc.value("texture_width", 16.f), desc.value("texture_height", 16.f),
                    transform, {}};
                if (!(baker.width > 0 && baker.height > 0))
                    continue;
                std::map<std::string, const Json*> bones;
                for (const auto& bone : g.at("bones"))
                    bones.emplace(bone.at("name").get<std::string>(), &bone);
                const auto visibility =
                    ref.is_object() ? ref.value("bone_visibility", Json::object()) : Json::object();
                for (const auto& [boneName, bone] : bones) {
                    if (bone->contains("poly_mesh") || bone->contains("texture_meshes"))
                        throw std::invalid_argument("mesh type");
                    if (!bone->contains("cubes"))
                        continue;
                    std::vector<Transform> parents;
                    std::set<std::string> visited;
                    std::string current = boneName;
                    bool visible = true;
                    for (;;) {
                        if (!visited.insert(current).second || visited.size() > 64)
                            throw std::invalid_argument("bone hierarchy");
                        if (visibility.contains(current)) {
                            const auto& predicate = visibility.at(current);
                            if (predicate.is_boolean()) visible &= predicate.get<bool>();
                            else if (predicate.is_number()) visible &= predicate.get<double>() != 0.0;
                            else if (predicate.is_string()) {
                                const auto& expr = predicate.get_ref<const std::string&>();
                                if (expr == "false" || expr == "0" || expr == "0.0") visible = false;
                            }
                        }
                        const auto& ancestor = *bones.at(current);
                        parents.push_back({vec(ancestor, "pivot"), vec(ancestor, "rotation")});
                        if (!ancestor.contains("parent"))
                            break;
                        current = ancestor.at("parent").get<std::string>();
                    }
                    if (visible)
                        for (const auto& cube : bone->at("cubes"))
                            baker.cube(cube, *bone, parents);
                }
                if (baker.faces.empty())
                    continue;
                entry.geometry = std::make_shared<BlockModel>(std::move(baker.faces));
            }
            if (entry.geometry && !entry.geometry->empty() &&
                std::ranges::all_of(*entry.geometry,[](const auto& face){return (face.texture & kFaceGlass) != 0;}))
                entry.style.surface = SpanFlags::Translucent;
            result.emplace(id, std::move(entry));
        } catch (const Json::exception&) {
        } catch (const std::logic_error&) {
        }
    }
    return result;
}
} // namespace horizon::lod::detail
