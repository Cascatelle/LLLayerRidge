#include "tessera_bridge.hpp"

#include "Tessera/Api.h"
#include "horizon/lod_core/color_lut.hpp"

#include <array>
#include <string>
#include <string_view>

namespace horizon::mc::v26_60_9::tessera_bridge {
namespace {

tessera::api::Client& localClient() {
    thread_local tessera::api::Client client;
    return client;
}

} // namespace

bool available() {
    return localClient().available();
}

std::uint64_t revision() {
    return localClient().revision();
}

bool suppress(bool suppressed) {
    return localClient().suppressBlockRules(suppressed);
}

std::shared_ptr<lod::TesseraVisuals const> snapshot(std::uint64_t revision) {
    if (!localClient().available()) return {};
    auto visuals      = std::make_shared<lod::TesseraVisuals>();
    visuals->revision = revision;
    visuals->faces    = [](std::string_view block) {
        std::array<std::string, 6> result{};
        tessera_face_visual        faces[6]{};
        std::string const          name(block);
        int const n = localClient().blockFaces(name.c_str(), nullptr, faces, 6);
        for (int i = 0; i < n && i < 6; ++i)
            if (faces[i].face < 6) result[faces[i].face] = faces[i].texture;
        return result;
    };
    visuals->texture  = [](std::string_view name) {
        std::string const key(name);
        return localClient().texturePng(key.c_str());
    };
    visuals->ctmTextures = [] { return localClient().ctmTextures(); };
    visuals->ctm         = [](std::string_view block, unsigned face, std::uint8_t neighbours, int x, int y, int z,
                       bool aboveSame) {
        std::string const name(block);
        return localClient().ctmFace(name.c_str(), nullptr, int(face), neighbours, x, y, z, aboveSame);
    };
    return visuals;
}

} // namespace horizon::mc::v26_60_9::tessera_bridge
