#include "d3d12_capture.hpp"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace horizon::rd::probe::d3d12 {
namespace {

using Json = nlohmann::json;

std::string hex(Address value) { return std::format("0x{:X}", value); }

std::string formatName(DXGI_FORMAT format) {
    // DXGI names are used verbatim so the output can be compared with PIX and SDK headers.
    switch (format) {
#define FORMAT(name) case DXGI_FORMAT_##name: return "DXGI_FORMAT_" #name
    FORMAT(UNKNOWN);
    FORMAT(R32G32B32A32_TYPELESS);
    FORMAT(R32G32B32A32_FLOAT);
    FORMAT(R32G32B32A32_UINT);
    FORMAT(R32G32B32A32_SINT);
    FORMAT(R32G32B32_TYPELESS);
    FORMAT(R32G32B32_FLOAT);
    FORMAT(R32G32B32_UINT);
    FORMAT(R32G32B32_SINT);
    FORMAT(R16G16B16A16_TYPELESS);
    FORMAT(R16G16B16A16_FLOAT);
    FORMAT(R16G16B16A16_UNORM);
    FORMAT(R16G16B16A16_UINT);
    FORMAT(R16G16B16A16_SNORM);
    FORMAT(R16G16B16A16_SINT);
    FORMAT(R32G32_TYPELESS);
    FORMAT(R32G32_FLOAT);
    FORMAT(R32G32_UINT);
    FORMAT(R32G32_SINT);
    FORMAT(R32G8X24_TYPELESS);
    FORMAT(D32_FLOAT_S8X24_UINT);
    FORMAT(R32_FLOAT_X8X24_TYPELESS);
    FORMAT(X32_TYPELESS_G8X24_UINT);
    FORMAT(R10G10B10A2_TYPELESS);
    FORMAT(R10G10B10A2_UNORM);
    FORMAT(R10G10B10A2_UINT);
    FORMAT(R11G11B10_FLOAT);
    FORMAT(R8G8B8A8_TYPELESS);
    FORMAT(R8G8B8A8_UNORM);
    FORMAT(R8G8B8A8_UNORM_SRGB);
    FORMAT(R8G8B8A8_UINT);
    FORMAT(R8G8B8A8_SNORM);
    FORMAT(R8G8B8A8_SINT);
    FORMAT(R16G16_TYPELESS);
    FORMAT(R16G16_FLOAT);
    FORMAT(R16G16_UNORM);
    FORMAT(R16G16_UINT);
    FORMAT(R16G16_SNORM);
    FORMAT(R16G16_SINT);
    FORMAT(R32_TYPELESS);
    FORMAT(D32_FLOAT);
    FORMAT(R32_FLOAT);
    FORMAT(R32_UINT);
    FORMAT(R32_SINT);
    FORMAT(R24G8_TYPELESS);
    FORMAT(D24_UNORM_S8_UINT);
    FORMAT(R24_UNORM_X8_TYPELESS);
    FORMAT(X24_TYPELESS_G8_UINT);
    FORMAT(R8G8_TYPELESS);
    FORMAT(R8G8_UNORM);
    FORMAT(R8G8_UINT);
    FORMAT(R8G8_SNORM);
    FORMAT(R8G8_SINT);
    FORMAT(R16_TYPELESS);
    FORMAT(R16_FLOAT);
    FORMAT(D16_UNORM);
    FORMAT(R16_UNORM);
    FORMAT(R16_UINT);
    FORMAT(R16_SNORM);
    FORMAT(R16_SINT);
    FORMAT(R8_TYPELESS);
    FORMAT(R8_UNORM);
    FORMAT(R8_UINT);
    FORMAT(R8_SNORM);
    FORMAT(R8_SINT);
    FORMAT(A8_UNORM);
    FORMAT(R1_UNORM);
    FORMAT(R9G9B9E5_SHAREDEXP);
    FORMAT(R8G8_B8G8_UNORM);
    FORMAT(G8R8_G8B8_UNORM);
    FORMAT(BC1_TYPELESS);
    FORMAT(BC1_UNORM);
    FORMAT(BC1_UNORM_SRGB);
    FORMAT(BC2_TYPELESS);
    FORMAT(BC2_UNORM);
    FORMAT(BC2_UNORM_SRGB);
    FORMAT(BC3_TYPELESS);
    FORMAT(BC3_UNORM);
    FORMAT(BC3_UNORM_SRGB);
    FORMAT(BC4_TYPELESS);
    FORMAT(BC4_UNORM);
    FORMAT(BC4_SNORM);
    FORMAT(BC5_TYPELESS);
    FORMAT(BC5_UNORM);
    FORMAT(BC5_SNORM);
    FORMAT(B5G6R5_UNORM);
    FORMAT(B5G5R5A1_UNORM);
    FORMAT(B8G8R8A8_UNORM);
    FORMAT(B8G8R8X8_UNORM);
    FORMAT(R10G10B10_XR_BIAS_A2_UNORM);
    FORMAT(B8G8R8A8_TYPELESS);
    FORMAT(B8G8R8A8_UNORM_SRGB);
    FORMAT(B8G8R8X8_TYPELESS);
    FORMAT(B8G8R8X8_UNORM_SRGB);
    FORMAT(BC6H_TYPELESS);
    FORMAT(BC6H_UF16);
    FORMAT(BC6H_SF16);
    FORMAT(BC7_TYPELESS);
    FORMAT(BC7_UNORM);
    FORMAT(BC7_UNORM_SRGB);
    FORMAT(AYUV);
    FORMAT(Y410);
    FORMAT(Y416);
    FORMAT(NV12);
    FORMAT(P010);
    FORMAT(P016);
    FORMAT(420_OPAQUE);
    FORMAT(YUY2);
    FORMAT(Y210);
    FORMAT(Y216);
    FORMAT(NV11);
    FORMAT(AI44);
    FORMAT(IA44);
    FORMAT(P8);
    FORMAT(A8P8);
    FORMAT(B4G4R4A4_UNORM);
    FORMAT(P208);
    FORMAT(V208);
    FORMAT(V408);
    FORMAT(SAMPLER_FEEDBACK_MIN_MIP_OPAQUE);
    FORMAT(SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE);
    FORMAT(A4B4G4R4_UNORM);
    FORMAT(FORCE_UINT);
#undef FORMAT
    }
    return "DXGI_FORMAT_" + hex(static_cast<unsigned>(format));
}

using BitName = std::pair<unsigned, std::string_view>;

template <std::size_t N>
std::string bitNames(unsigned value, std::string_view zero, const BitName (&names)[N]) {
    if (value == 0) {
        return std::string(zero);
    }
    std::string result;
    for (const auto& [bit, name] : names) {
        if ((value & bit) != 0) {
            if (!result.empty()) result += '|';
            result += name;
            value &= ~bit;
        }
    }
    if (value != 0) {
        if (!result.empty()) result += '|';
        result += hex(value);
    }
    return result;
}

std::string resourceFlags(D3D12_RESOURCE_FLAGS value) {
    constexpr BitName names[]{{1, "ALLOW_RENDER_TARGET"}, {2, "ALLOW_DEPTH_STENCIL"}, {4, "ALLOW_UNORDERED_ACCESS"},
        {8, "DENY_SHADER_RESOURCE"}, {16, "ALLOW_CROSS_ADAPTER"}, {32, "ALLOW_SIMULTANEOUS_ACCESS"},
        {64, "VIDEO_DECODE_REFERENCE_ONLY"}, {128, "VIDEO_ENCODE_REFERENCE_ONLY"},
        {256, "RAYTRACING_ACCELERATION_STRUCTURE"}};
    return bitNames(value, "NONE", names);
}

std::string resourceState(D3D12_RESOURCE_STATES value) {
    constexpr BitName names[]{{1, "VERTEX_AND_CONSTANT_BUFFER"}, {2, "INDEX_BUFFER"}, {4, "RENDER_TARGET"},
        {8, "UNORDERED_ACCESS"}, {16, "DEPTH_WRITE"}, {32, "DEPTH_READ"}, {64, "NON_PIXEL_SHADER_RESOURCE"},
        {128, "PIXEL_SHADER_RESOURCE"}, {256, "STREAM_OUT"}, {512, "INDIRECT_ARGUMENT/PREDICATION"},
        {1024, "COPY_DEST"}, {2048, "COPY_SOURCE"}, {4096, "RESOLVE_DEST"}, {8192, "RESOLVE_SOURCE"},
        {0x10000, "VIDEO_DECODE_READ"}, {0x20000, "VIDEO_DECODE_WRITE"}, {0x40000, "VIDEO_PROCESS_READ"},
        {0x80000, "VIDEO_PROCESS_WRITE"}, {0x200000, "VIDEO_ENCODE_READ"}, {0x400000, "RAYTRACING_ACCELERATION_STRUCTURE"},
        {0x800000, "VIDEO_ENCODE_WRITE"}, {0x1000000, "SHADING_RATE_SOURCE"}};
    return bitNames(value, "COMMON/PRESENT", names);
}

std::string_view queueName(D3D12_COMMAND_LIST_TYPE type) {
    switch (type) {
    case D3D12_COMMAND_LIST_TYPE_DIRECT: return "DIRECT";
    case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "COMPUTE";
    case D3D12_COMMAND_LIST_TYPE_COPY: return "COPY";
    case D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE: return "VIDEO_DECODE";
    case D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS: return "VIDEO_PROCESS";
    case D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE: return "VIDEO_ENCODE";
    default: return "UNKNOWN";
    }
}

template <class T>
Json nullable(const std::optional<T>& value) {
    return value ? Json(*value) : Json(nullptr);
}

const Resource* resourceAt(const Capture& capture, ResourceRef ref) {
    const auto it = capture.resources.find(ref.id);
    return it == capture.resources.end() ? nullptr : &it->second;
}

Json resourceJson(const Capture& capture, ResourceRef ref) {
    Json json{{"resourcePtr", hex(ref.ptr)}, {"resourceId", ref.id}, {"resourceKnown", false},
        {"name", nullptr}, {"format", nullptr}, {"width", nullptr}, {"height", nullptr},
        {"mipLevels", nullptr}, {"samples", nullptr}, {"flags", nullptr}, {"flagsBits", nullptr},
        {"swapChainBufferIndex", nullptr}};
    if (const auto* resource = resourceAt(capture, ref)) {
        const auto& desc = resource->desc;
        json.update({{"resourceKnown", true}, {"name", resource->name}, {"format", formatName(desc.Format)},
            {"width", desc.Width}, {"height", desc.Height}, {"mipLevels", desc.MipLevels},
            {"samples", desc.SampleDesc.Count}, {"flags", resourceFlags(desc.Flags)},
            {"flagsBits", desc.Flags}, {"swapChainBufferIndex", nullable(resource->bufferIndex)}});
    }
    return json;
}

Json viewJson(const Capture& capture, const View& view) {
    auto json = resourceJson(capture, view.resource);
    json["handlePtr"] = hex(view.handle);
    json["viewFormat"] = view.descriptorKnown ? Json(formatName(view.format)) : Json(nullptr);
    json["descriptorKnown"] = view.descriptorKnown;
    return json;
}

Json clearJson(const Capture& capture, const Clear& clear) {
    const auto* resource = resourceAt(capture, clear.view.resource);
    return {{"kind", clear.isDepthStencil ? "dsv" : "rtv"}, {"qpc", clear.site.qpc},
        {"callerModule", capture.moduleName(clear.site.module)}, {"handlePtr", hex(clear.view.handle)},
        {"resourcePtr", hex(clear.view.resource.ptr)}, {"resourceId", clear.view.resource.id},
        {"name", resource ? resource->name : ""}, {"clearFlags", clear.flags},
        {"depth", (clear.flags & D3D12_CLEAR_FLAG_DEPTH) != 0 ? Json(clear.depth) : Json(nullptr)},
        {"stencil", (clear.flags & D3D12_CLEAR_FLAG_STENCIL) != 0 ? Json(clear.stencil) : Json(nullptr)},
        {"color", clear.isDepthStencil ? Json(nullptr) : Json(clear.color)}};
}

void copyEndpoint(Json& json, std::string_view prefix, const Capture& capture, ResourceRef ref) {
    const auto* resource = resourceAt(capture, ref);
    const std::string key(prefix);
    json[key + "Ptr"] = hex(ref.ptr);
    json[key + "Name"] = resource ? resource->name : "";
    json[key + "Fmt"] = resource ? Json(formatName(resource->desc.Format)) : Json(nullptr);
    json[key + "W"] = resource ? Json(resource->desc.Width) : Json(nullptr);
    json[key + "H"] = resource ? Json(resource->desc.Height) : Json(nullptr);
}

Json copyJson(const Capture& capture, const Copy& copy) {
    Json json{{"op", copy.op}, {"qpc", copy.site.qpc}, {"callerModule", capture.moduleName(copy.site.module)}};
    copyEndpoint(json, "dst", capture, copy.dst);
    copyEndpoint(json, "src", capture, copy.src);
    if (copy.resolveFormat != DXGI_FORMAT_UNKNOWN) json["resolveFormat"] = formatName(copy.resolveFormat);
    return json;
}

Json barrierJson(const Capture& capture, const Barrier& barrier) {
    const auto* resource = resourceAt(capture, barrier.resource);
    const char* type = barrier.type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? "transition" :
                       barrier.type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING ? "aliasing" : "uav";
    Json json{{"type", type}, {"qpc", barrier.site.qpc}, {"callerModule", capture.moduleName(barrier.site.module)},
        {"resourcePtr", hex(barrier.resource.ptr)}, {"resourceId", barrier.resource.id},
        {"name", resource ? resource->name : ""}, {"flags", barrier.flags},
        {"indexedDrawsBefore", barrier.indexedDrawsBefore}, {"instancedDrawsBefore", barrier.instancedDrawsBefore},
        {"dispatchesBefore", barrier.dispatchesBefore}};
    if (barrier.type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        json.update({{"beforeState", resourceState(barrier.before)}, {"afterState", resourceState(barrier.after)},
            {"beforeStateBits", barrier.before}, {"afterStateBits", barrier.after}, {"subresource", barrier.subresource}});
    } else if (barrier.type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        json["aliasBeforeResourcePtr"] = hex(barrier.aliasBefore.ptr);
    }
    return json;
}

template <class Range, class Transform>
Json jsonArray(const Range& range, Transform transform) {
    auto json = Json::array();
    for (const auto& element : range) json.push_back(transform(element));
    return json;
}

Json accessJson(const Access& access) {
    return {{"begin", access.begin}, {"end", access.end}};
}

Json passJson(const Capture& capture, const Pass& pass, std::size_t index) {
    constexpr std::array names{"render", "render_pass", "compute", "copy", "clear_only"};
    auto rtvs = Json::array();
    for (UINT i = 0; i < pass.bindings.count; ++i) rtvs.push_back(viewJson(capture, pass.bindings.rtvs[i]));
    Json json{{"passIndex", index}, {"kind", names[static_cast<std::size_t>(pass.kind)]},
        {"callerModule", capture.moduleName(pass.first.module)}, {"firstQpc", pass.first.qpc}, {"lastQpc", pass.lastQpc},
        {"rtvs", std::move(rtvs)}, {"dsv", pass.bindings.dsv ? viewJson(capture, *pass.bindings.dsv) : Json(nullptr)},
        {"clears", jsonArray(pass.clears, [&](const auto& clear) { return clearJson(capture, clear); })},
        {"copies", jsonArray(pass.copies, [&](const auto& copy) { return copyJson(capture, copy); })},
        {"barriers", jsonArray(pass.barriers, [&](const auto& barrier) { return barrierJson(capture, barrier); })},
        {"drawIndexedCount", pass.drawIndexedCount}, {"drawInstancedCount", pass.drawInstancedCount},
        {"totalIndexCount", pass.totalIndexCount}, {"totalVertexCount", pass.totalVertexCount},
        {"dispatchCount", pass.dispatchCount}};
    if (pass.kind == Kind::RenderPass) {
        auto accesses = Json::array();
        for (UINT i = 0; i < pass.bindings.count; ++i) accesses.push_back(accessJson(pass.nativeRtvs[i]));
        json.update({{"renderPassFlags", pass.nativeFlags}, {"endRenderPassQpc", pass.nativeEndQpc},
            {"rtvAccess", std::move(accesses)}});
        json["callsByModule"] = jsonArray(pass.nativeCalls, [&](const auto& calls) {
            return Json{{"callerModule", capture.moduleName(calls.module)}, {"drawIndexedCount", calls.indexedDraws},
                {"drawInstancedCount", calls.instancedDraws}, {"dispatchCount", calls.dispatches}};
        });
        if (pass.nativeDepthStencil) {
            json["depthAccess"] = accessJson((*pass.nativeDepthStencil)[0]);
            json["stencilAccess"] = accessJson((*pass.nativeDepthStencil)[1]);
        }
    }
    return json;
}

Json submittedListJson(const Capture& capture, const SubmittedList& submitted,
                       std::unordered_map<const List*, std::size_t>& ids) {
    auto passes = Json::array();
    if (!submitted.list) {
        return {{"cmdListPtr", hex(submitted.ptr)}, {"recordingObserved", false}, {"passes", std::move(passes)}};
    }
    const auto& list = *submitted.list;
    const auto [id, inserted] = ids.try_emplace(&list, ids.size() + 1);
    if (inserted) {
        for (const auto& pass : list.passes) passes.push_back(passJson(capture, pass, passes.size()));
    }
    return {{"cmdListPtr", hex(list.ptr)}, {"recordingObserved", true}, {"recordingId", id->second},
        {"reusesRecording", !inserted}, {"createQpc", list.createQpc}, {"resetQpc", list.resetQpc}, {"closeQpc", list.closeQpc},
        {"recordCallerModule", capture.moduleName(list.recordModule)}, {"passes", std::move(passes)}};
}

Json presentJson(const Capture& capture, const Present& boundary) {
    return {{"qpc", boundary.site.qpc}, {"callerModule", capture.moduleName(boundary.site.module)},
        {"swapChainPtr", hex(boundary.swapChain)}, {"backBufferIndex", nullable(boundary.backBufferIndex)},
        {"method", boundary.method}};
}

} // namespace

