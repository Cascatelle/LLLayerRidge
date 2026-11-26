#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <map>
#include <filesystem>
#include <string>
#include <string_view>

namespace horizon::lod {

struct MaterialStyle {
    std::array<float, 3> topLinear{};
    std::array<float, 3> sideLinear{};
    SpanFlags surface{SpanFlags::Opaque};
    float alpha{1.0F};
};

class ColorLut {
public:
    using Table = std::map<std::string, MaterialStyle, std::less<>>;

    ColorLut();
    [[nodiscard]] MaterialStyle lookup(std::string_view material) const;
    [[nodiscard]] MaterialStyle tinted(std::string_view material, std::string_view biome) const;
    // Returns the number of block definitions with usable texture samples.
    std::size_t loadResourcePack(const std::filesystem::path& root);
    void replaceOverrides(Table overrides);

private:
    std::map<std::string, std::uint32_t, std::less<>> waterColors_;
    Table defaults_;
    Table overrides_;
    MaterialStyle fallback_;
};

} // namespace horizon::lod
