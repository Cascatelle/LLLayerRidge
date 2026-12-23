// Tessera public API — let other mods feed states to resource packs.
//
// A mod sets a namespaced value at a block position ("mymod:charge" = 3); any
// resource pack rule can then use it like a block state:
//
//   { "block": "mymod:battery", "when": { "mymod:charge": "1..4" },
//     "replace": { "battery_side": "battery_side_{mymod:charge}" } }
//
// Calls are thread-safe and cheap: values go into Tessera's snapshot and the
// affected chunk is rebuilt on the next client tick. Keys must be namespaced;
// "tessera:" and "minecraft:" are reserved. Dimension ids: 0 overworld, 1 nether, 2 end.
//
// Two ways to give a value:
//  - push: set/clear a value at a position (any thread); the chunk is rebuilt.
//  - provide (API 2): register a function Tessera calls while drawing a block
//    whose rules read your key. It runs on chunk-build threads: it must be
//    thread-safe, fast, and must not touch live game objects. Call markDirty
//    when the answer for a position changes.
//
// Item models (API 3): the 3D model a resource pack gives an item (Java item model with
// elements), as Tessera draws it when held and dropped — for mods that draw items their own
// way (dropped-item physics, displays). Quads cut per texel like Bedrock's own held items,
// in the model's space: block units (0..1 = one block) on Java's axes (x east, y up,
// z south); corners go round so cross(p1 - p0, p3 - p0) faces out; color is RGBA with R
// in the low byte. No model (flat items, the game's own look): 0.
//
// No link dependency: the wrapper finds Tessera.dll at runtime and every call
// returns false when Tessera is not loaded.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#define TESSERA_API_VERSION 6u

extern "C" {
using tessera_api_version_fn  = std::uint32_t (*)();
using tessera_set_int_fn      = bool (*)(int dim, int x, int y, int z, char const* key, std::int64_t value);
using tessera_set_bool_fn     = bool (*)(int dim, int x, int y, int z, char const* key, bool value);
using tessera_set_string_fn   = bool (*)(int dim, int x, int y, int z, char const* key, char const* value);
using tessera_clear_state_fn  = bool (*)(int dim, int x, int y, int z, char const* key);

// API 2: providers.
enum { TESSERA_VALUE_NONE = 0, TESSERA_VALUE_INT = 1, TESSERA_VALUE_BOOL = 2, TESSERA_VALUE_STRING = 3 };
struct tessera_value {
    int          kind;  // TESSERA_VALUE_*
    std::int64_t i;     // int, or bool (0/1)
    char         s[64]; // string, zero-terminated
};
// Return true and fill *out to give a value; false = no value here.
using tessera_provider_fn = bool (*)(int dim, int x, int y, int z, char const* block, void* user, tessera_value* out);
using tessera_register_provider_fn   = bool (*)(char const* key, tessera_provider_fn fn, void* user);
using tessera_unregister_provider_fn = bool (*)(char const* key);
using tessera_mark_dirty_fn          = bool (*)(int dim, int x, int y, int z);

// API 3: item models.
struct tessera_quad {
    float         pos[12]; // 4 corners, xyz each
    float         normal[3];
    std::uint32_t color;
};
// stack: the game's ItemStack (const ItemStack*). Writes up to capacity quads into out and
// returns how many the model has (call again with a bigger buffer when that is more); 0 = none.
using tessera_item_model_fn = int (*)(void const* stack, tessera_quad* out, int capacity);

// API 4: versioning / 3LR bridge.
// rules_json writes the Java-baked state_textures.json text (UTF-8) into out and returns its
// full length; pass out=null/capacity=0 to ask for the length first.
using tessera_java_rules_json_fn = int (*)(char* out, int capacity);
// texture_png writes the baked image for a Java texture name (e.g. "tessera_java_...") as PNG.
using tessera_texture_png_fn = int (*)(char const* name, void* out, int capacity);
using tessera_revision_fn = std::uint64_t (*)();
using tessera_set_block_rules_suppressed_fn = bool (*)(bool suppressed);

// API 5: direct block visual query (blockName + states JSON object, or nullptr for no states).
// Faces are in -X,+X,-Y,+Y,-Z,+Z order; texture is the target terrain_texture name, empty = keep.
struct tessera_face_visual {
    std::uint8_t  face;
    std::uint8_t  tint;      // 0 keep, 1 none, 2 color
    std::uint32_t tintRgba;
    char          texture[128];
};
struct tessera_geo_visual {
    float         pos[12];
    float         uv[8];
    float         normal[3];
    std::uint32_t tintRgba;
    std::int8_t   dir, cull, tint;
    std::uint8_t  shade, cutout, translucent;
    char          texture[128];
};
using tessera_block_faces_fn = int (*)(char const* block, char const* states,
                                       tessera_face_visual* out, int capacity);
using tessera_block_geometry_fn = int (*)(char const* block, char const* states,
                                          tessera_geo_visual* out, int capacity);

// API 6: connected textures (OptiFine CTM) for external LOD renderers.
// texture names are newline-separated; ctm_face writes one target texture name for a face
// and its 8-neighbour mask (face order and mask bits as in tessera_face_visual).
using tessera_ctm_texture_names_fn = int (*)(char* out, int capacity);
using tessera_ctm_face_fn = int (*)(char const* block, char const* states, int face,
                                    unsigned neighbours, int x, int y, int z, int aboveSame,
                                    char* out, int capacity);
}

