#include "rd_bridge/live/splice_planner.hpp"

#include <algorithm>
#include <cmath>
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

bool hostColor(const Attachment& a, UINT w, UINT h) {
    if (!fullSize(a,w,h)) return false;
    switch (a.viewFormat) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return a.format == DXGI_FORMAT_R8G8B8A8_TYPELESS || a.format == DXGI_FORMAT_R8G8B8A8_UNORM ||
               a.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return a.format == DXGI_FORMAT_B8G8R8A8_TYPELESS || a.format == DXGI_FORMAT_B8G8R8A8_UNORM ||
               a.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return a.format == a.viewFormat || a.format == DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return a.format == a.viewFormat || a.format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default: return false;
    }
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
        const auto* list = sub.lists[--before];
        if (!list || !list->complete) return std::nullopt;
        const auto found = list->endStates.find(a.identity);
        if (found != list->endStates.end()) return found->second;
    }
    return fallback;
}

std::optional<SplicePlan> makePlan(const SubmissionSummary& sub, std::size_t before, std::size_t completePrefix, RenderMode mode,
    const Attachment& color, const Attachment& depth, bool hardware, D3D12_RESOURCE_STATES defaultDepth,
    std::shared_ptr<const CameraState> depthCamera) {
    if (before == 0 || before > completePrefix ||
        sub.lists[before - 1]->suspendsRenderPass || (before < sub.lists.size() &&
        (!sub.lists[before] || !sub.lists[before]->complete || sub.lists[before]->resumesRenderPass))) return {};
    const auto colorState = stateAt(sub, before, color, kRenderTarget);
    const auto depthState = stateAt(sub, before, depth, defaultDepth);
    if (colorState != kRenderTarget || !depthState) return {};
    if (hardware ? *depthState != kDepthWrite
        : (*depthState != kDepthWrite && (*depthState & (kPixelResource | D3D12_RESOURCE_STATE_DEPTH_READ)) == 0)) {
        return {};
    }
    return SplicePlan{mode, before, color, depth, *colorState, *depthState,
        (color.viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM || color.viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
         color.viewFormat == DXGI_FORMAT_R10G10B10A2_UNORM), hardware, false, std::move(depthCamera)};
}

struct ArkeMatch {
    bool recognized{};
    std::optional<SplicePlan> plan;
};

ArkeMatch arkePlan(const SubmissionSummary& sub, std::size_t completePrefix, UINT w, UINT h, bool allowComposite, SplicePlannerScratch& scratch) {
    auto& depthCameras = scratch.depthCameras;
    depthCameras.clear();
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        const auto* list = sub.lists[i];
        if (!list) continue;
        const PassSummary* lastDraw{};
        const Attachment* depth{};
        const Attachment* final{};
        for (const auto& pass : list->passes) {
            if (pass.depth.name == AttachmentName::Depthtex0) {
                if (srvDepth(pass.depth, w, h)) {
                    depth = &pass.depth;
                    if (pass.clearDepth) depthCameras.erase(depth->identity);
                    else if (pass.draws && !pass.depth.depthReadOnly) depthCameras[depth->identity] = pass.camera;
                }
            }
            if (!pass.draws) continue;
            lastDraw = &pass;
            for (UINT rt = 0; rt < pass.colorCount; ++rt) {
                const auto& color = pass.colors[rt];
                if (color.name == AttachmentName::ArkeFinal && hostColor(color, w, h) &&
                    color.viewFormat != DXGI_FORMAT_R10G10B10A2_UNORM &&
                    color.samples == 1 && color.shaderReadable) final = &color;
            }
        }
        if (!depth || !lastDraw || lastDraw->colorCount != 1) continue;
        const auto& backBuffer = lastDraw->colors[0];
        if (!hostColor(backBuffer, w, h) || backBuffer.samples != 1 || !swapColor(sub, backBuffer)) continue;
        const auto depthCamera = depthCameras.find(depth->identity);
        auto plan = makePlan(sub, i + 1, completePrefix, RenderMode::ArkeShaderpack, backBuffer, *depth, false, kDepthWrite,
                             depthCamera == depthCameras.end() ? nullptr : depthCamera->second);
        if (!plan) continue;
        const auto& trans = list->shaderpackTranslucent;
        const bool paired = trans && trans->name == AttachmentName::Colortex18Main &&
            fullSize(*trans, w, h) && trans->shaderReadable && trans->samples == 1 &&
            trans->format == DXGI_FORMAT_R32G32B32A32_FLOAT && trans->viewFormat == trans->format;
        if (const auto& input = list->shaderpackInput; input &&
            ((final && isShaderpackTerrainInput(input->name)) ||
             (input->name == AttachmentName::Colortex17Main && w >= 5 && paired && trans->identity != input->identity)) &&
            fullSize(*input, w, h) &&
            input->format == DXGI_FORMAT_R32G32B32A32_FLOAT && input->viewFormat == input->format &&
            input->samples == 1 && input->shaderReadable && !list->resumesRenderPass &&
            (i == 0 || !sub.lists[i-1] || !sub.lists[i-1]->suspendsRenderPass)) {
            plan->insertBeforeIndex = i; // Produce this frame before Arke consumes its marked input.
            plan->colorTarget = *input;
            plan->outputSrgbEncode = false;
            return {true, std::move(plan)};
        }
        if (allowComposite && final && final->identity != backBuffer.identity &&
            (stateAt(sub, i + 1, *final, kRenderTarget).value_or(kRenderTarget) & kPixelResource) &&
            std::ranges::none_of(sub.lists, [](const auto* cl) { return cl && (cl->shaderpackInput || cl->shaderpackTranslucent); })) {
            plan->mode = RenderMode::ArkeL1Composite;
            plan->hostSkyColor = *final;
            return {true, std::move(plan)};
        }
        return {true, {}};
    }
    return {};
}

