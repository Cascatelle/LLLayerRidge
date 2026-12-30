#include "snapshot_adapter.hpp"
#include "section_read_lock.hpp"

#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/deps/core/string/HashedString.h"
#include <algorithm>
#include "mc/world/level/block/Block.h"
#include "mc/deps/nbt/CompoundTagVariant.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/ChunkSource.h"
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

using LightBytes = std::array<std::uint8_t,2048>;
std::uint8_t lightAt(const LightBytes& storage, std::uint16_t index) noexcept {
    const auto value = storage[index >> 1U];
    return static_cast<std::uint8_t>((index & 1U) ? value >> 4U : value & 0x0fU);
}

// A uniform nibble array has the same value on every interior face. Neighbor sections
// still contribute their own light in the border pass below.
std::optional<std::uint8_t> uniformLight(const LightBytes* storage, std::uint8_t fallback) {
    if (!storage) return fallback;
    const auto& bytes = *storage;
    const auto first = bytes.front();
    if ((first & 15u) == (first >> 4u) &&
        std::all_of(bytes.begin() + 1, bytes.end(), [first](auto v){ return v == first; }))
        return static_cast<std::uint8_t>(first & 15u);
    return std::nullopt;
}

std::uint8_t surfaceLight(const LightBytes& storage, std::uint16_t index, bool solid) noexcept {
    auto value = lightAt(storage,index);
    if (!solid || value == 15) return value;
    // Opaque blocks can contain zero light even when the air touching their faces is sunlit.
    for (const unsigned shift : {0u,4u,8u}) {
        const auto coord = (index >> shift) & 15u;
        const auto step = 1u << shift;
        if (coord) value = std::max(value,lightAt(storage,static_cast<std::uint16_t>(index-step)));
        if (coord < 15) value = std::max(value,lightAt(storage,static_cast<std::uint16_t>(index+step)));
        if (value == 15) break;
    }
    return value;
}

struct Material {
    std::uint16_t id{lod::kUnknownMaterialId};
    bool water{};
    std::uint8_t emission{};
};

