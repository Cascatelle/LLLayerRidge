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

void jsonFiles(const fs::path& dir, const auto& consume, bool blockGeometry = false) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (blockGeometry && it.depth() == 0 && it->path().filename() == "entity" && it->is_directory(ec)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() != ".json" || !it->is_regular_file(ec) || it->file_size(ec) > 8 * 1024 * 1024)
            continue;
        std::ifstream in(it->path());
        if (!in) continue;
        if (!blockGeometry) {
            consume(Json::parse(in, nullptr, false, true));
            continue;
        }
        // Older packs put custom block models directly under models/ or in
        // a custom directory. Reject unrelated JSON before constructing its DOM.
        const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>{});
        if (json.find("minecraft:geometry") != json.npos || json.find("\\u") != json.npos)
            consume(Json::parse(json, nullptr, false, true));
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
    const ModelSource& source;
    float width, height;
    BlockTransform block;
    std::vector<BakePolygon> polygons;
    std::vector<ModelRegion> regions;
    bool direct;

    void add(BakePolygon polygon, const FaceMaterial& material, std::array<float, 4> rect = {}) {
        polygon.image = source(material.texture);
        if (!polygon.image)
            throw std::invalid_argument("unresolved model texture");
        polygon.mode = material.flags & kFaceGlass    ? BakeMode::Blend
                       : material.flags & kFaceCutout ? BakeMode::Cutout
                                                      : BakeMode::Opaque;
        polygon.doubleSided = material.doubleSided;
        for (unsigned i = 0; i < polygon.count; ++i) {
            for (auto uv : polygon.vertices[i].uv)
                if (!std::isfinite(uv))
                    throw std::invalid_argument("non-finite model UV");
            for (auto v : polygon.vertices[i].position) {
                if (!std::isfinite(v))
                    throw std::invalid_argument("non-finite vertex");
                if (std::abs(v) > 256)
                    direct = false;
            }
        }
        polygons.push_back(polygon);
        direct &= polygons.size() <= 48;
        if (direct)
            regions.push_back({material.texture, rect, material.flags});
    }
    Vec point(Vec p, std::span<const Transform> parents) const {
        for (const auto& t : parents)
            p = t.apply(p);
        p = block.point(p);
        p[0] += 8;
        p[2] += 8;
        return p;
    }
    void cross() {
        auto mat = materialFor(instances, "*");
        mat.flags = kFaceCutout;
        mat.doubleSided = true;
        for (int sign : {-1, 1}) {
            BakePolygon p{};
            for (unsigned i = 0; i < 4; ++i) {
                const float x = (i == 1 || i == 2) ? 8.f : -8.f;
                p.vertices[i] = {point({x, i < 2 ? 16.f : 0.f, x * sign}, {}),
                                 {x > 0 ? 1.f : 0.f, i < 2 ? 0.f : 1.f}};
            }
            p.normal = block.normal({1, 0, -float(sign)});
            add(p, mat);
        }
    }
    void polyMesh(const Json& mesh, std::span<const Transform> parents) {
        direct = false;
        const auto material = materialFor(instances, "*");
        const auto& positions = mesh.at("positions");
        const auto& texcoords = mesh.at("uvs");
        const auto& indices = mesh.at("polys");
        const bool normalized = mesh.value("normalized_uvs", false);
        const auto emit = [&](unsigned count, const auto& index) {
            if (count != 3 && count != 4)
                throw std::invalid_argument("polygon size");
            BakePolygon p{};
            p.count = count;
            Vec authored{};
            for (unsigned i = 0; i < count; ++i) {
                const auto [pos, nrm, tex] = index(i);
                auto uv = tuple<2>(texcoords.at(tex));
                if (!normalized) {
                    uv[0] /= width;
                    uv[1] /= height;
                }
                p.vertices[i] = {point(tuple<3>(positions.at(pos)), parents), {uv[0], 1.f - uv[1]}};
                if (mesh.contains("normals") && !mesh.at("normals").empty()) {
                    auto n = tuple<3>(mesh.at("normals").at(nrm));
                    for (const auto& t : parents)
                        n = Transform{{}, t.angles}.apply(n);
                    if (std::hypot(n[0], n[1], n[2]) > 0) {
                        n = block.normal(n);
                        for (unsigned k = 0; k < 3; ++k)
                            authored[k] += n[k];
                    }
                }
            }
            // Use geometric normals for culling. Authored normals disambiguate winding.
            // Triangulate separately so a folded quad has two accurate facing tests.
            for (unsigned i = 1; i + 1 < count; ++i) {
                auto tri = p;
                tri.count = 3;
                tri.vertices[1] = p.vertices[i];
                tri.vertices[2] = p.vertices[i + 1];
                Vec a{}, b{};
                for (unsigned k = 0; k < 3; ++k) {
                    a[k] = tri.vertices[1].position[k] - tri.vertices[0].position[k];
                    b[k] = tri.vertices[2].position[k] - tri.vertices[0].position[k];
                }
                tri.normal = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                if (tri.normal[0] * authored[0] + tri.normal[1] * authored[1] + tri.normal[2] * authored[2] < 0)
                    for (auto& n : tri.normal)
                        n = -n;
                add(tri, material);
            }
        };
        if (indices.is_array()) {
            for (const auto& poly : indices)
                emit(static_cast<unsigned>(poly.size()),
                     [&](unsigned i) { return poly.at(i).get<std::array<unsigned, 3>>(); });
        } else {
            const unsigned stride = indices == "tri_list" ? 3 : indices == "quad_list" ? 4 : 0;
            if (!stride || positions.size() % stride)
                throw std::invalid_argument("polygon list");
            for (unsigned base = 0; base < positions.size(); base += stride)
                emit(stride, [base](unsigned i) { return std::array{base + i, base + i, base + i}; });
        }
    }
    PackBlock finish(const StoreBaked& store, const ResolveModel& resolve) const {
        PackBlock entry{};
        auto baked = bakeSixFaces(polygons);
        auto& style = entry.style;
        style.bakedFaces = 0;
        style.bakedOpaqueBoundary = true;
        style.topLinear = baked.topLinear;
        style.sideLinear = baked.sideLinear;
        const bool glass = std::ranges::all_of(polygons, [](const auto& p) { return p.mode == BakeMode::Blend; });
        for (unsigned d = 0; d < 6; ++d) {
            const auto& f = baked.faces[d];
            style.bakedOpaqueBoundary &= f.sealsBoundary && !f.cutout && !f.hasHoles && !glass;
            if (f.empty)
                continue;
            style.bakedFaces |= static_cast<std::int8_t>(1u << d);
            auto tex = store(f);
            if (glass || f.translucent) {
                style.surface = SpanFlags::Translucent;
                tex |= kFaceGlass;
            }
            if (f.cutout || f.hasHoles)
                tex |= kFaceCutout;
            style.faces[d] = tex;
        }
        if (direct) {
            const auto textures = resolve(regions);
            if (textures.size() != regions.size())
                return entry;
            auto faces = std::make_shared<BlockModel>();
            for (std::size_t i = 0; i < polygons.size(); ++i) {
                const auto& p = polygons[i];
                const auto& r = regions[i];
                BlockModelFace face{};
                face.texture = textures[i] | r.flags | kFaceModelUv;
                face.doubleSided = p.doubleSided;
                for (unsigned k = 0; k < 3; ++k) {
                    face.normal[k] =
                        static_cast<std::int8_t>(std::lround(std::clamp(p.normal[k], -1.f, 1.f) * 127));
                    for (unsigned j = 0; j < 4; ++j)
                        face.corners[j][k] = static_cast<std::int16_t>(std::lround(p.vertices[j].position[k]));
                }
                faces->push_back(face);
            }
            entry.geometry = std::move(faces);
        }
        return entry;
    }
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
        std::array<Vec, 8> points{};
        for (unsigned n = 0; n < 8; ++n) {
            Vec v{};
            for (unsigned i = 0; i < 3; ++i)
                v[i] = origin[i] + ((n & (1u << i)) ? size[i] + inflate : -inflate);
            points[n] = point(local.apply(v), parents);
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
            BakePolygon polygon{};
            auto normal = Transform{{}, local.angles}.apply(normals[d]);
            for (const auto& parent : parents)
                normal = Transform{{}, parent.angles}.apply(normal);
            polygon.normal = block.normal(normal);
            for (unsigned i = 0; i < 4; ++i) {
                polygon.vertices[i] = {
                    points[faceCorners[d][(i + turns) % 4]],
                    {rect[0] + ((i == 1 || i == 2) ? rect[2] : 0), rect[1] + (i >= 2 ? rect[3] : 0)}};
            }
            add(polygon, material, rect);
        }
    }
};

