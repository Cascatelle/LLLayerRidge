#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"

#include "offline_io/binary.hpp"

#include <array>
#include <unordered_map>

namespace horizon::leveldb_importer {
namespace {

using namespace offline_io;
using namespace lod;

bool isAir(std::string_view name) {
    return name == "minecraft:air" || name == "minecraft:cave_air" || name == "minecraft:void_air" ||
           (isInvisibleTechnicalBlock(name) && lightBlockEmission(name) == 0);
}

constexpr bool isWater(std::string_view name) {
    return name == "minecraft:water" || name == "minecraft:flowing_water";
}

[[noreturn]] void invalid(const char* message) { throw SubChunkDecodeError(message); }

std::string_view readString(Cursor& input) {
    return stringView(input.take(input.le<std::uint16_t>()));
}

std::size_t readCount(Cursor& input, std::size_t elementSize) {
    const auto count = input.le<std::int32_t>();
    if (count < 0 || static_cast<std::size_t>(count) > input.remaining() / elementSize) {
        invalid("Invalid Bedrock NBT array or list length");
    }
    return static_cast<std::size_t>(count);
}

void skipNbt(Cursor& input, std::uint8_t type, unsigned depth);

struct BlockEntry {
    std::string_view name;
    bool upperSlab{};
    int snowHeight{-1}, age{}, growth{};
    std::string_view stairCorner;
    std::uint8_t chorusMask{};
    int stairDirection{-1};
    bool portalAlongZ{}, open{}, upperPlant{}, inWall{}, extinguished{};
    int facing{};
    bool thickBamboo{}, hanging{};
    std::string_view bambooLeaves, torchFacing, cardinal;
    std::uint8_t pillar{}, liquid{}, seagrass{kSeagrassShape};
};

void readCompound(Cursor& input, unsigned depth, BlockEntry* block = nullptr, bool states = false) {
    for (;;) {
        const auto type = input.le<std::uint8_t>();
        if (type == 0) {
            return;
        }
        const auto name = readString(input);
        if (block && !states && name == "name" && type == 8) {
            block->name = readString(input);
        } else if (block && !states && name == "states" && type == 10) {
            readCompound(input, depth + 1, block, true);
        } else if (states && name == "minecraft:vertical_half" && type == 8) {
            block->upperSlab = readString(input) == "top";
        } else if (states && (name == "top_slot_bit" || name == "upside_down_bit") && type == 1) {
            block->upperSlab = input.le<std::uint8_t>() != 0;
        } else if (states && name == "upper_block_bit" && type == 1) {
            block->upperPlant = input.le<std::uint8_t>() != 0;
        } else if (states && name.starts_with("minecraft:connection_") && type == 1) {
            const auto it=std::ranges::find(chorusConnections,name);
            const auto on=input.le<std::uint8_t>();
            if (it!=chorusConnections.end()) {
                block->chorusMask|=0x40u;
                if (on) block->chorusMask|=std::uint8_t(1u<<(it-chorusConnections.begin()));
            }
        } else if (states && name == "minecraft:corner" && type == 8) {
            block->stairCorner = readString(input);
        } else if (states && name == "growth" && type == 3) {
            block->growth = input.le<std::int32_t>();
        } else if (states && name=="age" && type==3) {
            block->age=input.le<std::int32_t>();
        } else if (states && name == "hanging" && type == 1) {
            block->hanging = input.le<std::uint8_t>() != 0;
        } else if (states && name == "in_wall_bit" && type == 1) {
            block->inWall = input.le<std::uint8_t>() != 0;
        } else if (states && name == "extinguished" && type == 1) {
            block->extinguished = input.le<std::uint8_t>() != 0;
        } else if (states && name == "open_bit" && type == 1) {
            block->open = input.le<std::uint8_t>() != 0;
        } else if (states && (name == "direction" || name == "facing_direction") && type == 3) {
            block->facing = input.le<std::int32_t>();
        } else if (states && name == "liquid_depth" && type == 3) {
            block->liquid = waterShape(input.le<std::int32_t>());
        } else if (states && name == "minecraft:cardinal_direction" && type == 8) {
            block->cardinal = readString(input);
        } else if (states && name == "torch_facing_direction" && type == 8) {
            block->torchFacing = readString(input);
        } else if (states && name == "bamboo_leaf_size" && type == 8) {
            block->bambooLeaves = readString(input);
        } else if (states && name == "bamboo_stalk_thickness" && type == 8) {
            block->thickBamboo = readString(input) == "thick";
        } else if (states && name == "pillar_axis" && type == 8) {
            block->pillar = pillarShape(readString(input));
        } else if (states && name == "sea_grass_type" && type == 8) {
            block->seagrass = seagrassShape(readString(input));
        } else if (states && name == "portal_axis" && type == 8) {
            block->portalAlongZ = readString(input) == "z";
        } else if (states && name == "weirdo_direction" && type == 3) {
            block->stairDirection = input.le<std::int32_t>();
        } else if (states && name == "height" && type == 3) {
            block->snowHeight = input.le<std::int32_t>();
        } else {
            skipNbt(input, type, depth);
        }
    }
}

void skipNbt(Cursor& input, std::uint8_t type, unsigned depth) {
    if (depth > 64) {
        invalid("Bedrock NBT nesting exceeds limit");
    }
    switch (type) {
    case 1: input.take(1); break; // Byte
    case 2: input.take(2); break; // Short
    case 3: // Int
    case 5: input.take(4); break; // Float
    case 4: // Long
    case 6: input.take(8); break; // Double
    case 7: input.take(readCount(input, 1)); break;
    case 8: static_cast<void>(readString(input)); break;
    case 9: {
        const auto element = input.le<std::uint8_t>();
        const auto count = readCount(input, 1);
        if (element > 12 || (element == 0 && count != 0)) {
            invalid("Invalid Bedrock NBT list type");
        }
        for (std::size_t i = 0; i < count; ++i) {
            skipNbt(input, element, depth + 1);
        }
        break;
    }
    case 10: readCompound(input, depth + 1); break;
    case 11: input.take(readCount(input, 4) * 4); break;
    case 12: input.take(readCount(input, 8) * 8); break;
    default: invalid("Unsupported Bedrock NBT tag");
    }
}

BlockEntry readBlockEntry(Cursor& input) {
    if (input.le<std::uint8_t>() != 10) {
        invalid("Bedrock block palette entry is not an NBT compound");
    }
    static_cast<void>(readString(input)); // Root tag name is normally empty.
    BlockEntry result;
    readCompound(input, 0, &result);
    if (result.name.empty()) {
        invalid("Missing name in Bedrock block palette");
    }
    return result;
}

using Layer = std::array<std::uint16_t, kSectionBlockCount>;
class MaterialIds {
    using Key = std::pair<std::string_view, std::uint8_t>;
    using Value = std::pair<Key, std::uint16_t>;
    struct Hash {
        std::size_t operator()(Key key) const noexcept {
            return std::hash<std::string_view>{}(key.first) ^ (std::size_t{key.second} * 131);
        }
    };
    std::array<Value, 32> small_{};
    std::size_t count_{};
    std::unordered_map<Key, std::uint16_t, Hash> spill_;

public:
    std::optional<std::uint16_t> find(Key key) const {
        if (!spill_.empty()) {
            if (const auto it = spill_.find(key); it != spill_.end()) return it->second;
        } else {
            for (std::size_t i = 0; i < count_; ++i) if (small_[i].first == key) return small_[i].second;
        }
        return {};
    }
    void add(Key key, std::uint16_t id) {
        if (count_ < small_.size()) {
            small_[count_++] = {key, id};
        } else {
            if (spill_.empty()) spill_.insert(small_.begin(), small_.end());
            spill_.emplace(key, id);
        }
    }
};

bool readLayer(Cursor& input, std::uint8_t version, Layer* layer, SubChunkSnapshot& snapshot,
    MaterialIds& materialIds, bool* hasWater) {
    const auto header = input.le<std::uint8_t>();
    if ((header & 1) != 0) {
        return false;
    }
    const auto bits = static_cast<unsigned>(header >> 1);
    switch (bits) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 8: case 16: break;
    default: invalid("Unsupported Bedrock block palette width");
    }
    const auto blocksPerWord = bits == 0 ? kSectionBlockCount : 32 / bits;
    const auto wordCount = bits == 0 ? 0 : (kSectionBlockCount + blocksPerWord - 1) / blocksPerWord;
    Cursor words(input.take(wordCount * sizeof(std::uint32_t)));
    // Version 1 worlds can use the older one-entry count prefix. v8 and v9 put NBT directly after header 0.
    const bool legacyUniformCount = bits == 0 && version == 1 &&
        input.remaining() != 0 && [&] { auto probe = input; return probe.le<std::uint8_t>() != 10; }();
    const auto count = bits == 0 && !legacyUniformCount ? 1U : input.le<std::uint32_t>();
    if (count == 0 || count > (1U << bits) || count > input.remaining() / 4) {
        invalid("Invalid Bedrock block palette count");
    }
    struct PaletteEntry { std::uint16_t id; bool water; };
    std::array<PaletteEntry, 32> local;
    std::vector<PaletteEntry> spill;
    if (count > local.size()) spill.resize(count);
    const auto palette = (spill.empty() ? std::span(local).first(count) : std::span(spill));
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto entry = readBlockEntry(input);
        const auto name = entry.name;
        std::uint16_t id = kAirMaterialId;
        if (layer && !isAir(name)) {
            auto shape = verticalShape(name, entry.upperSlab, entry.snowHeight, entry.stairDirection);
            if (name == "minecraft:oak_stairs" && isStairShape(shape)) shape = stairCornerShape(shape,entry.stairCorner);
            if (name == "minecraft:oak_fence" && (entry.chorusMask&0x40))
                shape = connectedFenceShape((entry.chorusMask&3) | ((entry.chorusMask>>2)&12));
            if (const auto decor = decorBoxShape(name)) {
                shape = decor;
                if (decor == kLadderShape) shape = ladderShape(entry.cardinal,entry.facing);
                if (decor == kCampfireShape && entry.extinguished) shape = kExtinguishedCampfireShape;
            }
            if (name.ends_with("_wall")) shape = kWallShape;
            if (name == "minecraft:wheat") shape = wheatShape(entry.growth);
            if (name=="minecraft:chorus_plant") shape=entry.chorusMask;
            if (name=="minecraft:chorus_flower") shape=entry.age>=5?kDeadChorusFlower:kChorusFlower;
            if (isWaterBlock(name)) shape = entry.liquid;
            if (isPillar(name)) shape = entry.pillar;
            if (isAnvil(name)) shape = kAnvilShape + (entry.cardinal == "east" || entry.cardinal == "west" ||
                (entry.cardinal.empty() && (entry.facing & 1)));
            if (isTorch(name)) shape = torchShape(entry.torchFacing);
            if (name == "minecraft:bamboo") shape = bambooShape(entry.thickBamboo, entry.bambooLeaves);
            if (isChain(name)) shape = kChainShape + (entry.pillar & 3);
            if (isLantern(name)) shape = entry.hanging ? kHangingLanternShape : kLanternShape;
            if (name == "minecraft:seagrass") shape = entry.seagrass;
            if (isGrassPlant(name) || isTallFlower(name)) shape = 0xc0 | entry.upperPlant;
            if (name == "minecraft:portal") shape = 0x92 | entry.portalAlongZ;
            if (isTrapdoor(name)) shape = trapdoorShape(entry.open, entry.upperSlab, entry.facing);
            if (isFenceGate(name)) shape = gateShape(entry.cardinal,entry.facing,entry.open,entry.inWall);
            if (name == "minecraft:hopper") shape = hopperShape(entry.facing);
            if (name == "minecraft:end_rod") shape = static_cast<std::uint8_t>(0xb0 + std::clamp(entry.facing, 0, 5));
            const auto key = std::pair{name, shape};
            if (const auto found = materialIds.find(key)) {
                id = *found;
            } else {
                if (snapshot.materialPalette.size() >= kUnknownMaterialId) {
                    invalid("Bedrock subchunk material palette exhausted");
                }
                id = static_cast<std::uint16_t>(snapshot.materialPalette.size());
                snapshot.materialPalette.emplace_back(name);
                snapshot.materialShapes.push_back(shape);
                materialIds.add(key, id);
            }
        }
        palette[i] = {id, hasWater && isWater(name)};
    }
    if (bits == 0) {
        if (layer) {
            layer->fill(palette.front().id);
            if (hasWater) *hasWater = palette.front().water;
        }
        return true;
    }
    const auto mask = (1U << bits) - 1;
    bool water = false;
    for (std::size_t diskIndex = 0; diskIndex < kSectionBlockCount;) {
        auto word = words.le<std::uint32_t>();
        const auto end = std::min(kSectionBlockCount, diskIndex + blocksPerWord);
        for (; diskIndex < end; ++diskIndex, word >>= bits) {
            const auto index = word & mask;
            if (index >= palette.size()) invalid("Bedrock block index exceeds palette");
            if (layer) {
                const auto local = SubChunkSnapshot::blockIndex(diskIndex >> 8, diskIndex & 15, (diskIndex >> 4) & 15);
                const auto entry = palette[index];
                (*layer)[local] = entry.id;
                water |= entry.water;
            }
        }
    }
    if (hasWater) *hasWater = water;
    return true;
}

} // namespace

