#include "snapshot_adapter.hpp"

#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/deps/core/string/HashedString.h"
#include <algorithm>
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/chunk/SubChunkBrightnessStorage.h"
#include "mc/world/level/chunk/SubChunkStorage.h"

#include <string_view>
#include <unordered_map>

namespace horizon::mc::v26_60_9 {
namespace {

constexpr std::uint16_t bedrockIndex(std::size_t x, std::size_t y, std::size_t z) noexcept {
    return static_cast<std::uint16_t>((x << 8U) | (z << 4U) | y);
}

// Bedrock storage advances Y first. The lod_core snapshot advances X first.
static_assert(bedrockIndex(1, 2, 3) == 0x132);
static_assert(lod::SubChunkSnapshot::blockIndex(1, 2, 3) == 0x231);
static_assert(bedrockIndex(15, 15, 15) == lod::kSectionBlockCount - 1);

std::uint8_t lightAt(const SubChunkBrightnessStorage& storage, std::uint16_t index) noexcept {
    const auto value = (*storage.mLightValues)[index >> 1U];
    return static_cast<std::uint8_t>((index & 1U) ? value >> 4U : value & 0x0fU);
}

struct Material {
    std::uint16_t id{lod::kUnknownMaterialId};
    bool water{};
};

class SectionPalette {
public:
    explicit SectionPalette(lod::SubChunkSnapshot& snapshot) : snapshot_(snapshot) {}

    Material get(const Block& block) {
        if (&block == previous_) return previousMaterial_;
        auto& cached = blocks_.try_emplace(&block).first->second;
        if (cached.has_value()) {
            previous_ = &block;
            return previousMaterial_ = *cached;
        }
        const std::string_view name = block.getTypeName();
        const auto [entry, inserted] = materials_.try_emplace(name);
        if (inserted && name != "minecraft:client_request_placeholder_block") {
            auto& material = entry->second;
            if (block.isAir()) {
                material.id = lod::kAirMaterialId;
            } else {
                material.id = static_cast<std::uint16_t>(snapshot_.materialPalette.size());
                material.water = name == "minecraft:water" || name == "minecraft:flowing_water";
                snapshot_.materialPalette.emplace_back(name);
            }
        }
        cached = entry->second;
        previous_ = &block;
        return previousMaterial_ = entry->second;
    }

private:
    lod::SubChunkSnapshot& snapshot_;
    const Block* previous_{};
    Material previousMaterial_;
    std::unordered_map<const Block*, std::optional<Material>> blocks_;
    std::unordered_map<std::string_view, Material> materials_;
};

} // namespace

void captureSubChunkSnapshot(const LevelChunk& chunk, const SubChunk& subChunk,
                             std::int32_t dimensionId, std::int64_t worldEpoch, std::uint64_t revision,
                             lod::SubChunkSnapshot& out, SubChunkCopyStats& stats) {
    out = {};
    const auto& position = *chunk.mPosition;
    out.chunkX = position.x;
    out.chunkZ = position.z;
    out.sectionY = subChunk.mAbsoluteIndex;

    stats = {};
    stats.dimensionId = dimensionId;
    stats.worldEpoch = worldEpoch;
    stats.revision = revision;
    stats.subChunkState = static_cast<std::int32_t>(subChunk.mSubChunkState);
    stats.renderTrackingVersion = subChunk.mRenderChunkTrackingVersionNumber;
    stats.initialized = subChunk.mIsInitialized;

    const auto* main = subChunk.mBlocksReadPtr[0];
    const auto* extra = subChunk.mBlocksReadPtr[1];
    const auto* skyLight = subChunk.mSkyLight.get();
    const auto* blockLight = subChunk.mBlockLight.get();
    stats.hasMainLayer = main != nullptr;
    stats.hasExtraLayer = extra != nullptr;
    stats.hasSkyLight = skyLight != nullptr;
    stats.hasBlockLight = blockLight != nullptr;
    stats.hasMaxSkyLight = subChunk.mHasMaxSkyLight;
    if (skyLight == nullptr && stats.hasMaxSkyLight) {
        out.skyLight.fill(15);
    }

    // The game's placeholder query may inspect the standard layer.
    out.isPlaceholder = subChunk.mSubChunkState == SubChunk::SubChunkState::NeedsRequest ||
                        (stats.initialized && main != nullptr && subChunk.isPlaceHolderSubChunk());
    if (!stats.initialized || main == nullptr || out.isPlaceholder) {
        stats.unknownBlocks = static_cast<std::uint32_t>(lod::kSectionBlockCount);
        return;
    }

    for (int z = 0; z < 16; z += 4) {
        for (int x = 0; x < 16; x += 4) {
            const ChunkBlockPos pos{BlockPos{x + 2, out.sectionY * 16 + 8, z + 2}, static_cast<short>(chunk.mMin->y)};
            const auto& name = chunk.getBiome(pos).mHash->getString();
            auto found = std::ranges::find(out.biomePalette, name);
            const auto id = static_cast<std::uint16_t>(found - out.biomePalette.begin());
            if (found == out.biomePalette.end()) out.biomePalette.push_back(name);
            for (int dz = 0; dz < 4; ++dz) std::fill_n(out.biomeIds.begin() + (z + dz) * 16 + x, 4, id);
        }
    }
    SectionPalette palette(out);
    if (extra != nullptr) {
        out.extraLayer.emplace();
    }
    bool extraAllAir = true;
    for (std::size_t x = 0; x < lod::kSectionSize; ++x) {
        for (std::size_t z = 0; z < lod::kSectionSize; ++z) {
            for (std::size_t y = 0; y < lod::kSectionSize; ++y) {
                const auto source = bedrockIndex(x, y, z);
                const auto dest = lod::SubChunkSnapshot::blockIndex(x, y, z);
                const auto block = palette.get(main->getElement(source));
                out.mainLayer[dest] = block.id;
                stats.mainAirBlocks += block.id == lod::kAirMaterialId;
                stats.mainWaterBlocks += block.water;
                bool unknown = block.id == lod::kUnknownMaterialId;
                if (extra != nullptr) {
                    const auto overlay = palette.get(extra->getElement(source));
                    (*out.extraLayer)[dest] = overlay.id;
                    stats.extraWaterBlocks += overlay.water;
                    extraAllAir = extraAllAir && overlay.id == lod::kAirMaterialId;
                    unknown = unknown || overlay.id == lod::kUnknownMaterialId;
                }
                stats.unknownBlocks += unknown;
                if (skyLight != nullptr) {
                    out.skyLight[dest] = lightAt(*skyLight, source);
                }
                if (blockLight != nullptr) {
                    out.blockLight[dest] = lightAt(*blockLight, source);
                }
            }
        }
    }
    stats.knownAir = stats.mainAirBlocks == lod::kSectionBlockCount && extraAllAir;
}

} // namespace horizon::mc::v26_60_9
