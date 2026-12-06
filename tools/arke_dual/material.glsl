#ifndef HORIZON_DUAL_MATERIAL
#define HORIZON_DUAL_MATERIAL
// Semantic classes are private to this include. The raw byte remains the Photon material mask.
const int HB_SOLID=0, HB_WATER=1, HB_PLANT=2, HB_LEAF=3, HB_SAND=4, HB_ICE=5,
          HB_METAL=6, HB_WOOD=7, HB_LAVA=8, HB_EMISSIVE=9, HB_SNOW=10, HB_GLASS=11;
bool hbEmissive(uint id) { return id >= 32u && id <= 63u && id != 46u; }
int hbSemantic(uint id) {
    if (id == 1u) return HB_WATER;
    if (id == 2u || id == 3u || id == 4u || id == 15u) return HB_PLANT;
    if (id == 5u) return HB_LEAF;
    if (id == 7u || id == 9u) return HB_SAND;
    if (id == 8u) return HB_ICE;
    if (id == 13u || id == 27u || id == 28u) return HB_METAL;
    if (id == 30u) return HB_WOOD;
    if (id == 39u) return HB_LAVA;
    if (hbEmissive(id)) return HB_EMISSIVE;
    if (id == 80u) return HB_SNOW;
    if (id >= 81u && id <= 96u) return HB_GLASS;
    return HB_SOLID;
}
#ifdef HB_USE_DH_MATERIALS
// DH categories are supplied by the consuming pack/loader, never assumed to equal Photon IDs.
int hbDhMaterial(uint id) {
    switch (hbSemantic(id)) {
    case HB_WATER: return DH_BLOCK_WATER;
    case HB_PLANT: return DH_BLOCK_GRASS;
    case HB_LEAF: return DH_BLOCK_LEAVES;
    case HB_SAND: return DH_BLOCK_SAND;
    case HB_METAL: return DH_BLOCK_METAL;
    case HB_WOOD: return DH_BLOCK_WOOD;
    case HB_LAVA: return DH_BLOCK_LAVA;
    case HB_EMISSIVE: return DH_BLOCK_ILLUMINATED;
#ifdef DH_BLOCK_ICE
    case HB_ICE: return DH_BLOCK_ICE;
#endif
#ifdef DH_BLOCK_SNOW
    case HB_SNOW: return DH_BLOCK_SNOW;
#endif
#ifdef DH_BLOCK_GLASS
    case HB_GLASS: return DH_BLOCK_GLASS;
#endif
    default: return DH_BLOCK_UNKNOWN;
    }
}
#endif
#endif
