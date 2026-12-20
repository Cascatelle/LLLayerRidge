#include "photon_material.hpp"
#include "horizon/lod_core/types.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"

#include <algorithm>
#include <iterator>
#include <string>

namespace horizon::lod::v2 {
namespace {

enum class State { Any, Lower, Upper, AxisX, AxisY, AxisZ, Lit, Unlit };
struct Rule {
    std::string_view name;
    std::uint8_t mask;
    State state{State::Any};
};
constexpr Rule rules[]{
#include "photon_materials.inc"
};

std::string_view javaName(std::string_view name) noexcept {
    // Bedrock's grass is the terrain block. Java's historical "grass" is short grass.
    if (name == "grass") return "grass_block";
    if (name == "tallgrass") return "short_grass";
    if (name == "double_plant") return "tall_grass";
    if (name == "waterlily") return "lily_pad";
    if (name == "red_flower" || name == "yellow_flower") return "poppy";
    if (name == "waxed_copper") return "waxed_copper_block";
    if (name == "beetroot") return "beetroots";
    if (name == "reeds") return "sugar_cane";
    if (name == "hardened_clay") return "terracotta";
    if (name == "snow_layer") return "snow";
    if (name == "deadbush") return "dead_bush";
    if (name == "magma") return "magma_block";
    if (name == "flowing_lava") return "lava";
    if (name == "portal") return "nether_portal";
    if (name == "lit_pumpkin") return "jack_o_lantern";
    if (name == "lit_furnace" || name == "lit_blast_furnace" || name == "lit_smoker" ||
        name == "lit_redstone_lamp" || name == "lit_redstone_ore" || name == "lit_deepslate_redstone_ore" ||
        name == "lit_campfire" || name == "lit_soul_campfire") return name.substr(4);
    return name;
}

} // namespace

std::uint64_t photonMaterialFingerprint() noexcept {
    // Regenerating the table also invalidates derived pages in customized builds.
    static constexpr auto hash = [] {
        std::uint64_t value = 14695981039346656037ULL;
        const auto add = [&](std::uint8_t byte) { value = (value ^ byte) * 1099511628211ULL; };
        for (const auto& rule : rules) {
            for (const char ch : rule.name) add(static_cast<std::uint8_t>(ch));
            add(0);
            add(rule.mask);
            add(static_cast<std::uint8_t>(rule.state));
        }
        return value;
    }();
    return hash;
}

std::uint8_t photonMaterial(std::string_view material, std::uint8_t shape, std::uint8_t emission) noexcept {
    if (material == "minecraft:unlit_redstone_torch") return 0;
    const bool lit = emission != 0 && shape != kExtinguishedCampfireShape;
    if (!material.starts_with("minecraft:")) return lit ? 36 : 0;
    if (isLeafBlock(material)) return 5;
    const auto name = javaName(material.substr(10));
    if (name == "pitcher_plant") return shape == 0xc1 ? 4 : 3;
    if (name == "torchflower") return 2;
    if (name == "snow_block" || name == "powder_snow") return 80;
    if (name == "lily_pad" || name == "nether_wart" || name == "pumpkin_stem" || name == "melon_stem") return 2;
    if (name == "iron_block" || name == "gold_block" || name == "netherite_block") return 13;
    if (name == "seagrass" && (shape == kLowerSeagrassShape || shape == kUpperSeagrassShape))
        return shape == kUpperSeagrassShape ? 4 : 3;
    // Water has its own signed payload; its header and vertex tint stay byte-identical.
    if (isWaterBlock(material)) return 0;

    const auto half = shape == 0xc1 || shape == kUpperSeagrassShape ? State::Upper : State::Lower;
    const auto axis = shape == 0xe1 ? State::AxisX : shape == 0xe2 ? State::AxisZ : State::AxisY;
    const auto lightState = lit ? State::Lit : State::Unlit;
    auto it = std::lower_bound(std::begin(rules), std::end(rules), name,
        [](const Rule& rule, std::string_view key) { return rule.name < key; });
    const Rule* anyState = nullptr;
    for (; it != std::end(rules) && it->name == name; ++it) {
        if (it->state == State::Any) anyState = it;
        else if (it->state == half || it->state == axis || it->state == lightState) return it->mask;
    }
    if (anyState) return anyState->mask;
    if (lit) return 36;
    return isSingleFlower(material) ? 2 : 0;
}

std::vector<std::pair<std::string_view, std::uint8_t>> photonMaterialNames() {
    std::vector<std::pair<std::string_view, std::uint8_t>> names;
    names.reserve(std::size(rules));
    for (const auto& rule : rules) {
        // Resolve the declared state just like the mesher, including overrides and the separate water key.
        const auto material = "minecraft:" + std::string(rule.name);
        const auto add = [&](std::uint8_t shape, std::uint8_t emission = 0) {
            if (const auto key = photonMaterial(material, shape, emission)) names.emplace_back(rule.name, key);
        };
        switch (rule.state) {
        case State::Lower: add(0xc0); break;
        case State::Upper: add(0xc1); break;
        case State::AxisX: add(pillarShape("x")); break;
        case State::AxisZ: add(pillarShape("z")); break;
        case State::Lit: add(0, 1); break;
        case State::Any:
        case State::AxisY:
        case State::Unlit: add(0); break;
        }
        // Bedrock also stores both halves of tall seagrass under the ordinary seagrass name.
        if (rule.name == "seagrass") {
            add(kLowerSeagrassShape);
            add(kUpperSeagrassShape);
        }
    }
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

} // namespace horizon::lod::v2