std::uint8_t blockShape(const Block& block, std::string_view name) {
    const auto decor = lod::decorBoxShape(name);
    if (decor && decor != lod::kLadderShape && decor != lod::kCampfireShape) return decor;
    if (name.ends_with("_wall")) return lod::kWallShape;
    const bool stairs = name.ends_with("_stairs");
    if (!decor && name != "minecraft:oak_fence" && name != "minecraft:wheat" && !lod::isFenceGate(name) && !lod::isLantern(name) && !lod::isAnvil(name) && !lod::isTorch(name) && name != "minecraft:bamboo" && !lod::isChain(name) && !lod::isChorus(name) && !stairs && !lod::isSingleSlab(name) && name != "minecraft:snow_layer" && name != "minecraft:portal" && !lod::isTrapdoor(name) && name != "minecraft:end_rod" && !lod::isGrassPlant(name) && !lod::isTallFlower(name) && !lod::isPillar(name) && !lod::isWaterBlock(name) && name != "minecraft:seagrass") return 0;
    const auto& root = *block.mSerializationId;
    const auto found = root.mTags.find("states");
    if (found == root.mTags.end() || found->second.index() != Tag::Compound) return decor;
    const auto& states = found->second.get<CompoundTag>().mTags;
    if (decor == lod::kCampfireShape) {
        const auto it = states.find("extinguished");
        return it != states.end() && it->second.index() == Tag::Byte && it->second.get<ByteTag>().data ?
            lod::kExtinguishedCampfireShape : lod::kCampfireShape;
    }
    if (name == "minecraft:wheat") {
        const auto it = states.find("growth");
        return lod::wheatShape(it != states.end() && it->second.index() == Tag::Int ? it->second.get<IntTag>().data : 0);
    }
    if (lod::isFenceGate(name)) {
        const auto bit = [&](const char* n) {
            const auto it = states.find(n);
            return it != states.end() && it->second.index() == Tag::Byte && it->second.get<ByteTag>().data;
        };
        const auto cardinal = states.find("minecraft:cardinal_direction"), legacy = states.find("direction");
        return lod::gateShape(cardinal != states.end() && cardinal->second.index() == Tag::String ?
            cardinal->second.get_ref<const std::string&>() : std::string_view{},
            legacy != states.end() && legacy->second.index() == Tag::Int ? legacy->second.get<IntTag>().data : 0,
            bit("open_bit"),bit("in_wall_bit"));
    }
    if (lod::isLantern(name)) {
        const auto it = states.find("hanging");
        return it != states.end() && it->second.index() == Tag::Byte && it->second.get<ByteTag>().data ?
            lod::kHangingLanternShape : lod::kLanternShape;
    }
    if (decor == lod::kLadderShape || name == "minecraft:bamboo" || lod::isChain(name) || lod::isTorch(name) || lod::isAnvil(name)) {
        const auto state = [&](const char* key) -> std::string_view {
            const auto it = states.find(key);
            if (it == states.end() || it->second.index() != Tag::String) return {};
            return it->second.get_ref<const std::string&>();
        };
        if (decor == lod::kLadderShape) {
            const auto facing = states.find("facing_direction");
            return lod::ladderShape(state("minecraft:cardinal_direction"),
                facing != states.end() && facing->second.index() == Tag::Int ? facing->second.get<IntTag>().data : 2);
        }
        if (lod::isAnvil(name)) {
            const auto facing = state("minecraft:cardinal_direction");
            return lod::kAnvilShape + (facing == "east" || facing == "west");
        }
        if (lod::isTorch(name)) return lod::torchShape(state("torch_facing_direction"));
        if (lod::isChain(name)) return lod::kChainShape + (lod::pillarShape(state("pillar_axis")) & 3);
        return lod::bambooShape(state("bamboo_stalk_thickness") == "thick", state("bamboo_leaf_size"));
    }
    if (name=="minecraft:chorus_plant" || name=="minecraft:oak_fence") {
        std::uint8_t mask{};
        for (unsigned d=0;d<lod::chorusConnections.size();++d) {
            const auto it=states.find(std::string(lod::chorusConnections[d]));
            if (it!=states.end() && it->second.index()==Tag::Byte) {
                mask|=0x40;
                if (it->second.get<ByteTag>().data) mask|=std::uint8_t(1u<<d);
            }
        }
        if (name=="minecraft:oak_fence" && (mask&0x40))
            return lod::connectedFenceShape((mask&3) | ((mask>>2)&12));
        return mask;
    }
    if (name=="minecraft:chorus_flower") {
        const auto it=states.find("age");
        return it!=states.end() && it->second.index()==Tag::Int && it->second.get<IntTag>().data>=5 ?
            lod::kDeadChorusFlower : lod::kChorusFlower;
    }
    if (name == "minecraft:seagrass") {
        const auto it = states.find("sea_grass_type");
        return it != states.end() && it->second.index() == Tag::String ?
            lod::seagrassShape(it->second.get_ref<const std::string&>()) : lod::kSeagrassShape;
    }
    if (lod::isWaterBlock(name)) {
        const auto it = states.find("liquid_depth");
        return it != states.end() && it->second.index() == Tag::Int ? lod::waterShape(it->second.get<IntTag>().data) : 0;
    }
    if (lod::isPillar(name)) {
        const auto it = states.find("pillar_axis");
        return it != states.end() && it->second.index() == Tag::String ?
            lod::pillarShape(it->second.get_ref<const std::string&>()) : 0;
    }
    if (lod::isGrassPlant(name) || lod::isTallFlower(name)) {
        const auto it = states.find("upper_block_bit");
        return 0xc0 | (it != states.end() && it->second.index() == Tag::Byte && it->second.get<ByteTag>().data != 0);
    }
    if (name == "minecraft:portal") {
        const auto axis = states.find("portal_axis");
        return axis != states.end() && axis->second.index() == Tag::String &&
            axis->second.get_ref<const std::string&>() == "z" ? 0x93 : 0x92;
    }
    bool upper = false;
    int height = -1;
    if (const auto it = states.find("minecraft:vertical_half"); it != states.end() && it->second.index() == Tag::String)
        upper = it->second.get_ref<const std::string&>() == "top";
    else if (const auto legacy = states.find((stairs || lod::isTrapdoor(name)) ? "upside_down_bit" : "top_slot_bit");
             legacy != states.end() && legacy->second.index() == Tag::Byte)
        upper = legacy->second.get<ByteTag>().data != 0;
    if (const auto it = states.find("height"); it != states.end() && it->second.index() == Tag::Int)
        height = it->second.get<IntTag>().data;
    int direction = -1;
    if (const auto it = states.find("weirdo_direction"); it != states.end() && it->second.index() == Tag::Int)
        direction = it->second.get<IntTag>().data;
    if (lod::isTrapdoor(name)) {
        const auto opened = states.find("open_bit"), facing = states.find("direction");
        return lod::trapdoorShape(opened != states.end() && opened->second.index() == Tag::Byte &&
            opened->second.get<ByteTag>().data, upper, facing != states.end() && facing->second.index() == Tag::Int ?
            facing->second.get<IntTag>().data : 0);
    }
    if (name == "minecraft:end_rod") {
        const auto facing = states.find("facing_direction");
        return 0xb0 + (facing != states.end() && facing->second.index() == Tag::Int ?
            std::clamp(facing->second.get<IntTag>().data, 0, 5) : 1);
    }
    const auto shape = lod::verticalShape(name, upper, height, direction);
    if (name == "minecraft:oak_stairs" && lod::isStairShape(shape)) {
        const auto corner = states.find("minecraft:corner");
        if (corner != states.end() && corner->second.index() == Tag::String)
            return lod::stairCornerShape(shape,corner->second.get_ref<const std::string&>());
    }
    return shape;
}

