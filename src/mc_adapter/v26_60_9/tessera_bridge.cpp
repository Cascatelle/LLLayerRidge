#include "tessera_bridge.hpp"

#include "Tessera/Api.h"
#include "horizon/lod_core/color_lut.hpp"

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace horizon::mc::v26_60_9::tessera_bridge {
namespace {

thread_local std::optional<bool> detected;

tessera::api::Client& localClient() {
    thread_local tessera::api::Client client;
    return client;
}

struct CtmExports {
    HMODULE owner{};
    tessera_ctm_face_fn face{};
    ~CtmExports() { if (owner) FreeLibrary(owner); }
};

std::shared_ptr<const CtmExports> ctmExports() {
    static std::mutex mutex;
    static std::weak_ptr<const CtmExports> cached;
    std::lock_guard lock(mutex);
    if (auto exports = cached.lock()) return exports;
    auto exports = std::make_shared<CtmExports>();
    if (!GetModuleHandleExW(0, L"Tessera.dll", &exports->owner)) return {};
    exports->face = reinterpret_cast<tessera_ctm_face_fn>(GetProcAddress(exports->owner, "tessera_ctm_face"));
    if (!exports->face) return {};
    cached = exports;
    return exports;
}

} // namespace

bool refreshAvailability() {
    auto& client = localClient();
    client = {};
    detected = client.available();
    return *detected;
}

bool available() {
    if (!detected) return refreshAvailability();
    return *detected;
}

std::uint64_t revision() {
    return available() ? localClient().revision() : 0;
}

bool suppress(bool suppressed) {
    return available() && localClient().suppressBlockRules(suppressed);
}

std::shared_ptr<lod::TesseraVisuals const> snapshot(std::uint64_t revision) {
    if (!available()) return {};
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
    if (auto exports = ctmExports()) {
        visuals->ctmRaw = [exports = std::move(exports)](const char* block, unsigned face, std::uint8_t neighbours,
                                    int x, int y, int z, bool aboveSame, char* out, int capacity) {
            return exports->face(block, nullptr, int(face), neighbours, x, y, z, aboveSame, out, capacity);
        };
    }
    return visuals;
}

} // namespace horizon::mc::v26_60_9::tessera_bridge
