#include "horizon/lod_core/voxel_node.hpp"
#include "tile_util.hpp"

#include <algorithm>
#include <bit>
#include <unordered_map>
#include <utility>

namespace horizon::lod::v2 {
namespace {

int half(int n) noexcept {
    return static_cast<int>(detail::floorDiv(n, 2));
}

struct VoxelHash {
    std::size_t operator()(const Voxel& v) const noexcept {
        const auto ids =
            std::uint64_t{v.materialId} | (std::uint64_t{v.extraMaterialId} << 16) | (std::uint64_t{v.biomeId} << 32);
        const auto attributes = std::uint64_t{v.shape} | (std::uint64_t{v.extraShape} << 8) |
                                (std::uint64_t{v.skyLight} << 16) | (std::uint64_t{v.blockLight} << 20) |
                                (std::uint64_t{v.partial} << 24);
        return static_cast<std::size_t>((ids * 0x9e3779b97f4a7c15ULL) ^ attributes);
    }
};

void pack(VoxelNode& node, std::span<const Voxel> cells) {
    std::unordered_map<Voxel, unsigned, VoxelHash> lookup;
    std::vector<std::uint16_t> indices;
    indices.reserve(cells.size());
    node.palette.clear();
    node.knownEmpty = true;
    // Long horizontal runs of a single voxel are common in both leaves and coarse parents.
    for (std::size_t first = 0; first < cells.size();) {
        const auto& v = cells[first];
        const auto [it, fresh] = lookup.try_emplace(v, static_cast<unsigned>(node.palette.size()));
        if (fresh) {
            node.palette.push_back(v);
            node.knownEmpty &= v.coverage() == Coverage::KnownAir && !v.partial;
        }
        auto end = first + 1;
        while (end < cells.size() && cells[end] == v) ++end;
        indices.insert(indices.end(), end - first, static_cast<std::uint16_t>(it->second));
        first = end;
    }
    // A parent may see many materials in its children which do not survive reduction. Persist
    // only the names referenced by its own representatives, including both waterlogged layers.
    auto materials = std::exchange(node.materialPalette, {"minecraft:air"});
    auto biomes = std::exchange(node.biomePalette, {"minecraft:unknown"});
    detail::PaletteBuilder materialIds(node.materialPalette), biomeIds(node.biomePalette);
    for (auto& v : node.palette) {
        if (v.materialId != kUnknownMaterialId) v.materialId = materialIds.intern(materials.at(v.materialId));
        v.extraMaterialId = materialIds.intern(materials.at(v.extraMaterialId));
        v.biomeId = biomeIds.intern(biomes.at(v.biomeId));
    }
    node.bits = static_cast<std::uint8_t>(std::bit_width(static_cast<unsigned>(node.palette.size() - 1)));
    if (!node.bits)
        return;
    node.words.resize((indices.size() * node.bits + 63) / 64);
    for (unsigned i = 0; i < indices.size(); ++i) {
        const unsigned offset = i * node.bits;
        const unsigned shift = offset % 64;
        const auto id = std::uint64_t{indices[i]};
        node.words[offset / 64] |= id << shift;
        if (shift + node.bits > 64)
            node.words[offset / 64 + 1] |= id >> (64 - shift);
    }
}

std::vector<std::uint16_t> remap(detail::PaletteBuilder& builder, const std::vector<std::string>& names) {
    std::vector<std::uint16_t> ids;
    ids.reserve(names.size());
    for (const auto& name : names)
        ids.push_back(builder.intern(name));
    return ids;
}

enum class SampleKind { Surface, Other, Plant, Water, Invisible };

SampleKind sampleKind(std::string_view name) {
    if (isInvisibleTechnicalBlock(name)) return SampleKind::Invisible;
    if (crossedPlant(name) || isGroundCover(name)) return SampleKind::Plant;
    // Thin upper decorations still vote, but must not displace a whole bank or lake
    // merely because they occupy one exposed upper sample.
    if (decorBoxShape(name) || isTorch(name) || isFenceGate(name) || name.ends_with("_wall")) return SampleKind::Other;
    if (isWaterBlock(name)) return SampleKind::Water;
    if (name == "minecraft:air" || name == "minecraft:lava" || name == "minecraft:flowing_lava")
        return SampleKind::Other;
    return SampleKind::Surface;
}

Voxel representative(const VoxelNode& child, const std::vector<SampleKind>& kinds, unsigned x, unsigned y, unsigned z) {
    const auto normalize = [&](Voxel v) {
        if (v.coverage() == Coverage::Occupied && kinds.at(v.materialId) == SampleKind::Invisible) {
            v.materialId = v.extraMaterialId;
            v.shape = v.extraShape;
            v.extraMaterialId = kAirMaterialId;
            v.extraShape = 0;
        }
        return v;
    };
    const unsigned first = voxelIndex(x*2, y*2, z*2);
    std::array<unsigned, 8> indices;
    for (unsigned i = 0; i < 8; ++i)
        indices[i] = child.paletteIndex(first + voxelIndex(i & 1, (i >> 1) & 1, i >> 2));
    if (std::all_of(indices.begin() + 1, indices.end(), [&](auto id) { return id == indices[0]; })) {
        const auto value = normalize(child.palette.at(indices[0]));
        if (value.coverage() == Coverage::Unsampled || (value.coverage() == Coverage::KnownAir && value.partial))
            return {};
        return value;
    }
    std::array<Voxel, 8> samples;
    unsigned occupied{}, nonPlant{}, upperSurface{}, upperWater{};
    bool incomplete{}, hasAir{};
    std::uint8_t sky{}, light{};
    Voxel air;
    for (unsigned i = 0; i < 8; ++i) {
        const auto v = samples[i] = normalize(child.palette.at(indices[i]));
        incomplete |= v.partial || v.coverage() == Coverage::Unsampled;
        sky = std::max(sky, v.skyLight);
        light = std::max(light, v.blockLight);
        if (v.coverage() == Coverage::KnownAir) {
            hasAir = true;
            air = v;
        } else if (v.coverage() == Coverage::Occupied) {
            occupied |= 1u << i;
            const auto kind = kinds.at(v.materialId);
            if (kind != SampleKind::Plant) nonPlant |= 1u << i;
            if (i & 2u) {
                if (kind == SampleKind::Surface) upperSurface |= 1u << i;
                if (kind == SampleKind::Water) upperWater |= 1u << i;
            }
        }
    }
    if (!occupied && incomplete) return {};
    // An exposed top layer owns the surface. In filled cells count all material votes,
    // using the upper layer only to break ties. Crossed sprites never displace ground.
    // 先保留上层岸线；成片的上层水不能被下层河床票数盖掉。
    const unsigned candidates = hasAir && upperSurface ? upperSurface :
        (!upperSurface && std::popcount(upperWater) >= 2 ? upperWater : (nonPlant ? nonPlant : occupied));
    auto result = air;
    std::pair<int, int> bestScore{};
    for (unsigned remaining = candidates; remaining;) {
        const auto& v = samples[std::countr_zero(remaining)];
        unsigned matches{};
        for (unsigned peers = remaining; peers; peers &= peers - 1) {
            const unsigned j = std::countr_zero(peers);
            const auto& other = samples[j];
            // 状态位参与投票：横放原木不能被同材质的竖放票顶掉。
            if (other.materialId == v.materialId && other.extraMaterialId == v.extraMaterialId &&
                other.shape == v.shape)
                matches |= 1u << j;
        }
        constexpr unsigned upperLayerMask = 0xcc;
        const std::pair score{std::popcount(matches), std::popcount(matches & upperLayerMask)};
        if (score > bestScore) { bestScore = score; result = v; }
        remaining &= ~matches;
    }
    result.skyLight = sky;
    result.blockLight = light;
    result.partial = incomplete;
    return result;
}
} // namespace

NodeKey leafKey(std::uint64_t world, int dimension, const SubChunkSnapshot& section) noexcept {
    return {world, dimension, 0, half(section.chunkX), half(section.sectionY), half(section.chunkZ)};
}
NodeKey parentKey(NodeKey key) {
    // 根层没有父级：返回自身而不是抛异常。任何一处越界上溯都会打断整个
    // LOD 会话并让远景重载，代价远大于"少升一层"。
    if (key.lod >= kMaxNodeLod) return key;
    return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod + 1),
            half(key.x),   half(key.y),   half(key.z)};
}
unsigned octant(int x, int y, int z) noexcept {
    return (static_cast<unsigned>(x) & 1) | ((static_cast<unsigned>(y) & 1) << 1) |
           ((static_cast<unsigned>(z) & 1) << 2);
}
std::array<std::int64_t, 3> blockOrigin(NodeKey key) {
    if (key.lod > kMaxNodeLod)
        throw std::out_of_range("Invalid node LOD");
    const auto width = std::int64_t{kNodeSide} << key.lod;
    return {key.x * width, key.y * width, key.z * width};
}
Coverage Voxel::coverage() const noexcept {
    if (materialId == kUnknownMaterialId)
        return Coverage::Unsampled;
    return materialId || extraMaterialId ? Coverage::Occupied : Coverage::KnownAir;
}
const Voxel& VoxelNode::at(unsigned x, unsigned y, unsigned z) const {
    if ((x | y | z) >= 32)
        throw std::out_of_range("Voxel outside node");
    return palette.at(paletteIndex(voxelIndex(x, y, z)));
}
VoxelRead readVoxel(const VoxelNode& node, const NodeNeighbors& neighbors, int x, int y, int z) {
    const VoxelNode* source = &node;
    const std::array coords{x, y, z};
    int face = -1;
    for (int axis = 0; axis < 3; ++axis) {
        if (coords[axis] >= 0 && coords[axis] < 32)
            continue;
        if (face != -1 || coords[axis] < -1 || coords[axis] > 32)
            throw std::out_of_range("Voxel outside face halo");
        face = 2 * axis + (coords[axis] == 32);
    }
    if (face != -1) {
        source = neighbors.faces[face];
        if (!source)
            return {(neighbors.presentMask & (1u << face)) ? Coverage::NotResident : Coverage::Unsampled};
    }
    const auto& v = source->at(x & 31, y & 31, z & 31);
    return {v.coverage(), source, v};
}
VoxelNode ingestSections(NodeKey key, std::span<const SubChunkSnapshot* const> sections, std::uint64_t revision,
                         const VoxelNode* previous, bool fillUnsampledOnly) {
    if (key.lod || (previous && previous->key != key))
        throw std::invalid_argument("Mismatched leaf");
    VoxelNode node;
    node.key = key;
    node.revision = revision;
    std::vector<Voxel> cells(kVoxelCount);
    if (previous) {
        node.materialPalette = previous->materialPalette;
        node.biomePalette = previous->biomePalette;
        for (unsigned i = 0; i < cells.size(); ++i)
            cells[i] = previous->at(i & 31, i >> 10, (i >> 5) & 31);
    }
    detail::PaletteBuilder materials(node.materialPalette), biomes(node.biomePalette);
    for (const auto* s : sections) {
        if (!s || s->isPlaceholder)
            continue;
        if (leafKey(key.worldHash, key.dimension, *s) != key)
            throw std::invalid_argument("Subchunk outside leaf");
        const auto ids = remap(materials, s->materialPalette);
        const auto biomeIds = remap(biomes, s->biomePalette);
        const auto shape = [&](unsigned id) -> std::uint8_t {
            if (id < s->materialShapes.size() && s->materialShapes[id])
                return s->materialShapes[id];
            return staticModelShape(s->materialPalette.at(id));
        };
        std::vector<std::uint8_t> shapes(ids.size());
        for (unsigned i = 0; i < shapes.size(); ++i)
            shapes[i] = shape(i);
        const unsigned dx = (s->chunkX & 1) * 16, dy = (s->sectionY & 1) * 16, dz = (s->chunkZ & 1) * 16;
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned z = 0; z < 16; ++z)
                for (unsigned x = 0; x < 16; ++x) {
                    const auto i = SubChunkSnapshot::blockIndex(x, y, z);
                    const auto main = s->mainLayer[i], extra = s->extraLayer ? (*s->extraLayer)[i] : kAirMaterialId;
                    if (main == kUnknownMaterialId || extra == kUnknownMaterialId)
                        continue;
                    auto& cell = cells[voxelIndex(dx + x, dy + y, dz + z)];
                    if (fillUnsampledOnly && cell.coverage() != Coverage::Unsampled)
                        continue;
                    cell = {ids.at(main),
                            biomeIds.at(s->biomeIds[z * 16 + x]),
                            ids.at(extra),
                            shapes.at(main),
                            shapes.at(extra),
                            std::min<std::uint8_t>(15, s->skyLight[i]),
                            std::min<std::uint8_t>(15, s->blockLight[i])};
                }
    }
    pack(node, cells);
    return node;
}
VoxelNode downsample(NodeKey parent, const std::array<const VoxelNode*, 8>& children, std::uint64_t revision,
                     const VoxelNode* previous) {
    if (!parent.lod || parent.lod > kMaxNodeLod)
        throw std::invalid_argument("Invalid parent LOD");
    VoxelNode node;
    node.key = parent;
    node.revision = revision;
    if (previous) {
        if (previous->key != parent) throw std::invalid_argument("Mismatched previous parent");
        node.childMask = previous->childMask;
        node.materialPalette = previous->materialPalette;
        node.biomePalette = previous->biomePalette;
    }
    detail::PaletteBuilder materials(node.materialPalette), biomes(node.biomePalette);
    std::vector<Voxel> cells(kVoxelCount);
    for (unsigned i = 0; i < 8; ++i) {
        const auto dx = (i & 1) * 16, dy = ((i >> 1) & 1) * 16, dz = (i >> 2) * 16;
        const auto* child = children[i];
        if (!child) {
            if (previous && (previous->childMask & (1u << i))) {
                for (unsigned y = dy; y < dy + 16; ++y)
                    for (unsigned z = dz; z < dz + 16; ++z) {
                        const auto row = voxelIndex(dx,y,z);
                        if (!previous->bits) std::fill_n(&cells[row], 16, previous->palette.at(0));
                        else for (unsigned x = 0; x < 16; ++x)
                            cells[row+x] = previous->palette.at(previous->paletteIndex(row+x));
                    }
            }
            continue;
        }
        if (parentKey(child->key) != parent || octant(child->key.x, child->key.y, child->key.z) != i)
            throw std::invalid_argument("Child in wrong octant");
        node.childMask |= static_cast<std::uint8_t>(1u << i);
        const auto ids = remap(materials, child->materialPalette), biomeIds = remap(biomes, child->biomePalette);
        const auto remapVoxel = [&](Voxel v) {
            if (v.materialId != kUnknownMaterialId) v.materialId = ids.at(v.materialId);
            v.biomeId = biomeIds.at(v.biomeId);
            v.extraMaterialId = ids.at(v.extraMaterialId);
            return v;
        };
        if (!child->bits) {
            auto uniform = remapVoxel(child->palette.at(0));
            if (uniform.coverage() == Coverage::Occupied &&
                isInvisibleTechnicalBlock(node.materialPalette.at(uniform.materialId))) {
                uniform.materialId = uniform.extraMaterialId;
                uniform.shape = uniform.extraShape;
                uniform.extraMaterialId = kAirMaterialId;
                uniform.extraShape = 0;
            }
            for (unsigned y = 0; y < 16; ++y)
                for (unsigned z = 0; z < 16; ++z)
                    std::fill_n(&cells[voxelIndex(dx, dy + y, dz + z)], 16, uniform);
        } else {
            std::vector<SampleKind> kinds;
            kinds.reserve(child->materialPalette.size());
            for (const auto& name : child->materialPalette)
                kinds.push_back(sampleKind(name));
            for (unsigned y = 0; y < 16; ++y)
                for (unsigned z = 0; z < 16; ++z)
                    for (unsigned x = 0; x < 16; ++x)
                        cells[voxelIndex(dx+x,dy+y,dz+z)] = remapVoxel(representative(*child,kinds,x,y,z));
        }
    }
    pack(node, cells);
    return node;
}
} // namespace horizon::lod::v2
