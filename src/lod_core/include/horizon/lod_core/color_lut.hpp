#pragma once

#include "horizon/lod_core/types.hpp"

#include <array>
#include <map>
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
    void replaceOverrides(Table overrides);

private:
    Table defaults_;
    Table overrides_;
    MaterialStyle fallback_;
};

} // namespace horizon::lod
