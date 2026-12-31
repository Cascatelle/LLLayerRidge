#include "tessera_bridge.hpp"

#include "Tessera/Api.h"
#include "horizon/lod_core/color_lut.hpp"

#include <array>
#include <atomic>
#include <string>
#include <string_view>

namespace horizon::mc::v26_60_9::tessera_bridge {
namespace {

struct TesseraExports {
    HMODULE module{};
    tessera_revision_fn revision{};
    tessera_set_block_rules_suppressed_fn suppress{};
    tessera_block_faces_fn faces{};
    tessera_texture_png_fn texture{};
    tessera_ctm_texture_names_fn names{};
    tessera_ctm_face_fn ctm{};
    ~TesseraExports() { if (module) FreeLibrary(module); }

    template<class Fn>
    Fn find(const char* name) const { return reinterpret_cast<Fn>(GetProcAddress(module, name)); }
};

std::atomic<std::shared_ptr<const TesseraExports>> current;

template<class Buffer>
Buffer readBuffer(const auto& query) {
    Buffer out;
    out.resize(64 * 1024);
    auto written = query(out.data(), static_cast<int>(out.size()));
    if (written <= 0 || written > 64 * 1024 * 1024) return {};
    if (written > static_cast<int>(out.size())) {
        out.resize(written);
        written = query(out.data(), static_cast<int>(out.size()));
    }
    if (written <= 0 || written > static_cast<int>(out.size())) return {};
    out.resize(written);
    return out;
}

} // namespace

bool refreshAvailability() {
    auto exports = std::make_shared<TesseraExports>();
    if (!GetModuleHandleExW(0, L"Tessera.dll", &exports->module)) { reset(); return false; }
    const auto version = exports->find<tessera_api_version_fn>("tessera_api_version");
    const auto api = version ? version() : 0;
    if (api < 4) { reset(); return false; }
    exports->revision = exports->find<tessera_revision_fn>("tessera_revision");
    exports->suppress = exports->find<tessera_set_block_rules_suppressed_fn>("tessera_set_block_rules_suppressed");
    exports->texture = exports->find<tessera_texture_png_fn>("tessera_texture_png");
    if (api >= 5) exports->faces = exports->find<tessera_block_faces_fn>("tessera_block_faces");
    if (api >= 6) {
        exports->names = exports->find<tessera_ctm_texture_names_fn>("tessera_ctm_texture_names");
        exports->ctm = exports->find<tessera_ctm_face_fn>("tessera_ctm_face");
    }
    current.store(std::move(exports));
    return true;
}

void reset() { current.store({}); }

std::uint64_t revision() {
    const auto exports = current.load();
    return exports && exports->revision ? exports->revision() : 0;
}

bool suppress(bool suppressed) {
    const auto exports = current.load();
    return exports && exports->suppress && exports->suppress(suppressed);
}

std::shared_ptr<lod::TesseraVisuals const> snapshot(std::uint64_t revision) {
    const auto exports = current.load();
    if (!exports) return {};
    auto visuals = std::make_shared<lod::TesseraVisuals>();
    visuals->revision = revision;
    if (exports->faces) visuals->faces = [exports](std::string_view block) {
        std::array<std::string, 6> result{};
        tessera_face_visual faces[6]{};
        const std::string name(block);
        const int n = exports->faces(name.c_str(), nullptr, faces, 6);
        for (int i = 0; i < n && i < 6; ++i)
            if (faces[i].face < 6)
                result[faces[i].face].assign(faces[i].texture, std::ranges::find(faces[i].texture, '\0'));
        return result;
    };
    if (exports->texture) visuals->texture = [exports](std::string_view name) {
        const std::string key(name);
        return readBuffer<std::vector<unsigned char>>([&](auto* out, int capacity) {
            return exports->texture(key.c_str(), out, capacity);
        });
    };
    if (exports->names && exports->ctm) {
        visuals->ctmTextures = [exports] {
            const auto text = readBuffer<std::string>(exports->names);
            std::vector<std::string> result;
            for (std::string_view rest(text); !rest.empty();) {
                const auto end = rest.find('\n');
                if (end != 0) result.emplace_back(rest.substr(0, end));
                if (end == rest.npos) break;
                rest.remove_prefix(end + 1);
            }
            return result;
        };
        visuals->ctmRaw = [exports](const char* block, unsigned face, std::uint8_t neighbours,
                                    int x, int y, int z, bool above, char* out, int capacity) {
            return exports->ctm(block, nullptr, static_cast<int>(face), neighbours, x, y, z, above, out, capacity);
        };
    }
    return visuals;
}

} // namespace horizon::mc::v26_60_9::tessera_bridge
