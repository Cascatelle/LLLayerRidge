#pragma once

#include "rd_bridge/live/arke_lod.h"

namespace horizon::rd::live {

inline bool arkeFrameHasOcclusion(const ArkeLodFrame& frame) noexcept {
    // The 440-byte layout uses these offsets for reverse-Z scene depth.
    return frame.size == sizeof(ArkeLodFrame) && frame.occlusion && frame.occlusionView;
}

} // namespace horizon::rd::live
