#include "rd_bridge/live/splice_planner.hpp"

#include <algorithm>
#include <map>
#include <utility>

namespace horizon::rd::live {
namespace {

using render::RenderMode;
constexpr auto kRenderTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr auto kDepthWrite = D3D12_RESOURCE_STATE_DEPTH_WRITE;
constexpr auto kPixelResource = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

bool fullSize(const Attachment& a, UINT w, UINT h) {
    return a.resource && a.identity && a.width == w && a.height == h;
}

bool ldr(const Attachment& a, UINT w, UINT h) {
    return fullSize(a, w, h) && a.format == DXGI_FORMAT_R8G8B8A8_UNORM &&
        a.viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM;
}

bool hdr(const Attachment& a, UINT w, UINT h) {
    return fullSize(a, w, h) && a.format == DXGI_FORMAT_R11G11B10_FLOAT &&
        a.viewFormat == DXGI_FORMAT_R11G11B10_FLOAT && a.samples == 1;
}

bool srvDepth(const Attachment& a, UINT w, UINT h) {
    return fullSize(a, w, h) && a.format == DXGI_FORMAT_R24G8_TYPELESS &&
        a.viewFormat == DXGI_FORMAT_D24_UNORM_S8_UINT && a.samples == 1 && a.shaderReadable;
}

bool swapColor(const SubmissionSummary& sub, const Attachment& a) {
    return a.swapChainIndex && (!sub.swapChain || a.swapChain == sub.swapChain) &&
        (!sub.backBufferIndex || a.swapChainIndex == sub.backBufferIndex);
}

std::optional<D3D12_RESOURCE_STATES> stateAt(
    const SubmissionSummary& sub, std::size_t before, const Attachment& a, D3D12_RESOURCE_STATES fallback) {
    while (before != 0) {
        if (const auto* list = sub.lists[--before]) {
            const auto found = list->endStates.find(a.identity);
            if (found != list->endStates.end()) return found->second;
        }
    }
    return fallback;
}

std::optional<SplicePlan> makePlan(const SubmissionSummary& sub, std::size_t before, RenderMode mode,
    const Attachment& color, const Attachment& depth, bool hardware, D3D12_RESOURCE_STATES defaultDepth) {
    if (before == 0 || (sub.lists[before - 1] && sub.lists[before - 1]->suspendsRenderPass) ||
        (before < sub.lists.size() && sub.lists[before] && sub.lists[before]->resumesRenderPass)) return {};
    const auto colorState = stateAt(sub, before, color, kRenderTarget);
    const auto depthState = stateAt(sub, before, depth, defaultDepth);
    if (colorState != kRenderTarget || !depthState) return {};
    if (hardware ? *depthState != kDepthWrite
        : (*depthState != kDepthWrite && (*depthState & (kPixelResource | D3D12_RESOURCE_STATE_DEPTH_READ)) == 0)) {
        return {};
    }
    return SplicePlan{mode, before, color, depth, *colorState, *depthState, {},
        color.viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM, hardware};
}

std::optional<SplicePlan> arkePlan(const SubmissionSummary& sub, UINT w, UINT h, bool& arkeActive) {
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        const auto* list = sub.lists[i];
        if (!list) continue;
        const PassSummary* lastDraw{};
        const Attachment* depth{};
        const Attachment* final{};
        for (const auto& pass : list->passes) {
            if (pass.depth.name == AttachmentName::Depthtex0) {
                arkeActive = true;
                if (srvDepth(pass.depth, w, h)) depth = &pass.depth;
            }
            if (!pass.draws) continue;
            lastDraw = &pass;
            for (UINT rt = 0; rt < pass.colorCount; ++rt) {
                const auto& color = pass.colors[rt];
                if (color.name == AttachmentName::ArkeFinal && ldr(color, w, h) &&
                    color.samples == 1 && color.shaderReadable) final = &color;
            }
        }
        if (!depth || !lastDraw || lastDraw->colorCount != 1) continue;
        const auto& backBuffer = lastDraw->colors[0];
        if (!ldr(backBuffer, w, h) || backBuffer.samples != 1 || !swapColor(sub, backBuffer)) continue;
        auto plan = makePlan(sub, i + 1, RenderMode::ArkeL1Composite, backBuffer, *depth, false, kDepthWrite);
        if (!plan) continue;
        if (final && (stateAt(sub, i + 1, *final, kRenderTarget).value_or(kRenderTarget) & kPixelResource)) {
            plan->optionalHostColor = *final;
        }
        return plan;
    }
    return {};
}

std::optional<SplicePlan> deferredPlan(const SubmissionSummary& sub, UINT w, UINT h, bool& foundGbuffer) {
    std::unordered_map<std::uint64_t, const Attachment*> gbufferDepths;
    const Attachment* color{};
    const Attachment* depth{};
    std::optional<SplicePlan> fallback;
    std::optional<std::size_t> skyEnd;
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        bool skyDraw = false;
        if (const auto* list = sub.lists[i]) {
            for (const auto& pass : list->passes) {
                if (!pass.draws) continue;
                if (srvDepth(pass.depth, w, h) &&
                    std::ranges::count_if(std::span(pass.colors).first(pass.colorCount),
                        [&](const Attachment& rt) { return fullSize(rt, w, h) && rt.samples == 1; }) >= 2) {
                    foundGbuffer = true;
                    gbufferDepths.try_emplace(pass.depth.identity, &pass.depth);
                }
                if (pass.colorCount != 1 || !hdr(pass.colors[0], w, h)) continue;
                if (const auto gbuffer = gbufferDepths.find(pass.depth.identity); gbuffer != gbufferDepths.end()) {
                    if (skyEnd) continue;
                    color = &pass.colors[0];
                    depth = gbuffer->second;
                    if (auto candidate = makePlan(sub, i + 1, RenderMode::VanillaDeferredHdr,
                            *color, *depth, false, kDepthWrite)) fallback = candidate;
                } else if (color && pass.colors[0].identity == color->identity && !pass.hasDepthBinding) {
                    skyDraw = true;
                }
            }
        }
        if (skyDraw) {
            skyEnd = i + 1;
        } else if (skyEnd) {
            break;
        } else if (color && stateAt(sub, i + 1, *color, kRenderTarget) != kRenderTarget) {
            break;
        }
    }
    if (skyEnd) return makePlan(sub, *skyEnd, RenderMode::VanillaDeferredHdr, *color, *depth, false, kDepthWrite);
    return fallback;
}

