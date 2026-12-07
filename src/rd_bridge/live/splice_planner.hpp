#pragma once

#include "horizon/lod_render_d3d12/render_bridge.hpp"

#include <algorithm>
#include <memory>
#include <span>
#include <vector>

namespace horizon::rd::live {

struct CameraState;

enum class AttachmentName { Other, Depthtex0, ArkeFinal, Colortex15Main, Colortex16Main, Colortex17Main,
                            Colortex18Main, Colortex19Main, Colortex20Main, VoxyTiming };
constexpr bool isShaderpackTerrainInput(AttachmentName name) noexcept {
    return name == AttachmentName::Colortex15Main || name == AttachmentName::Colortex16Main;
}

enum class ShaderpackPayload { None, Legacy, MaterialIds, VoxyOpaque, VoxyTranslucent };
constexpr ShaderpackPayload shaderpackClearPayload(const float* rgba) noexcept {
    if (!rgba || rgba[0] != 0.125F || rgba[2] != 0.5F || rgba[3] != 0.0F)
        return ShaderpackPayload::None;
    if (rgba[1] == 0.25F) return ShaderpackPayload::Legacy;
    if (rgba[1] == 0.375F) return ShaderpackPayload::MaterialIds;
    return ShaderpackPayload::None;
}

constexpr ShaderpackPayload shaderpackClearPayload(AttachmentName name, const float* rgba) noexcept {
    if (isShaderpackTerrainInput(name)) return shaderpackClearPayload(rgba);
    if (name == AttachmentName::Colortex17Main && shaderpackClearPayload(rgba) == ShaderpackPayload::Legacy)
        return ShaderpackPayload::VoxyOpaque;
    if (name == AttachmentName::Colortex18Main && rgba && rgba[0] == 0.125F && rgba[1] == 0.25F &&
        rgba[2] == 0.75F && rgba[3] == 0) return ShaderpackPayload::VoxyTranslucent;
    return ShaderpackPayload::None;
}

struct Attachment {
    ID3D12Resource* resource{}; // Identity only in the planner. Never dereferenced here.
    std::uint64_t identity{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT viewFormat{DXGI_FORMAT_UNKNOWN};
    UINT width{}, height{};
    UINT samples{1}, sampleQuality{};
    bool shaderReadable{true};
    bool depthReadOnly{};
    AttachmentName name{};
    const void* swapChain{};
    std::optional<UINT> swapChainIndex;
};

struct PassSummary {
    std::array<Attachment, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};
    UINT colorCount{};
    Attachment depth;
    bool hasDepthBinding{}; // Distinguishes an unknown descriptor from DSV = none.
    UINT draws{};
    std::optional<float> clearDepth;
    std::shared_ptr<const CameraState> camera;
};

// The small tables used during command recording and planning keep their high-water capacity.
template<class Key, class Value>
class FlatTable {
    std::vector<std::pair<Key, Value>> entries_;
public:
    auto begin() const { return entries_.begin(); }
    auto end() const { return entries_.end(); }
    auto find(const Key& key) const {
        return std::find_if(begin(), end(), [&](const auto& entry) { return entry.first == key; });
    }
    Value& operator[](const Key& key) {
        // Preserve the original ordered scene selection when two candidates tie.
        auto it = std::lower_bound(entries_.begin(), entries_.end(), key,
            [](const auto& entry, const Key& value) { return entry.first < value; });
        if (it == entries_.end() || it->first != key) it = entries_.emplace(it, key, Value{});
        return it->second;
    }
    void erase(const Key& key) { eraseIf([&](const auto& entry) { return entry.first == key; }); }
    template<class Predicate> void eraseIf(Predicate predicate) { std::erase_if(entries_, predicate); }
    void clear() { entries_.clear(); }
};

struct SplicePlannerScratch {
    struct Scene {
        const Attachment* color{};
        const Attachment* depth{};
        UINT count{};
        std::size_t lastList{};
        std::shared_ptr<const CameraState> camera;
    };
    FlatTable<std::uint64_t,std::shared_ptr<const CameraState>> depthCameras;
    FlatTable<std::uint64_t,const PassSummary*> gbufferDepths;
    FlatTable<std::pair<std::uint64_t,std::uint64_t>,Scene> scenes;
    FlatTable<std::uint64_t,bool> sceneStart;
};

struct CommandListSummary {
    std::vector<PassSummary> passes;
    // A null value means a split barrier is pending or the whole-resource state is ambiguous.
    FlatTable<std::uint64_t, std::optional<D3D12_RESOURCE_STATES>> endStates;
    std::optional<Attachment> shaderpackTranslucent;
    std::optional<Attachment> shaderpackInput; // Full-target clear with the Horizon protocol signature.
    UINT resolvedHdrWidth{}, resolvedHdrHeight{}; // FP16 ray output transitioned from UAV to shader input.
    bool complete{true};
    bool suspendsRenderPass{};
    bool resumesRenderPass{};
};

struct SubmissionSummary {
    // Positions remain identical to the original ExecuteCommandLists array.
    std::span<const CommandListSummary* const> lists;
    const void* swapChain{};
    std::optional<UINT> backBufferIndex;
};

struct SplicePlan {
    render::RenderMode mode{};
    std::size_t insertBeforeIndex{};
    Attachment colorTarget, depthTarget;
    D3D12_RESOURCE_STATES colorState{D3D12_RESOURCE_STATE_RENDER_TARGET};
    D3D12_RESOURCE_STATES depthState{};
    bool outputSrgbEncode{};
    bool useHardwareDepthTest{};
    bool outputHdr10{};
    std::shared_ptr<const CameraState> depthCamera;
    std::optional<Attachment> hostSkyColor{};
};

[[nodiscard]] std::optional<SplicePlan> planSplice(
    const SubmissionSummary& sub, UINT swapW, UINT swapH, bool allowLegacyComposite = true,
    bool allowArkeComposite = false, bool rayTraced = false, SplicePlannerScratch* scratch = nullptr);

} // namespace horizon::rd::live