ModuleId Capture::moduleAt(Address caller) const noexcept {
    auto it = std::ranges::upper_bound(modules, caller, {}, &Module::base);
    if (it == modules.begin() || caller >= (--it)->end) return 0;
    return static_cast<ModuleId>(it - modules.begin()) + 1;
}

std::string_view Capture::moduleName(ModuleId module) const noexcept {
    return module != 0 && module <= modules.size() ? std::string_view(modules[module - 1].name) : "unknown";
}

Recording* Capture::recording(Address ptr, Site site) {
    auto it = recordings.find(ptr);
    if (it == recordings.end()) {
        if (recordings.size() == kMaxLists) {
            ++truncatedRecords;
            return nullptr;
        }
        auto list = std::make_shared<List>();
        list->ptr = ptr;
        list->recordModule = site.module;
        it = recordings.emplace(ptr, Recording{.list = std::move(list)}).first;
    }
    return &it->second;
}

Pass* Capture::pass(Recording& recording, Kind kind, Site site, const Bindings& bindings) {
    auto& list = *recording.list;
    // A closed recording may be submitted again until its next successful Reset.
    if (list.closeQpc != 0 || recording.submitted) return nullptr;
    if (!list.passes.empty() && !recording.breakPass) {
        auto& current = list.passes.back();
        if (recording.native || (current.kind == kind && current.bindings == bindings &&
                                 current.first.module == site.module)) {
            current.lastQpc = site.qpc;
            return &current;
        }
    }
    if (passCount == kMaxPasses) {
        ++truncatedRecords;
        recording.breakPass = true;
        return nullptr;
    }
    list.passes.push_back({.kind = kind, .first = site, .lastQpc = site.qpc, .bindings = bindings});
    ++passCount;
    recording.breakPass = false;
    return &list.passes.back();
}