std::optional<SplicePlan> deferredPlan(const SubmissionSummary& sub, std::size_t completePrefix, UINT w, UINT h, SplicePlannerScratch& scratch) {
    auto& gbufferDepths = scratch.gbufferDepths;
    gbufferDepths.clear();
    const Attachment* color{};
    const PassSummary* depthPass{};
    std::optional<SplicePlan> fallback;
    std::optional<std::size_t> skyEnd;
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        bool skyDraw = false;
        if (const auto* list = sub.lists[i]) {
            for (const auto& pass : list->passes) {
                if (pass.clearDepth) gbufferDepths.erase(pass.depth.identity);
                if (!pass.draws) continue;
                const auto rw = pass.depth.width, rh = pass.depth.height;
                // Deferred passes precede upscaling. Match their internal
                // extent and allow the few pixels of alignment used by TAA.
                const bool sceneSize = rw <= w && rh <= h && rw >= (w+3)/4 && rh >= (h+3)/4 &&
                    std::abs(static_cast<double>(rw)*h-static_cast<double>(rh)*w) <= 16.0*std::max(w,h);
                if (sceneSize && !pass.depth.depthReadOnly && srvDepth(pass.depth, rw, rh) &&
                    std::ranges::count_if(std::span(pass.colors).first(pass.colorCount),
                        [&](const Attachment& rt) { return fullSize(rt, rw, rh) && rt.samples == 1; }) >= 2) {
                    gbufferDepths[pass.depth.identity] = &pass;
                }
                if (pass.colorCount != 1) continue;
                if (const auto gbuffer = gbufferDepths.find(pass.depth.identity); gbuffer != gbufferDepths.end()) {
                    if (skyEnd || !hdr(pass.colors[0],gbuffer->second->depth.width,gbuffer->second->depth.height)) continue;
                    color = &pass.colors[0];
                    depthPass = gbuffer->second;
                    if (auto candidate = makePlan(sub, i + 1, completePrefix, RenderMode::VanillaDeferredHdr,
                            *color, depthPass->depth, false, kDepthWrite, depthPass->camera)) fallback = candidate;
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
    if (skyEnd) {
        if (auto plan = makePlan(sub, *skyEnd, completePrefix, RenderMode::VanillaDeferredHdr, *color, depthPass->depth, false,
                                 kDepthWrite, depthPass->camera)) return plan;
    }
    return fallback;
}

// The DXR world has a rasterized primary-visibility depth prepass. Its D32 depth
// survives ray dispatch, bloom and the scene resolve. The later D24 surface is
// for the fullscreen resolve and UI, and must never be used for world occlusion.
std::optional<SplicePlan> rayTracedPlan(const SubmissionSummary& sub, std::size_t completePrefix, UINT w, UINT h) {
    const PassSummary* world{};
    std::uint64_t clearedDepth{};
    std::uint64_t resolvedColor{};
    bool hdrResolved{};
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        if (!sub.lists[i]) continue;
        const auto& list = *sub.lists[i];
        if (world && resolvedColor && ((list.resolvedHdrWidth == w && list.resolvedHdrHeight == h) ||
            (list.resolvedHdrWidth == world->depth.width && list.resolvedHdrHeight == world->depth.height))) hdrResolved = true;
        for (const auto& pass : list.passes) {
            const auto& depth = pass.depth;
            const bool viewportShape = depth.width && depth.height && depth.width <= w && depth.height <= h &&
                std::abs(double(depth.width) * h - double(depth.height) * w) <= std::max(w, h);
            const bool sceneDepth = depth.resource && depth.identity && viewportShape && depth.samples == 1 && depth.shaderReadable &&
                depth.format == DXGI_FORMAT_R32_TYPELESS && depth.viewFormat == DXGI_FORMAT_D32_FLOAT;
            if (sceneDepth && pass.clearDepth) {
                clearedDepth = *pass.clearDepth == 1.0F ? depth.identity : 0;
                world = nullptr;
                resolvedColor = 0;
                hdrResolved = false;
            }
            if (!pass.draws) continue;
            if (!pass.colorCount && sceneDepth && depth.identity == clearedDepth && !depth.depthReadOnly) {
                world = &pass;
                continue;
            }
            if (!world || pass.colorCount != 1) continue;
            const auto& color = pass.colors[0];
            if (depth.identity == clearedDepth && hostColor(color, depth.width, depth.height)) {
                resolvedColor = color.identity;
                continue;
            }
            if (!resolvedColor) continue;
            if (hdrResolved && hostColor(color, w, h) && color.identity != resolvedColor &&
                fullSize(depth, w, h) && depth.viewFormat == DXGI_FORMAT_D24_UNORM_S8_UINT &&
                (!color.swapChainIndex || swapColor(sub, color))) {
                // Require the scene resolve to occupy its own list, before the HUD.
                if (sub.lists[i]->passes.size() != 1) return {};
                return makePlan(sub, i + 1, completePrefix, RenderMode::VanillaRayTracedComposite, color,
                    world->depth, false, kDepthWrite, world->camera);
            }
        }
    }
    return {};
}

std::optional<SplicePlan> classicPlan(const SubmissionSummary& sub, std::size_t completePrefix, UINT w, UINT h, SplicePlannerScratch& scratch) {
    auto& scenes = scratch.scenes;
    auto& sceneStart = scratch.sceneStart;
    scenes.clear();
    sceneStart.clear();
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        const auto* list = sub.lists[i];
        if (!list) continue;
        for (const auto& pass : list->passes) {
            const auto& depth = pass.depth;
            if (pass.clearDepth) {
                if (*pass.clearDepth >= 1.0F - 1e-6F) {
                    for (const auto& [key, scene] : scenes) {
                        if (key.first != depth.identity || scene.lastList == i) continue;
                        // A sky-only frame can have just one to three scene draws. Its two
                        // depth clears still bracket a full-size world pass before the hand.
                        if (scene.count < 4 && sceneStart.find(depth.identity) == sceneStart.end()) continue;
                        const bool hardware = !srvDepth(*scene.depth, w, h);
                        if (hardware || srvDepth(*scene.depth, w, h)) {
                            if (auto plan = makePlan(sub, i, completePrefix, RenderMode::VanillaClassicDx12,
                                    *scene.color, *scene.depth, hardware, kDepthWrite, scene.camera)) return plan;
                        }
                    }
                }
                if (*pass.clearDepth >= 1.0F - 1e-6F) sceneStart[depth.identity] = true;
                else sceneStart.erase(depth.identity);
                scenes.eraseIf([&](const auto& item) { return item.first.first == depth.identity; });
            }
            if (!pass.draws || pass.colorCount != 1 || !fullSize(depth, w, h) || depth.depthReadOnly ||
                depth.viewFormat != DXGI_FORMAT_D24_UNORM_S8_UINT ||
                (depth.format != DXGI_FORMAT_D24_UNORM_S8_UINT && depth.format != DXGI_FORMAT_R24G8_TYPELESS)) continue;
            const auto& color = pass.colors[0];
            if (!hostColor(color, w, h) || color.samples != depth.samples || color.sampleQuality != depth.sampleQuality ||
                (color.swapChainIndex && !swapColor(sub, color))) continue;
            auto& scene = scenes[{depth.identity, color.identity}];
            scene = {&color, &depth, std::min(4U, scene.count + std::min(pass.draws, 4U)), i, pass.camera};
        }
    }
    return {};
}

} // namespace