#ifndef TESSERA_BUILDING
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace tessera::api {

class Client {
public:
    // True when Tessera is loaded and speaks a compatible API version.
    bool available() { return resolve(); }

    bool setInt(int dim, int x, int y, int z, char const* key, std::int64_t value) {
        return resolve() && mSetInt(dim, x, y, z, key, value);
    }
    bool setBool(int dim, int x, int y, int z, char const* key, bool value) {
        return resolve() && mSetBool(dim, x, y, z, key, value);
    }
    bool setString(int dim, int x, int y, int z, char const* key, char const* value) {
        return resolve() && mSetString(dim, x, y, z, key, value);
    }
    bool clear(int dim, int x, int y, int z, char const* key) { return resolve() && mClear(dim, x, y, z, key); }

    // API 2 (false when the loaded Tessera is older).
    bool registerProvider(char const* key, tessera_provider_fn fn, void* user = nullptr) {
        return resolve() && mRegister && mRegister(key, fn, user);
    }
    bool unregisterProvider(char const* key) { return resolve() && mUnregister && mUnregister(key); }
    bool markDirty(int dim, int x, int y, int z) { return resolve() && mMarkDirty && mMarkDirty(dim, x, y, z); }

    // API 3: the pack's 3D model for an ItemStack (see above); 0 when none or Tessera is older.
    int itemModel(void const* stack, tessera_quad* out, int capacity) {
        return resolve() && mItemModel ? mItemModel(stack, out, capacity) : 0;
    }

    // API 4: Java rules / baked texture PNGs / revision / rule suppression for private bakes.
    std::string javaRulesJson() {
        if (!resolve() || !mRulesJson) return {};
        int const n = mRulesJson(nullptr, 0);
        if (n <= 0) return {};
        std::string out(size_t(n) + 1, '\0');
        int const   written = mRulesJson(out.data(), int(out.size() + 1));
        out.resize(size_t(std::min(written, n)));
        return out;
    }
    std::vector<unsigned char> texturePng(char const* name) {
        if (!resolve() || !mTexturePng || !name) return {};
        // Tessera builds/copies the whole encoded image per call: try to finish in one call.
        std::vector<unsigned char> out(64 * 1024);
        int written = mTexturePng(name, out.data(), static_cast<int>(out.size()));
        if (written <= 0) return {};
        if (written > static_cast<int>(out.size())) {
            out.resize(static_cast<size_t>(written));
            written = mTexturePng(name, out.data(), written);
        }
        out.resize(static_cast<size_t>(std::min(written, static_cast<int>(out.size()))));
        return out;
    }
    std::uint64_t revision() { return resolve() && mRevision ? mRevision() : 0; }
    bool suppressBlockRules(bool suppressed) {
        return resolve() && mSuppress ? mSuppress(suppressed) : false;
    }

    /** Direct visual query: fills up to capacity faces and returns the full face count. */
    int blockFaces(char const* block, char const* states, tessera_face_visual* out, int capacity) {
        return resolve() && mBlockFaces ? mBlockFaces(block, states, out, capacity) : 0;
    }
    /** Direct geometry query: fills up to capacity quads and returns the full quad count. */
    int blockGeometry(char const* block, char const* states, tessera_geo_visual* out, int capacity) {
        return resolve() && mBlockGeometry ? mBlockGeometry(block, states, out, capacity) : 0;
    }
    std::vector<std::string> ctmTextures() {
        if (!resolve() || !mCtmTextures) return {};
        std::string out(64 * 1024, '\0');
        int written = mCtmTextures(out.data(), static_cast<int>(out.size()));
        if (written <= 0) return {};
        if (written > static_cast<int>(out.size())) {
            out.resize(static_cast<size_t>(written));
            written = mCtmTextures(out.data(), written);
        }
        out.resize(size_t(std::min(written, static_cast<int>(out.size()))));
        std::vector<std::string> result;
        size_t start = 0;
        while (start < out.size()) {
            auto const end = out.find('\n', start);
            std::string line = out.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!line.empty()) result.push_back(std::move(line));
            if (end == std::string::npos) break;
            start = end + 1;
        }
        return result;
    }
    std::string ctmFace(char const* block, char const* states, int face, unsigned neighbours,
                        int x, int y, int z, bool aboveSame = false) {
        if (!resolve() || !mCtmFace || !block) return {};
        char buffer[128]{};
        int n = mCtmFace(block, states, face, neighbours, x, y, z, aboveSame ? 1 : 0, buffer,
                         static_cast<int>(sizeof(buffer)));
        if (n <= 0) return {};
        if (n <= static_cast<int>(sizeof(buffer))) return std::string(buffer, static_cast<size_t>(n));
        std::string out(static_cast<size_t>(n), '\0');
        n = mCtmFace(block, states, face, neighbours, x, y, z, aboveSame ? 1 : 0, out.data(), n);
        out.resize(static_cast<size_t>(std::min(n, static_cast<int>(out.size()))));
        return out;
    }

private:
    bool resolve() {
        if (mSetInt) return true;
#ifdef _WIN32
        const auto now = std::chrono::steady_clock::now();
        if (mNextResolve != std::chrono::steady_clock::time_point{} && now < mNextResolve) return false;
        mNextResolve = now + std::chrono::seconds(2);
        HMODULE dll = GetModuleHandleW(L"Tessera.dll");
        if (!dll) return false;
        auto version = reinterpret_cast<tessera_api_version_fn>(GetProcAddress(dll, "tessera_api_version"));
        if (!version || version() < 1u) return false;
        mRegister   = reinterpret_cast<tessera_register_provider_fn>(GetProcAddress(dll, "tessera_register_provider"));
        mUnregister = reinterpret_cast<tessera_unregister_provider_fn>(GetProcAddress(dll, "tessera_unregister_provider"));
        mMarkDirty  = reinterpret_cast<tessera_mark_dirty_fn>(GetProcAddress(dll, "tessera_mark_dirty"));
        mItemModel  = reinterpret_cast<tessera_item_model_fn>(GetProcAddress(dll, "tessera_item_model"));
        mRulesJson  = reinterpret_cast<tessera_java_rules_json_fn>(GetProcAddress(dll, "tessera_java_rules_json"));
        mTexturePng = reinterpret_cast<tessera_texture_png_fn>(GetProcAddress(dll, "tessera_texture_png"));
        mRevision   = reinterpret_cast<tessera_revision_fn>(GetProcAddress(dll, "tessera_revision"));
        mSuppress   = reinterpret_cast<tessera_set_block_rules_suppressed_fn>(
            GetProcAddress(dll, "tessera_set_block_rules_suppressed"));
        mBlockFaces = reinterpret_cast<tessera_block_faces_fn>(GetProcAddress(dll, "tessera_block_faces"));
        mBlockGeometry = reinterpret_cast<tessera_block_geometry_fn>(GetProcAddress(dll, "tessera_block_geometry"));
        mCtmTextures = reinterpret_cast<tessera_ctm_texture_names_fn>(GetProcAddress(dll, "tessera_ctm_texture_names"));
        mCtmFace = reinterpret_cast<tessera_ctm_face_fn>(GetProcAddress(dll, "tessera_ctm_face"));
        mSetBool   = reinterpret_cast<tessera_set_bool_fn>(GetProcAddress(dll, "tessera_set_state_bool"));
        mSetString = reinterpret_cast<tessera_set_string_fn>(GetProcAddress(dll, "tessera_set_state_string"));
        mClear     = reinterpret_cast<tessera_clear_state_fn>(GetProcAddress(dll, "tessera_clear_state"));
        auto setInt = reinterpret_cast<tessera_set_int_fn>(GetProcAddress(dll, "tessera_set_state_int"));
        if (!mSetBool || !mSetString || !mClear || !setInt) return false;
        mSetInt = setInt;
        mNextResolve = {};
        return true;
#else
        return false;
#endif
    }

    tessera_set_int_fn     mSetInt{};
    tessera_set_bool_fn    mSetBool{};
    tessera_set_string_fn  mSetString{};
    tessera_clear_state_fn mClear{};
    tessera_register_provider_fn   mRegister{};
    tessera_unregister_provider_fn mUnregister{};
    tessera_mark_dirty_fn          mMarkDirty{};
    tessera_item_model_fn          mItemModel{};
    tessera_java_rules_json_fn     mRulesJson{};
    tessera_texture_png_fn         mTexturePng{};
    tessera_revision_fn            mRevision{};
    tessera_set_block_rules_suppressed_fn mSuppress{};
    tessera_block_faces_fn            mBlockFaces{};
    tessera_block_geometry_fn         mBlockGeometry{};
    tessera_ctm_texture_names_fn      mCtmTextures{};
    tessera_ctm_face_fn               mCtmFace{};
    std::chrono::steady_clock::time_point mNextResolve{};
};

} // namespace tessera::api
#endif
