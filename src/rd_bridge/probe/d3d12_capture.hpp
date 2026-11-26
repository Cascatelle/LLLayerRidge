#pragma once

#include <d3d12.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace horizon::rd::probe::d3d12 {

using Address = std::uintptr_t;
using Qpc = std::int64_t;
using ModuleId = std::size_t;
inline constexpr std::size_t kMaxLists = 512;
inline constexpr std::size_t kMaxPasses = 512;
inline constexpr std::size_t kMaxDetails = 2048;
inline constexpr std::size_t kMaxPerPass = 64;
inline constexpr std::size_t kMaxSubmissions = 256;
inline constexpr std::size_t kMaxSubmittedLists = 1024;
inline constexpr std::size_t kMaxCaptureResources = 4096;

struct Module {
    Address base{};
    Address end{};
    std::string name{};
};

struct Site {
    Qpc qpc{};
    ModuleId module{};
};

struct HookStatus {
    unsigned installed{};
    std::optional<int> error;
    std::string status{"not_observed"};
};

struct Resource {
    Address ptr{};
    D3D12_RESOURCE_DESC desc{};
    std::string name{};
    Address creator{};
    Address swapChain{};
    std::optional<UINT> bufferIndex{};
    std::optional<D3D12_RESOURCE_STATES> initialState{};
    std::optional<D3D12_CLEAR_VALUE> optimizedClear{};
    bool attachment{};
};

struct ResourceRef {
    Address ptr{};
    std::uint64_t id{};
    bool operator==(const ResourceRef&) const = default;
};

struct View {
    std::uintptr_t handle{};
    ResourceRef resource{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    bool descriptorKnown{};
    bool operator==(const View&) const = default;
};

struct Bindings {
    std::array<View, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
    UINT count{};
    std::optional<View> dsv;
    bool operator==(const Bindings&) const = default;
};

struct Clear {
    Site site;
    View view;
    bool isDepthStencil{};
    UINT flags{};
    float depth{};
    UINT8 stencil{};
    std::array<float, 4> color{};
};

struct Copy {
    Site site;
    const char* op{};
    ResourceRef dst;
    ResourceRef src;
    DXGI_FORMAT resolveFormat{DXGI_FORMAT_UNKNOWN};
};

struct Barrier {
    Site site;
    D3D12_RESOURCE_BARRIER_TYPE type{};
    D3D12_RESOURCE_BARRIER_FLAGS flags{};
    ResourceRef resource{};
    ResourceRef aliasBefore{};
    D3D12_RESOURCE_STATES before{};
    D3D12_RESOURCE_STATES after{};
    UINT subresource{};
    std::uint64_t indexedDrawsBefore{};
    std::uint64_t instancedDrawsBefore{};
    std::uint64_t dispatchesBefore{};
};

struct Access {
    D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE begin{};
    D3D12_RENDER_PASS_ENDING_ACCESS_TYPE end{};
};

enum class Kind { Render, RenderPass, Compute, Copy, ClearOnly };

struct ModuleCalls {
    ModuleId module{};
    std::uint64_t indexedDraws{};
    std::uint64_t instancedDraws{};
    std::uint64_t dispatches{};
};

struct Pass {
    Kind kind{};
    Site first;
    Qpc lastQpc{};
    Bindings bindings;
    std::vector<Clear> clears{};
    std::vector<Copy> copies{};
    std::vector<Barrier> barriers{};
    std::vector<ModuleCalls> nativeCalls{};
    std::uint64_t drawIndexedCount{};
    std::uint64_t drawInstancedCount{};
    std::uint64_t totalIndexCount{};
    std::uint64_t totalVertexCount{};
    std::uint64_t dispatchCount{};
    UINT nativeFlags{};
    std::array<Access, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> nativeRtvs{};
    std::optional<std::array<Access, 2>> nativeDepthStencil{};
    Qpc nativeEndQpc{};

    void countNativeCall(ModuleId module, bool indexed, bool dispatch);
};

struct List {
    Address ptr{};
    Qpc createQpc{};
    Qpc resetQpc{};
    Qpc closeQpc{};
    ModuleId recordModule{};
    std::vector<Pass> passes;
};

struct Recording {
    std::shared_ptr<List> list;
    Bindings bindings{};
    bool native{};
    bool breakPass{};
    bool submitted{};
};

struct SubmittedList {
    Address ptr{};
    std::shared_ptr<const List> list;
};

struct Submission {
    Site site;
    DWORD threadId{};
    Address queue{};
    D3D12_COMMAND_LIST_TYPE queueType{};
    UINT listCount{};
    std::vector<SubmittedList> lists{};
};

struct SwapChain {
    Address ptr{};
    Address queue{};
    UINT width{};
    UINT height{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::vector<ResourceRef> buffers;
};

struct Present {
    Site site;
    Address swapChain{};
    std::optional<UINT> backBufferIndex;
    const char* method{};
};

struct Frame {
    Present start;
    Present end;
    std::vector<Submission> submissions;
};

struct Capture {
    std::string id;
    std::filesystem::path directory;
    std::vector<Module> modules;
    std::map<std::string, HookStatus> hooks;
    std::vector<SwapChain> swapChains;
    std::array<Frame, 2> frames;
    std::unordered_map<std::uint64_t, Resource> resources;
    std::unordered_map<Address, Recording> recordings;
    std::size_t passCount{};
    std::size_t detailCount{};
    std::size_t submittedListCount{};
    std::uint64_t truncatedRecords{};
    std::uint64_t observationErrors{};
    std::uint64_t metadataEvictions{};
    std::uint64_t unknownRangeBindings{};
    std::uint64_t omittedNonAttachmentBarriers{};

    [[nodiscard]] ModuleId moduleAt(Address caller) const noexcept;
    [[nodiscard]] std::string_view moduleName(ModuleId module) const noexcept;
    [[nodiscard]] Recording* recording(Address ptr, Site site);
    [[nodiscard]] Pass* pass(Recording& recording, Kind kind, Site site, const Bindings& bindings);
    [[nodiscard]] bool detail(std::size_t count) noexcept;
    void draw(Recording& recording, Site site, bool indexed, UINT count, UINT instances);
};

[[nodiscard]] nlohmann::json toJson(const Capture& capture, Qpc frequency);
void writeCapture(const Capture& capture);

} // namespace horizon::rd::probe::d3d12