struct CachedBlockMeta {
    std::string name;
    std::uint32_t canonicalId{};
    std::uint8_t shape{};
    bool airOrInvisible{};
    bool placeholder{};
    bool water{};
    std::uint8_t emission{};
};

const CachedBlockMeta& cachedBlockMeta(const Block& block) {
    // Verify live block type name on hit and own the string so Add-On / custom-block reloads never dangle.
    thread_local std::unordered_map<const Block*, CachedBlockMeta> cache;
    struct CanonicalHash {
        std::size_t operator()(const std::pair<std::string, std::uint8_t>& key) const noexcept {
            return std::hash<std::string_view>{}(key.first) ^ key.second;
        }
    };
    // Keep canonical IDs stable when the pointer cache is cleared.
    thread_local std::unordered_map<std::pair<std::string, std::uint8_t>, std::uint32_t, CanonicalHash> ids;
    const std::string_view name = block.getTypeName();
    if (const auto it = cache.find(&block); it != cache.end() && it->second.name == name) {
        return it->second;
    }
    if (cache.size() >= 8192) {
        cache.clear();
    }
    CachedBlockMeta meta{};
    meta.name.assign(name);
    meta.placeholder = name == "minecraft:client_request_placeholder_block";
    meta.airOrInvisible = block.isAir() || lod::isInvisibleTechnicalBlock(name);
    if (!meta.placeholder && !meta.airOrInvisible) {
        meta.shape = blockShape(block, name);
        const auto next = static_cast<std::uint32_t>(ids.size());
        meta.canonicalId = ids.try_emplace({meta.name, meta.shape}, next).first->second;
        meta.water = name == "minecraft:water" || name == "minecraft:flowing_water";
    }
    if (!block.isAir()) {
        meta.emission = block.getBlockType().getLightEmission(block).mValue;
    }
    auto [it, inserted] = cache.insert_or_assign(&block, std::move(meta));
    return it->second;
}

struct PaletteScratch {
    struct BlockEntry {
        const Block* block{};
        Material material{};
        std::uint32_t generation{};
    };
    struct IdEntry {
        std::uint16_t materialId{};
        std::uint32_t generation{};
    };
    std::array<BlockEntry, 512> blocks{};
    std::vector<IdEntry> ids;
    std::uint32_t generation{};

    void beginSection() {
        if (++generation != 0) return;
        for (auto& entry : blocks) entry.generation = 0;
        for (auto& entry : ids) entry.generation = 0;
        generation = 1;
    }
};

class SectionPalette {
public:
    explicit SectionPalette(lod::SubChunkSnapshot& snapshot) : snapshot_(snapshot), scratch_(scratch()) {
        scratch_.beginSection();
    }

