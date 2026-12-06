#pragma once

#include <cstdint>
#include <string_view>

namespace horizon::lod::v2 {

std::uint64_t photonMaterialFingerprint() noexcept;

// Bedrock palette identity and intrinsic light, never propagated block light.
std::uint8_t photonMaterial(std::string_view material, std::uint8_t shape, std::uint8_t emission) noexcept;

} // namespace horizon::lod::v2