bool Capture::detail(std::size_t count) noexcept {
    if (count >= kMaxPerPass || detailCount == kMaxDetails) {
        ++truncatedRecords;
        return false;
    }
    ++detailCount;
    return true;
}

void Pass::countNativeCall(ModuleId module, bool indexed, bool dispatch) {
    if (kind != Kind::RenderPass) return;
    auto entry = std::ranges::find(nativeCalls, module, &ModuleCalls::module);
    if (entry == nativeCalls.end()) {
        // Keep per-module attribution bounded even when injected callers span many modules.
        constexpr std::size_t maxModules = 16;
        if (nativeCalls.size() == maxModules) {
            entry = std::ranges::find(nativeCalls, ModuleId{}, &ModuleCalls::module);
            if (entry == nativeCalls.end()) {
                entry = std::prev(nativeCalls.end());
                entry->module = 0;
            }
        } else {
            nativeCalls.push_back({.module = module});
            entry = std::prev(nativeCalls.end());
        }
    }
    entry->dispatches += dispatch;
    entry->indexedDraws += !dispatch && indexed;
    entry->instancedDraws += !dispatch && !indexed;
}

void Capture::draw(Recording& recording, Site site, bool indexed, UINT count, UINT instances) {
    if (auto* target = pass(recording, Kind::Render, site, recording.bindings)) {
        const auto elements = static_cast<std::uint64_t>(count) * instances;
        if (indexed) {
            ++target->drawIndexedCount;
            target->totalIndexCount += elements;
        } else {
            ++target->drawInstancedCount;
            target->totalVertexCount += elements;
        }
        target->countNativeCall(site.module, indexed, false);
    }
}