    Material get(const Block& block) {
        if (&block == previous_) return previousMaterial_;
        const auto possibleSlot = (reinterpret_cast<std::uintptr_t>(&block) >> 4U) & (scratch_.blocks.size() - 1);
        auto slot = possibleSlot;
        while (true) {
            auto& entry = scratch_.blocks[slot];
            if (entry.generation != scratch_.generation) {
                const auto material = resolve(block);
                // Bound the load factor. Rare palettes with more keys still use canonical IDs.
                if (cachedBlocks_ < scratch_.blocks.size() * 3 / 4) {
                    entry = {&block, material, scratch_.generation};
                    ++cachedBlocks_;
                }
                return remember(block, material);
            }
            if (entry.block == &block) return remember(block, entry.material);
            slot = (slot + 1) & (scratch_.blocks.size() - 1);
        }
    }

private:
    static PaletteScratch& scratch() {
        thread_local PaletteScratch scratch;
        return scratch;
    }

    Material resolve(const Block& block) {
        const auto& meta = cachedBlockMeta(block);
        if (meta.placeholder) return {lod::kUnknownMaterialId, false, meta.emission};
        if (meta.airOrInvisible) return {lod::kAirMaterialId, false, meta.emission};
        if (meta.canonicalId >= scratch_.ids.size()) scratch_.ids.resize(std::size_t(meta.canonicalId) + 1);
        auto& entry = scratch_.ids[meta.canonicalId];
        if (entry.generation != scratch_.generation) {
            const auto id = static_cast<std::uint16_t>(snapshot_.materialPalette.size());
            snapshot_.materialPalette.emplace_back(meta.name);
            snapshot_.materialShapes.push_back(meta.shape);
            entry = {id, scratch_.generation};
        }
        return {entry.materialId, meta.water, meta.emission};
    }

    Material remember(const Block& block, Material material) {
        previous_ = &block;
        return previousMaterial_ = material;
    }

    lod::SubChunkSnapshot& snapshot_;
    PaletteScratch& scratch_;
    const Block* previous_{};
    Material previousMaterial_{};
    std::size_t cachedBlocks_{};
};

} // namespace

LightNeighbors lightNeighbors(ChunkSource& source, const ChunkPos& p) {
    return {source.getAvailableChunk({p.x-1,p.z}), source.getAvailableChunk({p.x+1,p.z}),
            source.getAvailableChunk({p.x,p.z-1}), source.getAvailableChunk({p.x,p.z+1})};
}