namespace {
std::optional<bool> decodeInto(const RawSubChunkRecord& record, SubChunkSnapshot& snapshot) {
    try {
        Cursor input(record.payload);
        const auto version = input.le<std::uint8_t>();
        if (version != 1 && version != 8 && version != 9) {
            return std::nullopt;
        }
        const auto layers = version == 1 ? std::uint8_t{1} : input.le<std::uint8_t>();
        if (version == 9 && input.le<std::int8_t>() != record.key.subChunkY) {
            invalid("Bedrock v9 subchunk Y disagrees with its key");
        }
        bool water = false;
        snapshot.chunkX = record.key.chunkX;
        snapshot.chunkZ = record.key.chunkZ;
        snapshot.sectionY = record.key.subChunkY;
        if (record.key.dimension == 0) snapshot.skyLight.fill(15);
        if (layers == 0) {
            snapshot.mainLayer.fill(kAirMaterialId);
        }
        MaterialIds materials;
        for (unsigned i = 0; i < layers; ++i) {
            Layer* layer = nullptr;
            if (i == 0) {
                layer = &snapshot.mainLayer;
            } else if (i == 1) {
                layer = &snapshot.extraLayer.emplace();
            }
            if (!readLayer(input, version, layer, snapshot, materials, i == 1 ? &water : nullptr)) {
                return std::nullopt;
            }
        }
        if (input.remaining() != 0) {
            invalid("Trailing Bedrock subchunk bytes");
        }
        return water;
    } catch (const SubChunkDecodeError&) {
        throw;
    } catch (const std::runtime_error& error) {
        throw SubChunkDecodeError(error.what());
    }
}
} // namespace

std::optional<DecodedSubChunk> decodeSubChunk(const RawSubChunkRecord& record) {
    DecodedSubChunk result{lod::SubChunkSnapshot(lod::SubChunkSnapshot::OverwriteMainLayer{}), false};
    if (const auto water = decodeInto(record, result.snapshot)) {
        result.hasWaterOverlay = *water;
        return result;
    }
    return {};
}

std::optional<bool> appendDecodedSubChunk(const RawSubChunkRecord& record, std::vector<lod::SubChunkSnapshot>& out) {
    auto& snapshot = out.emplace_back(lod::SubChunkSnapshot::OverwriteMainLayer{});
    try {
        if (auto water = decodeInto(record, snapshot)) return water;
    } catch (...) {
        out.pop_back();
        throw;
    }
    out.pop_back();
    return {};
}

} // namespace horizon::leveldb_importer