bool changesVisual(const Json& components) {
    for (auto key : {"minecraft:unit_cube", "minecraft:geometry", "minecraft:material_instances", "minecraft:transformation"})
        if (components.contains(key))
            return true;
    return false;
}
} // namespace

std::map<std::string, PackBlock> bakePackBlocks(std::span<const fs::path> resources,
                                                std::span<const fs::path> behaviors, const ModelSource& source,
                                                const StoreBaked& store, const ResolveModel& resolve,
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
        // The default shape can be baked even when its rotations vary.
        // A state-dependent lamp needs its actual state before it can be marked emissive.
        const auto emitted = components->find("minecraft:light_emission");
        const bool dynamicLight = block.contains("permutations") &&
            std::ranges::any_of(block["permutations"], [](const auto& p) {
                return p.contains("components") && p["components"].contains("minecraft:light_emission");
            });
        if (dynamicLight) emissions.emplace(id, 0);
        else if (emitted != components->end() && emitted->is_number_integer()) {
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
            }, true);
    std::map<std::string, PackBlock> result;
    for (const auto& [id, block] : blocks) {
        try {
            const auto& c = block.at("components");
            const auto& instances = c.at("minecraft:material_instances");
            const auto transform = BlockTransform(c.value("minecraft:transformation", Json::object()));
            const bool permuted =
                block.contains("permutations") && std::ranges::any_of(block.at("permutations"), [](const auto& p) {
                    return p.contains("components") && changesVisual(p.at("components"));
                });
            const auto ref = c.value("minecraft:geometry", Json("minecraft:geometry.full_block"));
            const auto name = ref.is_string() ? ref.get<std::string>() : ref.at("identifier").get<std::string>();
            GeometryBaker baker{instances, source, 16.f, 16.f, transform, {}, {}, !permuted};
            if (name == "minecraft:geometry.cross") {
                baker.direct = false;
                baker.cross();
            } else if (name == "minecraft:geometry.full_block" || name == "minecraft:unit_cube") {
                baker.direct &= c.contains("minecraft:transformation");
                Json faceUvs = Json::object();
                for (const auto* dir : directions)
                    faceUvs[dir] = {{"uv", {0, 0}}, {"uv_size", {16, 16}}};
                const Json cube = {{"origin", {-8, 0, -8}}, {"size", {16, 16, 16}}, {"uv", faceUvs}};
                baker.cube(cube, Json::object(), {});
            } else {
                const auto it = geometry.find(name);
                if (it == geometry.end())
                    continue;
                const auto& g = it->second;
                const auto& desc = g.at("description");
                baker.width = desc.value("texture_width", 16.f);
                baker.height = desc.value("texture_height", 16.f);
                if (!(baker.width > 0 && baker.height > 0))
                    continue;
                std::map<std::string, const Json*> bones;
                for (const auto& bone : g.at("bones"))
                    bones.emplace(bone.at("name").get<std::string>(), &bone);
                const auto visibility =
                    ref.is_object() ? ref.value("bone_visibility", Json::object()) : Json::object();
                for (const auto& [boneName, bone] : bones) {
                    if (bone->contains("texture_meshes"))
                        throw std::invalid_argument("mesh type");
                    if (!bone->contains("cubes") && !bone->contains("poly_mesh"))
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
                    if (visible && bone->contains("poly_mesh")) baker.polyMesh(bone->at("poly_mesh"),parents);
                    if (visible && bone->contains("cubes"))
                        for (const auto& cube : bone->at("cubes"))
                            baker.cube(cube, *bone, parents);
                }
            }
            if (!baker.polygons.empty()) {
                result.emplace(id, baker.finish(store, resolve));
            } else {
                // Add-On block explicitly defined a geometry with zero visible polygons (e.g. hidden bones/invisible zone block).
                PackBlock invisible{};
                invisible.style.surface = SpanFlags::None;
                invisible.style.alpha = 0.0F;
                result.emplace(id, std::move(invisible));
            }
        } catch (const Json::exception&) {
        } catch (const std::logic_error&) {
        }
    }
    return result;
}
} // namespace horizon::lod::detail
