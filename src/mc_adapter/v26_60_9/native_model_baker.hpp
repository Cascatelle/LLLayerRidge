#pragma once

#include "horizon/lod_core/color_lut.hpp"

class BlockSource;
class BlockPos;

namespace horizon::mc::v26_60_9 {
std::shared_ptr<const lod::NativeBlockModels> bakeNativeBlockModels(
    BlockSource& region, const BlockPos& origin, const std::function<void(std::string_view)>& log, bool stairsOnly);
}