void captureSubChunkSnapshot(const LevelChunk& chunk, const SubChunk& subChunk,
                             std::int32_t dimensionId, std::int64_t worldEpoch, std::uint64_t revision,
                             lod::SubChunkSnapshot& out, SubChunkCopyStats& stats, SectionReadLock& guard, const LightNeighbors& neighbors,
                             bool readBorderLight) {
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
    const auto* skyStorage = subChunk.mSkyLight.get();
    const auto* blockStorage = subChunk.mBlockLight.get();
    stats.hasMainLayer = main != nullptr;
    stats.hasExtraLayer = extra != nullptr;
    stats.hasSkyLight = skyStorage != nullptr;
    stats.hasBlockLight = blockStorage != nullptr;
    stats.hasMaxSkyLight = subChunk.mHasMaxSkyLight;
    if (skyStorage == nullptr && stats.hasMaxSkyLight) {
        out.skyLight.fill(15);
    }

    // The game's placeholder query may inspect the standard layer.
    out.isPlaceholder = subChunk.mSubChunkState == SubChunk::SubChunkState::NeedsRequest ||
                        (stats.initialized && main != nullptr && subChunk.isPlaceHolderSubChunk());
    if (stats.initialized && !out.isPlaceholder && !main && !extra &&
        chunk.mLoadState->load() == ChunkState::Loaded) {
        out.mainLayer.fill(lod::kAirMaterialId);
        stats.mainAirBlocks = lod::kSectionBlockCount;
        stats.knownAir = true;
        return;
    }
    if (!stats.initialized || main == nullptr || out.isPlaceholder) {
        stats.unknownBlocks = static_cast<std::uint32_t>(lod::kSectionBlockCount);
        return;
    }

    // Block permutations are immutable registry entries. Only the layer storage and
    // nibble arrays belong to the mutable subchunk.
    struct RawLayer {
        std::array<const Block*, lod::kSectionBlockCount> blocks;
        bool uniform;
        void copy(const SubChunkStorage<Block>& storage) {
            uniform = storage.getType() == SubChunkStorageUnit::Type::Paletted0;
            const unsigned size = uniform ? 1 : blocks.size();
            for (unsigned i=0; i<size; ++i) blocks[i] = &storage.getElement(i);
        }
    };
    RawLayer rawMain, rawExtra;
    rawMain.copy(*main);
    bool hasExtra = extra != nullptr;
    if (hasExtra) rawExtra.copy(*extra);
    LightBytes rawSky, rawLamp;
    if (skyStorage) std::ranges::copy(*skyStorage->mLightValues,rawSky.begin());
    if (blockStorage) std::ranges::copy(*blockStorage->mLightValues,rawLamp.begin());
    const auto* skyLight = skyStorage ? &rawSky : nullptr;
    const auto* blockLight = blockStorage ? &rawLamp : nullptr;
    guard.release();

    SectionPalette palette(out);
    const auto mainUniform = rawMain.uniform ? std::optional{palette.get(*rawMain.blocks[0])} : std::nullopt;
    const auto extraUniform = hasExtra && rawExtra.uniform ? std::optional{palette.get(*rawExtra.blocks[0])} : std::nullopt;
    if (extraUniform && extraUniform->id == lod::kAirMaterialId) hasExtra = false;
    const bool mainAir = mainUniform && mainUniform->id == lod::kAirMaterialId;
    if (mainAir && !hasExtra && !skyLight && !blockLight && mainUniform->emission == 0) {
        out.mainLayer.fill(lod::kAirMaterialId);
        stats.mainAirBlocks = lod::kSectionBlockCount;
        stats.knownAir = true;
        return;
    }

    // Only solid main-layer cells consume neighboring light. Keep local light in air.
    // Section storage is resolved through the chunk API while its owner is held.
    std::array<std::array<std::uint8_t,256>,6> border;
    std::array<bool,6> hasBorder{};
    for (unsigned face = 0; readBorderLight && !mainAir && face < 6; ++face) {
        auto* adjacent = face < 4 ? neighbors[face].get() : const_cast<LevelChunk*>(&chunk);
        if (!adjacent) continue;
        const auto state = adjacent->mLoadState->load();
        if (state != ChunkState::LightingFinished && state != ChunkState::Loaded) continue;
        const short y = static_cast<short>(int(out.sectionY) + (face == 4 ? -1 : face == 5 ? 1 : 0));
        auto* next = adjacent->getSubChunk(y);
        if (!next || next == &subChunk) continue;
        SectionReadLock lock(*next->mWriteLock);
        if (!lock) { stats.borderLightContended = true; return; }
        if (!next->mIsInitialized || next->mAbsoluteIndex != y ||
            next->mSubChunkState == SubChunk::SubChunkState::NeedsRequest ||
            (next->mBlocksReadPtr[0] && next->isPlaceHolderSubChunk())) continue;
        const auto* sky = next->mSkyLight.get();
        const auto* lamp = next->mBlockLight.get();
        if (!sky && !lamp && !next->mHasMaxSkyLight) continue;
        hasBorder[face] = true;
        const unsigned opposite = (face & 1u) ? 0u : 15u;
        for (unsigned v = 0; v < 16; ++v) for (unsigned u = 0; u < 16; ++u) {
            const auto src = face < 2 ? bedrockIndex(opposite,v,u) :
                face < 4 ? bedrockIndex(u,v,opposite) : bedrockIndex(u,opposite,v);
            const unsigned skyValue = sky ? lightAt(*sky->mLightValues,src) : (next->mHasMaxSkyLight ? 15u : 0u);
            border[face][v*16+u] = static_cast<std::uint8_t>((skyValue << 4) | (lamp ? lightAt(*lamp->mLightValues,src) : 0));
        }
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
    if (hasExtra) {
        out.extraLayer.emplace();
    }
    const auto flatSky = uniformLight(skyLight, stats.hasMaxSkyLight ? 15 : 0);
    const auto flatLamp = uniformLight(blockLight, 0);
    if (flatSky) out.skyLight.fill(*flatSky);
    bool extraAllAir = true;
    if (mainUniform && (!hasExtra || extraUniform) && flatSky && flatLamp) {
        const auto& block = *mainUniform;
        out.mainLayer.fill(block.id);
        const auto overlay = hasExtra ? *extraUniform : Material{lod::kAirMaterialId};
        if (hasExtra) out.extraLayer->fill(overlay.id);
        out.blockLight.fill(std::max({block.emission, overlay.emission, *flatLamp}));
        stats.mainAirBlocks = block.id == lod::kAirMaterialId ? lod::kSectionBlockCount : 0;
        stats.mainWaterBlocks = block.water ? lod::kSectionBlockCount : 0;
        stats.extraWaterBlocks = overlay.water ? lod::kSectionBlockCount : 0;
        stats.unknownBlocks = block.id == lod::kUnknownMaterialId || overlay.id == lod::kUnknownMaterialId
            ? lod::kSectionBlockCount : 0;
        extraAllAir = overlay.id == lod::kAirMaterialId;
    } else {
        for (std::size_t x = 0; x < lod::kSectionSize; ++x) {
            for (std::size_t z = 0; z < lod::kSectionSize; ++z) {
                for (std::size_t y = 0; y < lod::kSectionSize; ++y) {
                    const auto source = bedrockIndex(x, y, z);
                    const auto dest = lod::SubChunkSnapshot::blockIndex(x, y, z);
                    const auto block = mainUniform ? *mainUniform : palette.get(*rawMain.blocks[source]);
                    out.mainLayer[dest] = block.id;
                    out.blockLight[dest] = std::max(block.emission, flatLamp.value_or(0));
                    stats.mainAirBlocks += block.id == lod::kAirMaterialId;
                    stats.mainWaterBlocks += block.water;
                    bool unknown = block.id == lod::kUnknownMaterialId;
                    if (hasExtra) {
                        const auto overlay = extraUniform ? *extraUniform : palette.get(*rawExtra.blocks[source]);
                        out.blockLight[dest] = std::max(out.blockLight[dest],overlay.emission);
                        (*out.extraLayer)[dest] = overlay.id;
                        stats.extraWaterBlocks += overlay.water;
                        extraAllAir = extraAllAir && overlay.id == lod::kAirMaterialId;
                        unknown = unknown || overlay.id == lod::kUnknownMaterialId;
                    }
                    stats.unknownBlocks += unknown;
                    if (!flatSky) {
                        out.skyLight[dest] = surfaceLight(*skyLight, source, block.id != lod::kAirMaterialId);
                    }
                    if (!flatLamp) {
                        out.blockLight[dest] = std::max(out.blockLight[dest],surfaceLight(*blockLight, source, block.id != lod::kAirMaterialId));
                    }
                }
            }
        }
    }
    for (unsigned face = 0; face < 6; ++face) {
        if (!hasBorder[face]) continue;
        const unsigned edge = (face & 1u) ? 15u : 0u;
        for (unsigned v = 0; v < 16; ++v) {
            for (unsigned u = 0; u < 16; ++u) {
                const auto dest = face < 2 ? lod::SubChunkSnapshot::blockIndex(edge,v,u) :
                    face < 4 ? lod::SubChunkSnapshot::blockIndex(u,v,edge) : lod::SubChunkSnapshot::blockIndex(u,edge,v);
                if (out.mainLayer[dest] == lod::kAirMaterialId) continue;
                const auto light = border[face][v*16+u];
                out.skyLight[dest] = std::max(out.skyLight[dest],static_cast<std::uint8_t>(light >> 4));
                out.blockLight[dest] = std::max(out.blockLight[dest],static_cast<std::uint8_t>(light & 15));
            }
        }
    }
    stats.knownAir = stats.mainAirBlocks == lod::kSectionBlockCount && extraAllAir;
}

} // namespace horizon::mc::v26_60_9