std::optional<SplicePlan> classicPlan(const SubmissionSummary& sub, UINT w, UINT h) {
    struct SceneDraws {
        const Attachment* color{};
        const Attachment* depth{};
        UINT count{};
        std::size_t lastList{};
    };
    std::map<std::pair<std::uint64_t, std::uint64_t>, SceneDraws> scenes;
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        const auto* list = sub.lists[i];
        if (!list) continue;
        for (const auto& pass : list->passes) {
            const auto& depth = pass.depth;
            if (pass.clearDepth) {
                if (*pass.clearDepth >= 1.0F - 1e-6F) {
                    for (const auto& [key, scene] : scenes) {
                        if (key.first != depth.identity || scene.count < 4 || scene.lastList == i) continue;
                        const bool hardware = depth.samples > 1 || depth.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
                        if (hardware || srvDepth(*scene.depth, w, h)) {
                            if (auto plan = makePlan(sub, i, RenderMode::VanillaClassicDx12,
                                    *scene.color, *scene.depth, hardware, kDepthWrite)) return plan;
                        }
                    }
                }
                std::erase_if(scenes, [&](const auto& item) { return item.first.first == depth.identity; });
            }
            if (!pass.draws || pass.colorCount != 1 || !fullSize(depth, w, h) || depth.depthReadOnly ||
                depth.viewFormat != DXGI_FORMAT_D24_UNORM_S8_UINT ||
                (depth.format != DXGI_FORMAT_D24_UNORM_S8_UINT && depth.format != DXGI_FORMAT_R24G8_TYPELESS)) continue;
            const auto& color = pass.colors[0];
            if (!ldr(color, w, h) || color.samples != depth.samples || color.sampleQuality != depth.sampleQuality ||
                (color.swapChainIndex && !swapColor(sub, color))) continue;
            auto& scene = scenes[{depth.identity, color.identity}];
            scene = {&color, &depth, std::min(4U, scene.count + std::min(pass.draws, 4U)), i};
        }
    }
    return {};
}

} // namespace

std::optional<SplicePlan> planSplice(const SubmissionSummary& sub, UINT swapW, UINT swapH, bool arkeActive) {
    if (!swapW || !swapH || std::ranges::any_of(sub.lists, [](const auto* list) {
            return list && !list->complete;
        })) return {};
    auto arke = arkePlan(sub, swapW, swapH, arkeActive);
    if (arkeActive) return arke;
    bool foundGbuffer = false;
    auto deferred = deferredPlan(sub, swapW, swapH, foundGbuffer);
    if (foundGbuffer) return deferred;
    return classicPlan(sub, swapW, swapH);
}

} // namespace horizon::rd::live
