#include "horizon/lod_core/voxel_node.hpp"
#include "tile_util.hpp"

#include <algorithm>
#include <bit>
#include <functional>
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
        const auto hash = ((ids * 0x9e3779b97f4a7c15ULL) ^ attributes) * 0xbf58476d1ce4e5b9ULL;
        return static_cast<std::size_t>(hash ^ (hash >> 32));
    }
};

// 16-bit IDs allow at most 65,535 names, and a voxel palette contains at most
// 32,768 entries. Grow on demand and keep the scratch capacity between nodes.
class ScratchIndex {
public:
    void reset() {
        if (++generation_ == 0) {
            for (auto& slot : slots_) slot.generation = 0;
            generation_ = 1;
        }
    }

    template<class Value, class Hash>
    std::uint16_t intern(std::vector<Value>& values, const Value& value, Hash hash) {
        if (values.size() * 2 >= slots_.size()) {
            slots_.resize(std::bit_ceil(std::max<std::size_t>(64, values.size() * 4)));
            reset();
            for (std::size_t i = 0; i < values.size(); ++i)
                insert(values, values[i], static_cast<std::uint16_t>(i), hash);
        }
        const auto id = static_cast<std::uint16_t>(values.size());
        const auto found = insert(values, value, id, hash);
        if (found != id) return found;
        if (id == kUnknownMaterialId) {
            // Keep the scratch index invalid if the operation exits exceptionally.
            reset();
            throw std::length_error("Voxel palette exhausted");
        }
        values.push_back(value);
        return id;
    }

    template<class Value, class Hash>
    void assign(const std::vector<Value>& values, Hash hash) {
        const auto minimum = std::bit_ceil(std::max<std::size_t>(64, values.size() * 2));
        if (slots_.size() < minimum) slots_.resize(minimum);
        reset();
        for (std::size_t i = 0; i < values.size(); ++i)
            insert(values, values[i], static_cast<std::uint16_t>(i), hash);
    }

private:
    struct Slot {
        std::uint32_t generation{};
        std::uint16_t id{};
    };

    template<class Value, class Hash>
    std::uint16_t insert(const std::vector<Value>& values, const Value& value, std::uint16_t id, Hash hash) {
        const auto mask = slots_.size() - 1;
        auto index = hash(value) & mask;
        while (slots_[index].generation == generation_) {
            if (values[slots_[index].id] == value) return slots_[index].id;
            index = (index + 1) & mask;
        }
        slots_[index] = {generation_, id};
        return id;
    }

    std::vector<Slot> slots_;
    std::uint32_t generation_{};
};

enum class SampleKind { Surface, Other, Plant, Water, Invisible };

struct NodeWorkspace {
    std::array<Voxel, kVoxelCount> cells;
    std::array<std::uint16_t, kVoxelCount> indices;
    ScratchIndex voxels, materials, biomes;
    std::vector<std::uint16_t> materialIds, biomeIds;
    std::vector<std::uint8_t> shapes;
    std::vector<Voxel> normalized;
    std::vector<SampleKind> kinds;
};

thread_local NodeWorkspace workspace;
constexpr std::hash<std::string_view> hashName{};

void unpack(const VoxelNode& node) {
    auto& indices = workspace.indices;
    if (node.palette.empty() || node.bits > 15 || node.words.size() < (indices.size() * node.bits + 63) / 64)
        throw std::out_of_range("Invalid packed voxel node");
    if (!node.bits) {
        indices.fill(0);
        return;
    }
    const unsigned mask = (1U << node.bits) - 1U;
    const auto* words = node.words.data();
    std::uint64_t word = *words++;
    unsigned remaining = 64;
    unsigned largest = 0;
    for (auto& out : indices) {
        unsigned id = static_cast<unsigned>(word) & mask;
        if (remaining < node.bits) {
            word = *words++;
            id |= (static_cast<unsigned>(word) << remaining) & mask;
            const unsigned consumed = node.bits - remaining;
            word >>= consumed;
            remaining = 64 - consumed;
        } else {
            word >>= node.bits;
            remaining -= node.bits;
        }
        largest = std::max(largest, id);
        out = static_cast<std::uint16_t>(id);
    }
    if (largest >= node.palette.size())
        throw std::out_of_range("Invalid packed voxel palette index");
}

