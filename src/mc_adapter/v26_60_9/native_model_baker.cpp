#include "native_model_baker.hpp"
#include "tessera_bridge.hpp"

#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/block/BlockGraphics.h"
#include "mc/client/renderer/block/BlockTessellator.h"
#include "mc/client/renderer/texture/TextureUVCoordinateSet.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/nbt/CompoundTagVariant.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <glm/geometric.hpp>

namespace horizon::mc::v26_60_9 {
namespace {
struct SuppressTesseraRules {
    SuppressTesseraRules() { tessera_bridge::suppress(true); }
    ~SuppressTesseraRules() { tessera_bridge::suppress(false); }
};

// Work only on private CPU buffers. No engine-owned chunk mesh or GPU upload enters the LOD worker.
lod::BlockModel readModel(BlockTessellator& baker, const Block& block, const BlockPos& pos,
                          int variant, bool plant) {
    const auto* graphics = BlockGraphics::getForBlock(block);
    if (!graphics) return {};
    const auto& rect = graphics->getTexture(0,variant);
    if (!(float(rect._u1)>float(rect._u0) && float(rect._v1)>float(rect._v0))) return {};
    *baker.mFixedTexture=rect;
    baker.mFixedTexture->_u0=0.f; baker.mFixedTexture->_v0=0.f;
    baker.mFixedTexture->_u1=1.f; baker.mFixedTexture->_v1=1.f;
    baker.mUseFixedTexture=true;
    Tessellator buffer(std::weak_ptr<mce::BufferResourceService>{});
    buffer.begin({},mce::PrimitiveMode::QuadList,128,false);
    const bool emitted = baker.tessellateInWorld(buffer,block,pos,true);
    const auto& positions = *buffer.mMeshData->mPositions;
    const auto& texcoords = *buffer.mMeshData->mTextureUVs[0];
    if (!emitted || positions.empty() || positions.size()%4 || positions.size()>2048 ||
        texcoords.size() != positions.size()) return {};
    std::array<int,3> base{};
    const int axes[]{pos.x,pos.y,pos.z};
    for (int i=0;i<3;++i) {
        bool valid = false;
        for (int offset : {axes[i], axes[i]&15, 0}) {
            if (std::ranges::all_of(positions,[&](const auto& p) {
                return std::isfinite(p[i]) && p[i]-offset >= -0.15f && p[i]-offset <= 1.15f;
            })) { base[i]=offset; valid=true; break; }
        }
        if (!valid) return {};
    }
    lod::BlockModel model;
    for (std::size_t start=0; start<positions.size(); start+=4) {
        const auto normal = glm::cross(positions[start+1]-positions[start],positions[start+2]-positions[start]);
        const float length = glm::length(normal);
        if (!(length>0)) continue;
        lod::BlockModelFace face{};
        for (int i=0;i<3;++i) face.normal[i]=static_cast<std::int8_t>(std::lround(normal[i]*127/length));
        face.doubleSided=plant;
        for (unsigned j=0;j<4;++j) {
            const auto& p=positions[start+j];
            for (int i=0;i<3;++i) face.corners[j][i]=static_cast<std::int16_t>(std::lround((p[i]-base[i])*16));
            const float uv[]{texcoords[start+j].x,texcoords[start+j].y};
            for (unsigned axis=0;axis<2;++axis) {
                if (!std::isfinite(uv[axis]) || uv[axis]<-0.025f || uv[axis]>1.025f) return {};
                face.uv[j][axis]=static_cast<std::uint8_t>(std::lround(std::clamp(uv[axis],0.f,1.f)*255));
            }
        }
        model.push_back(face);
    }
    if (!plant) {
        // The top of these two solid models is unambiguous. Match the LOD index winding once per template.
        const auto top=std::ranges::find_if(model,[](const auto& face) {
            return std::ranges::all_of(face.corners,[](const auto& point){return point[1]==16;}) &&
                std::abs(face.normal[1])==127;
        });
        if (top==model.end()) return {};
        const bool nativeOrderFacesOut = top->normal[1]>0;
        for (auto& face:model) {
            if (nativeOrderFacesOut) {
                std::swap(face.corners[1],face.corners[3]);
                std::swap(face.uv[1],face.uv[3]);
            } else {
                for (auto& n:face.normal) n=static_cast<std::int8_t>(-n);
            }
        }
    }
    return model;
}

unsigned fenceEnds(const lod::BlockModel& model) {
    unsigned ends=0;
    for (const auto& face:model) for (const auto& v:face.corners)
        ends |= (v[0]==0) | (v[0]==16)<<1 | (v[2]==0)<<2 | (v[2]==16)<<3;
    return ends;
}

// Inspect the extreme horizontal surface. Its four quadrant centers identify the narrow tread.
unsigned stairOccupancy(const lod::BlockModel& model, bool top) {
    unsigned bits=0;
    for (const auto& face:model) {
        if (!std::ranges::all_of(face.corners,[&](const auto& p){return p[1]==(top?0:16);})) continue;
        int x0=16,x1=0,z0=16,z1=0;
        for (const auto& p:face.corners) {
            x0=std::min(x0,int(p[0])); x1=std::max(x1,int(p[0]));
            z0=std::min(z0,int(p[2])); z1=std::max(z1,int(p[2]));
        }
        for (unsigned q=0;q<4;++q) {
            const int x=4+8*(q&1), z=4+8*(q>>1);
            if (x>x0 && x<x1 && z>z0 && z<z1) bits |= 1u<<q;
        }
    }
    return bits ? (top?0xf0|bits:0xf|(bits<<4)) : 0;
}
}

std::shared_ptr<const lod::NativeBlockModels> bakeNativeBlockModels(
    BlockSource& region, const BlockPos& pos, const std::function<void(std::string_view)>& log, bool stairsOnly) {
    SuppressTesseraRules const suppress;
    const auto start=std::chrono::steady_clock::now();
    auto models=std::make_shared<lod::NativeBlockModels>();
    auto baker=std::make_unique<BlockTessellator>(&region);
    baker->setRegion(region);
    std::array<unsigned,3> seen{}, counts{};
    const std::array<const char*,3> names{"minecraft:wheat","minecraft:oak_fence","minecraft:oak_stairs"};
    for (unsigned kind=stairsOnly ? 2 : 0;kind<names.size();++kind) {
        auto base=Block::tryGetFromRegistry(HashedString(names[kind]));
        if (!base) continue;
        base->getBlockType().forEachBlockPermutation([&](const Block& block) {
            if (++seen[kind]>256) return false;
            const auto tag=block.mSerializationId->mTags.find("states");
            if (tag==block.mSerializationId->mTags.end() || tag->second.index()!=Tag::Compound) return true;
            const auto& states=tag->second.get<CompoundTag>().mTags;
            const auto number=[&](const char* name) -> int {
                auto it=states.find(name);
                if (it==states.end()) return 0;
                if (it->second.index()==Tag::Int) return it->second.get<IntTag>().data;
                if (it->second.index()==Tag::Byte) return it->second.get<ByteTag>().data;
                return 0;
            };
            const bool top = kind == 2 && number("upside_down_bit") != 0;
            const unsigned state = kind == 2 ? (number("weirdo_direction") & 3) | (top ? 4 : 0) : 0;
            unsigned cornerShape{};
            if (kind == 2) {
                const auto corner = states.find("minecraft:corner");
                if (corner != states.end() && corner->second.index() == Tag::String)
                    cornerShape = lod::stairCornerShape(state, corner->second.get_ref<const std::string&>());
                if (stairsOnly && (!lod::hasStairCorner(cornerShape) || models->stairOccupancy[cornerShape] != 0))
                    return true;
            }
            const int stage=kind==0?std::clamp(number("growth"),0,7):0;
            auto model=readModel(*baker,block,pos,stage,kind==0);
            if (model.empty()) return true;
            unsigned key=lod::wheatShape(stage);
            if (kind==1) key=lod::nativeFenceKey(fenceEnds(model));
            if (kind==2) {
                const auto mask = stairOccupancy(model, top);
                if (!mask) return true;
                if (lod::hasStairCorner(cornerShape))
                    models->stairOccupancy[cornerShape] = static_cast<std::uint8_t>(mask);
                if (stairsOnly) { ++counts[kind]; return true; }
                key=lod::nativeStairKey(state,mask);
            }
            if (models->models.try_emplace(key,std::move(model)).second) ++counts[kind];
            return true;
        });
    }
    if (log) log(std::format("Bedrock model bake: wheat={}/{} oak_fence={}/{} oak_stairs={}/{} storedCorners={} time={:.1f}ms",
        counts[0],seen[0],counts[1],seen[1],counts[2],seen[2],
        std::ranges::count_if(models->stairOccupancy,[](auto mask){return mask!=0;}),
        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()));
    return models;
}
}
