#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"

#include "offline_io/binary.hpp"

#include <array>
#include <unordered_map>

namespace horizon::leveldb_importer {
namespace {

using namespace offline_io;
using namespace lod;

constexpr bool isAir(std::string_view name) {
    return name == "minecraft:air" || name == "minecraft:cave_air" || name == "minecraft:void_air";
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

void readCompound(Cursor& input, unsigned depth, std::string_view* blockName = nullptr) {
    for (;;) {
        const auto type = input.le<std::uint8_t>();
        if (type == 0) {
            return;
        }
        const auto name = readString(input);
        if (blockName && name == "name" && type == 8) {
            *blockName = readString(input);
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

std::string_view blockName(Cursor& input) {
    if (input.le<std::uint8_t>() != 10) {
        invalid("Bedrock block palette entry is not an NBT compound");
    }
    static_cast<void>(readString(input)); // Root tag name is normally empty.
    std::string_view result;
    readCompound(input, 0, &result);
    if (result.empty()) {
        invalid("Missing name in Bedrock block palette");
    }
    return result;
}

using Layer = std::array<std::uint16_t, kSectionBlockCount>;

bool readLayer(Cursor& input, std::uint8_t version, Layer* layer, SubChunkSnapshot& snapshot,
    std::unordered_map<std::string_view, std::uint16_t>& materialIds, bool* hasWater) {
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
    std::vector<std::uint16_t> palette;
    palette.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto name = blockName(input);
        std::uint16_t id = kAirMaterialId;
        if (layer && !isAir(name)) {
            if (const auto found = materialIds.find(name); found != materialIds.end()) {
                id = found->second;
            } else {
                if (snapshot.materialPalette.size() >= kUnknownMaterialId) {
                    invalid("Bedrock subchunk material palette exhausted");
                }
                id = static_cast<std::uint16_t>(snapshot.materialPalette.size());
                snapshot.materialPalette.emplace_back(name);
                materialIds.emplace(name, id);
            }
        }
        palette.push_back(id);
    }
    if (bits == 0) {
        if (layer) {
            layer->fill(palette.front());
            if (hasWater) {
                *hasWater = isWater(snapshot.materialPalette[palette.front()]);
            }
        }
        return true;
    }
    const auto mask = (1U << bits) - 1;
    std::uint32_t word{};
    for (std::size_t diskIndex = 0; diskIndex < kSectionBlockCount; ++diskIndex) {
        const auto inWord = diskIndex % blocksPerWord;
        if (inWord == 0) {
            word = words.le<std::uint32_t>();
        }
        const auto index = (word >> (inWord * bits)) & mask;
        if (index >= palette.size()) {
            invalid("Bedrock block index exceeds palette");
        }
        if (layer) {
            const auto local = SubChunkSnapshot::blockIndex(diskIndex >> 8, diskIndex & 15, (diskIndex >> 4) & 15);
            const auto id = palette[index];
            (*layer)[local] = id;
            if (hasWater && !*hasWater) {
                *hasWater = isWater(snapshot.materialPalette[id]);
            }
        }
    }
    return true;
}

} // namespace

std::optional<DecodedSubChunk> decodeSubChunk(const RawSubChunkRecord& record) {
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
        DecodedSubChunk result;
        auto& snapshot = result.snapshot;
        snapshot.chunkX = record.key.chunkX;
        snapshot.chunkZ = record.key.chunkZ;
        snapshot.sectionY = record.key.subChunkY;
        snapshot.skyLight.fill(record.key.dimension == 0 ? std::uint8_t{15} : std::uint8_t{0});
        if (layers == 0) {
            snapshot.mainLayer.fill(kAirMaterialId);
        }
        std::unordered_map<std::string_view, std::uint16_t> materials;
        for (unsigned i = 0; i < layers; ++i) {
            Layer* layer = nullptr;
            if (i == 0) {
                layer = &snapshot.mainLayer;
            } else if (i == 1) {
                layer = &snapshot.extraLayer.emplace();
            }
            if (!readLayer(input, version, layer, snapshot, materials, i == 1 ? &result.hasWaterOverlay : nullptr)) {
                return std::nullopt;
            }
        }
        if (input.remaining() != 0) {
            invalid("Trailing Bedrock subchunk bytes");
        }
        return result;
    } catch (const SubChunkDecodeError&) {
        throw;
    } catch (const std::runtime_error& error) {
        throw SubChunkDecodeError(error.what());
    }
}

} // namespace horizon::leveldb_importer
