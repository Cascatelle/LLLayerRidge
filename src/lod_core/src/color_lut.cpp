#include "horizon/lod_core/color_lut.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace horizon::lod {
namespace {

float srgbToLinear(std::uint32_t channel) {
    const auto srgb = static_cast<float>(channel) / 255.0F;
    return srgb <= 0.04045F ? srgb / 12.92F : std::pow((srgb + 0.055F) / 1.055F, 2.4F);
}

std::array<float, 3> linearRgb(std::uint32_t rgb) {
    return {srgbToLinear((rgb >> 16U) & 0xffU),
            srgbToLinear((rgb >> 8U) & 0xffU),
            srgbToLinear(rgb & 0xffU)};
}

MaterialStyle style(std::uint32_t top, std::uint32_t side,
                    SpanFlags surface = SpanFlags::Opaque, float alpha = 1.0F) {
    return {linearRgb(top), linearRgb(side), surface, alpha};
}

} // namespace

ColorLut::ColorLut()
    : defaults_{
        {"minecraft:air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:cave_air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:void_air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:grass", style(0x82b348, 0x86633e)},
        {"minecraft:grass_block", style(0x82b348, 0x86633e)},
        {"minecraft:dirt", style(0x946c4d, 0x7a5339)},
        {"minecraft:stone", style(0x91949b, 0x7c828b)},
        {"minecraft:cobblestone", style(0x85868c, 0x74767e)},
        {"minecraft:deepslate", style(0x626470, 0x4d505b)},
        {"minecraft:bedrock", style(0x53545a, 0x44454b)},
        {"minecraft:sand", style(0xe1ce93, 0xc8b17a)},
        {"minecraft:sandstone", style(0xdcc78a, 0xbea676)},
        {"minecraft:gravel", style(0xa49792, 0x918783)},
        {"minecraft:snow", style(0xf5faff, 0xc4d5e2)},
        {"minecraft:snow_layer", style(0xf5faff, 0xc4d5e2)},
        {"minecraft:oak_log", style(0xb08d5b, 0x755634)},
        {"minecraft:oak_planks", style(0xbe9a60, 0xa5814f)},
        {"minecraft:oak_leaves", style(0x648f36, 0x4a702f)},
        {"minecraft:water", style(0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F)},
        {"minecraft:flowing_water", style(0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F)},
        {"minecraft:glass", style(0xb4dae5, 0x98c1c9, SpanFlags::Translucent, 0.32F)},
        {"minecraft:ice", style(0x9cc8fa, 0x82b0e9, SpanFlags::Translucent, 0.72F)},
        {"minecraft:lava", style(0xff8b22, 0xe95115)}
    },
      fallback_(style(0xab9b91, 0x8a7b74)) {}

MaterialStyle ColorLut::lookup(std::string_view material) const {
    if (const auto it = overrides_.find(material); it != overrides_.end()) {
        return it->second;
    }
    if (const auto it = defaults_.find(material); it != defaults_.end()) {
        return it->second;
    }
    return fallback_;
}

void ColorLut::replaceOverrides(Table overrides) {
    for (const auto& [name, value] : overrides) {
        const auto validChannel = [](float channel) { return channel >= 0.0F && channel <= 1.0F; };
        const bool validSurface = value.surface == SpanFlags::None || value.surface == SpanFlags::Opaque
            || value.surface == SpanFlags::Water || value.surface == SpanFlags::Translucent;
        if (name.empty() || !validSurface || !validChannel(value.alpha) ||
            !std::ranges::all_of(value.topLinear, validChannel) ||
            !std::ranges::all_of(value.sideLinear, validChannel)) {
            throw std::invalid_argument("Invalid material color override");
        }
    }
    overrides_ = std::move(overrides);
}

} // namespace horizon::lod