std::optional<SplicePlan> planSplice(const SubmissionSummary& sub, UINT swapW, UINT swapH, bool allowLegacyComposite,
                                     bool allowArkeComposite, bool rayTraced, SplicePlannerScratch* reusable) {
    SplicePlannerScratch local;
    auto& scratch = reusable ? *reusable : local;
    if (!swapW || !swapH) return {};
    bool possibleArke = false, possibleDeferred = false;
    // 同批只确定一次完整前缀，所有插入候选共享结果。
    auto completePrefix = sub.lists.size();
    for (std::size_t i = 0; i < sub.lists.size(); ++i) {
        const auto* list = sub.lists[i];
        if (!list || !list->complete) completePrefix = std::min(completePrefix, i);
        if (!list) continue;
        for (const auto& pass : list->passes) {
            possibleArke |= pass.depth.name == AttachmentName::Depthtex0;
            possibleDeferred |= pass.draws && pass.colorCount >= 2;
        }
    }
    if (possibleArke) {
        // 光影路径还要检查消费端和贴图状态，保留整批完整性要求。
        if (completePrefix != sub.lists.size()) return {};
        auto arke = arkePlan(sub, completePrefix, swapW, swapH, allowArkeComposite, scratch);
        if (arke.recognized) return std::move(arke.plan);
    }
    if (!allowLegacyComposite) return {};
    if (rayTraced) return rayTracedPlan(sub, completePrefix, swapW, swapH);
    if (possibleDeferred) {
        if (auto plan = deferredPlan(sub, completePrefix, swapW, swapH, scratch)) return plan;
    }
    return classicPlan(sub, completePrefix, swapW, swapH, scratch);
}

} // namespace horizon::rd::live