void pack(VoxelNode& node, std::span<const Voxel> cells) {
    auto& lookup = workspace.voxels;
    auto& indices = workspace.indices;
    lookup.reset();
    node.palette.clear();
    node.knownEmpty = true;
    // Long horizontal runs of a single voxel are common in both leaves and coarse parents.
    for (std::size_t first = 0; first < cells.size();) {
        const auto& v = cells[first];
        const auto nextId = node.palette.size();
        const auto id = lookup.intern(node.palette, v, VoxelHash{});
        if (id == nextId) node.knownEmpty &= v.coverage() == Coverage::KnownAir && !v.partial;
        auto end = first + 1;
        while (end < cells.size() && cells[end] == v) ++end;
        std::fill(indices.begin() + first, indices.begin() + end, id);
        first = end;
    }
    // A parent may see many materials in its children which do not survive reduction. Persist
    // only the names referenced by its own representatives, including both waterlogged layers.
    auto materials = std::exchange(node.materialPalette, {"minecraft:air"});
    auto biomes = std::exchange(node.biomePalette, {"minecraft:unknown"});
    workspace.materials.assign(node.materialPalette, hashName);
    workspace.biomes.assign(node.biomePalette, hashName);
    for (auto& v : node.palette) {
        if (v.materialId != kUnknownMaterialId)
            v.materialId = workspace.materials.intern(node.materialPalette, materials.at(v.materialId), hashName);
        v.extraMaterialId = workspace.materials.intern(node.materialPalette, materials.at(v.extraMaterialId), hashName);
        v.biomeId = workspace.biomes.intern(node.biomePalette, biomes.at(v.biomeId), hashName);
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

void remap(ScratchIndex& index, std::vector<std::string>& palette,
           const std::vector<std::string>& names, std::vector<std::uint16_t>& ids) {
    ids.clear();
    ids.reserve(names.size());
    for (const auto& name : names) ids.push_back(index.intern(palette, name, hashName));
}

void remapPalettes(VoxelNode& node, const std::vector<std::string>& materials,
                   const std::vector<std::string>& biomes) {
    remap(workspace.materials, node.materialPalette, materials, workspace.materialIds);
    remap(workspace.biomes, node.biomePalette, biomes, workspace.biomeIds);
}

SampleKind sampleKind(std::string_view name) {
    if (isInvisibleTechnicalBlock(name)) return SampleKind::Invisible;
    if (crossedPlant(name) || isGroundCover(name)) return SampleKind::Plant;
    // Thin upper decorations still vote, but must not displace a whole bank or lake
    // merely because they occupy one exposed upper sample.
    if (decorBoxShape(name) || name == "minecraft:hopper" || isTorch(name) || isFenceGate(name) || name.ends_with("_wall")) return SampleKind::Other;
    if (isWaterBlock(name)) return SampleKind::Water;
    if (name == "minecraft:air" || name == "minecraft:lava" || name == "minecraft:flowing_lava")
        return SampleKind::Other;
    return SampleKind::Surface;
}

Voxel normalize(Voxel v, std::span<const SampleKind> kinds) {
    if (v.coverage() == Coverage::Occupied) {
        if (v.materialId >= kinds.size()) throw std::out_of_range("Invalid material index");
        if (kinds[v.materialId] == SampleKind::Invisible) {
            v.materialId = v.extraMaterialId;
            v.shape = v.extraShape;
            v.extraMaterialId = kAirMaterialId;
            v.extraShape = 0;
        }
    }
    return v;
}

Voxel representative(unsigned x, unsigned y, unsigned z) {
    const auto* indices = workspace.indices.data() + voxelIndex(x * 2, y * 2, z * 2);
    std::array<std::uint16_t, 8> ids;
    for (unsigned i = 0; i < 8; ++i)
        ids[i] = indices[voxelIndex(i & 1, (i >> 1) & 1, i >> 2)];
    if (std::all_of(ids.begin() + 1, ids.end(), [&](auto id) { return id == ids[0]; })) {
        const auto value = workspace.normalized[ids[0]];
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
        const auto v = samples[i] = workspace.normalized[ids[i]];
        incomplete |= v.partial || v.coverage() == Coverage::Unsampled;
        sky = std::max(sky, v.skyLight);
        light = std::max(light, v.blockLight);
        if (v.coverage() == Coverage::KnownAir) {
            hasAir = true;
            air = v;
        } else if (v.coverage() == Coverage::Occupied) {
            occupied |= 1u << i;
            const auto kind = workspace.kinds[v.materialId];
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
    auto& cells = workspace.cells;
    cells.fill(Voxel{});
    if (previous) {
        node.materialPalette = previous->materialPalette;
        node.biomePalette = previous->biomePalette;
        unpack(*previous);
        for (unsigned i = 0; i < cells.size(); ++i) cells[i] = previous->palette[workspace.indices[i]];
    }
    workspace.materials.assign(node.materialPalette, hashName);
    workspace.biomes.assign(node.biomePalette, hashName);
    for (const auto* s : sections) {
        if (!s || s->isPlaceholder)
            continue;
        if (leafKey(key.worldHash, key.dimension, *s) != key)
            throw std::invalid_argument("Subchunk outside leaf");
        remapPalettes(node, s->materialPalette, s->biomePalette);
        const auto& ids = workspace.materialIds;
        const auto& biomeIds = workspace.biomeIds;
        auto& shapes = workspace.shapes;
        shapes.resize(ids.size());
        for (unsigned i = 0; i < shapes.size(); ++i)
            shapes[i] = i < s->materialShapes.size() && s->materialShapes[i]
                ? s->materialShapes[i] : staticModelShape(s->materialPalette[i]);
        const auto* extraLayer = s->extraLayer ? &*s->extraLayer : nullptr;
        const unsigned dx = (s->chunkX & 1) * 16, dy = (s->sectionY & 1) * 16, dz = (s->chunkZ & 1) * 16;
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned z = 0; z < 16; ++z)
                for (unsigned x = 0; x < 16; ++x) {
                    const auto i = SubChunkSnapshot::blockIndex(x, y, z);
                    const auto main = s->mainLayer[i], extra = extraLayer ? (*extraLayer)[i] : kAirMaterialId;
                    if (main == kUnknownMaterialId || extra == kUnknownMaterialId)
                        continue;
                    auto& cell = cells[voxelIndex(dx + x, dy + y, dz + z)];
                    if (fillUnsampledOnly && cell.coverage() != Coverage::Unsampled)
                        continue;
                    const auto biome = s->biomeIds[z * 16 + x];
                    if (std::max(main, extra) >= ids.size() || biome >= biomeIds.size())
                        throw std::out_of_range("Invalid subchunk palette index");
                    cell = {ids[main], biomeIds[biome], ids[extra], shapes[main], shapes[extra],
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
    workspace.materials.assign(node.materialPalette, hashName);
    workspace.biomes.assign(node.biomePalette, hashName);
    auto& cells = workspace.cells;
    cells.fill(Voxel{});
    if (previous) {
        const auto reuse = [&](unsigned i) { return !children[i] && (previous->childMask & (1U << i)); };
        bool unpacked = false;
        for (unsigned oct = 0; oct < 8; ++oct) {
            if (!reuse(oct)) continue;
            if (!unpacked) {
                unpack(*previous);
                unpacked = true;
            }
            const auto dx = (oct & 1) * 16, dy = ((oct >> 1) & 1) * 16, dz = (oct >> 2) * 16;
            for (unsigned y = dy; y < dy + 16; ++y)
                for (unsigned z = dz; z < dz + 16; ++z) {
                    const auto row = voxelIndex(dx, y, z);
                    for (unsigned x = 0; x < 16; ++x)
                        cells[row + x] = previous->palette[workspace.indices[row + x]];
                }
        }
    }
    for (unsigned i = 0; i < 8; ++i) {
        const auto dx = (i & 1) * 16, dy = ((i >> 1) & 1) * 16, dz = (i >> 2) * 16;
        const auto* child = children[i];
        if (!child) continue;
        if (parentKey(child->key) != parent || octant(child->key.x, child->key.y, child->key.z) != i)
            throw std::invalid_argument("Child in wrong octant");
        node.childMask |= static_cast<std::uint8_t>(1u << i);
        remapPalettes(node, child->materialPalette, child->biomePalette);
        const auto& ids = workspace.materialIds;
        const auto& biomeIds = workspace.biomeIds;
        const auto remapVoxel = [&](Voxel v) {
            if ((v.materialId != kUnknownMaterialId && v.materialId >= ids.size()) ||
                v.extraMaterialId >= ids.size() || v.biomeId >= biomeIds.size())
                throw std::out_of_range("Invalid child palette index");
            if (v.materialId != kUnknownMaterialId) v.materialId = ids[v.materialId];
            v.biomeId = biomeIds[v.biomeId];
            v.extraMaterialId = ids[v.extraMaterialId];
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
            unpack(*child);
            auto& kinds = workspace.kinds;
            kinds.clear();
            kinds.reserve(child->materialPalette.size());
            for (const auto& name : child->materialPalette) kinds.push_back(sampleKind(name));
            auto& normalized = workspace.normalized;
            normalized.clear();
            normalized.reserve(child->palette.size());
            for (const auto& value : child->palette) {
                auto v = normalize(value, kinds);
                if (v.coverage() == Coverage::Occupied && v.materialId >= kinds.size())
                    throw std::out_of_range("Invalid normalized material index");
                normalized.push_back(v);
            }
            for (unsigned y = 0; y < 16; ++y)
                for (unsigned z = 0; z < 16; ++z)
                    for (unsigned x = 0; x < 16; ++x)
                        cells[voxelIndex(dx+x,dy+y,dz+z)] = remapVoxel(representative(x, y, z));
        }
    }
    pack(node, cells);
    return node;
}
} // namespace horizon::lod::v2