nlohmann::json toJson(const Capture& capture, Qpc frequency) {
    Json hooks = Json::object();
    for (const auto& [name, hook] : capture.hooks) {
        hooks[name] = {{"hooked", hook.installed != 0}, {"implementationCount", hook.installed},
            {"status", hook.status}, {"errorCode", nullable(hook.error)}};
    }

    auto frames = Json::array();
    std::unordered_map<const List*, std::size_t> ids;
    for (const auto& frame : capture.frames) {
        auto submissions = jsonArray(frame.submissions, [&](const Submission& submission) {
            auto lists = jsonArray(submission.lists, [&](const auto& list) { return submittedListJson(capture, list, ids); });
            return Json{{"qpc", submission.site.qpc}, {"threadId", submission.threadId},
                {"queuePtr", hex(submission.queue)}, {"queueType", queueName(submission.queueType)},
                {"queueTypeValue", submission.queueType}, {"callerModule", capture.moduleName(submission.site.module)},
                {"commandListCount", submission.listCount}, {"commandLists", std::move(lists)}};
        });
        frames.push_back({{"index", frames.size()}, {"presentStartQpc", frame.start.site.qpc},
            {"presentEndQpc", frame.end.site.qpc}, {"presentCallerModule", capture.moduleName(frame.end.site.module)},
            {"swapChainPtr", hex(frame.start.swapChain)}, {"backBufferIndex", nullable(frame.end.backBufferIndex)},
            {"presentStart", presentJson(capture, frame.start)}, {"presentEnd", presentJson(capture, frame.end)},
            {"submissions", std::move(submissions)}});
    }
    auto swaps = jsonArray(capture.swapChains, [&](const SwapChain& swap) {
        auto buffers = Json::array();
        for (const auto& buffer : swap.buffers) {
            auto json = resourceJson(capture, buffer);
            json["index"] = buffers.size();
            buffers.push_back(std::move(json));
        }
        return Json{{"ptr", hex(swap.ptr)}, {"queuePtr", hex(swap.queue)}, {"width", swap.width}, {"height", swap.height},
            {"format", formatName(swap.format)}, {"bufferCount", swap.buffers.size()}, {"backBuffers", std::move(buffers)}};
    });

    auto summary = Json::array();
    std::map<std::uint64_t, const Resource*> sorted;
    for (const auto& [id, resource] : capture.resources) {
        if (resource.attachment || resource.bufferIndex) sorted.emplace(id, &resource);
    }
    for (const auto& [id, resource] : sorted) {
        auto json = resourceJson(capture, {resource->ptr, id});
        json["creatorCallerModule"] = capture.moduleName(capture.moduleAt(resource->creator));
        json["swapChainPtr"] = resource->swapChain ? Json(hex(resource->swapChain)) : Json(nullptr);
        if (resource->initialState) json["initialState"] = resourceState(*resource->initialState);
        if (const auto& clear = resource->optimizedClear) {
            Json value{{"format", formatName(clear->Format)}};
            if ((resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
                value.update({{"depth", clear->DepthStencil.Depth}, {"stencil", clear->DepthStencil.Stencil}});
            } else {
                value["color"] = std::array{clear->Color[0], clear->Color[1], clear->Color[2], clear->Color[3]};
            }
            json["optimizedClear"] = std::move(value);
        }
        summary.push_back(std::move(json));
    }

    return {{"schemaVersion", 1}, {"captureId", capture.id}, {"qpcFrequency", frequency}, {"hookStatus", std::move(hooks)},
        {"swapChains", std::move(swaps)}, {"frameBoundary", presentJson(capture, capture.frames[0].end)},
        {"frames", std::move(frames)}, {"resourcesSummary", std::move(summary)},
        {"limits", {{"truncatedRecords", capture.truncatedRecords}, {"observationErrors", capture.observationErrors},
            {"metadataEvictions", capture.metadataEvictions}, {"unknownRangeBindings", capture.unknownRangeBindings},
            {"omittedNonAttachmentBarriers", capture.omittedNonAttachmentBarriers}}}};
}

void writeCapture(const Capture& capture) {
    std::filesystem::create_directories(capture.directory);
    const auto output = capture.directory / (capture.id + "_gpu.json");
    if (std::filesystem::exists(output)) throw std::runtime_error("GPU capture already exists");
    auto temporary = output;
    temporary += ".tmp";
    try {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        std::ofstream stream;
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        stream.open(temporary, std::ios::binary | std::ios::trunc);
        stream << toJson(capture, frequency.QuadPart).dump(-1, ' ', false, Json::error_handler_t::replace) << '\n';
        stream.close();
        std::filesystem::rename(temporary, output);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

} // namespace horizon::rd::probe::d3d12
