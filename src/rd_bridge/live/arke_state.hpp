#pragma once

#include "rd_bridge/probe/hook_filter.hpp"

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

namespace horizon::rd::live::arke_state {

enum class RootKind : std::uint8_t { ConstantBuffer, ShaderResource, UnorderedAccess, DescriptorTable, Constants };

struct RootState {
    ID3D12RootSignature* signature{};
    std::uint64_t boundMask{}, constantSlots{};
    std::array<std::uint64_t, 64> values{}; // GPU address, descriptor handle, or mask of written DWORD offsets
    std::array<RootKind, 64> kinds{};
    // Root signatures have a total budget of 64 DWORDs. Keep only the DWORDs
    // actually set, ordered by parameter index and then by DWORD offset.
    std::array<std::uint32_t, 64> constants{};

    void reset(ID3D12RootSignature* next = nullptr) noexcept {
        signature = next;
        boundMask = constantSlots = 0;
    }
};

struct GraphicsState {
    std::array<ID3D12DescriptorHeap*, 2> descriptorHeaps{};
    UINT descriptorHeapCount{};
    RootState graphics, compute;
    ID3D12PipelineState* pipeline{};
    bool renderTargetsSet{true};
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets{};
    UINT renderTargetCount{};
    bool hasDepthStencil{};
    D3D12_CPU_DESCRIPTOR_HANDLE depthStencil{};
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    UINT viewportCount{};
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
    UINT scissorCount{};
    bool renderPassOpen{};
    D3D12_PRIMITIVE_TOPOLOGY topology{D3D_PRIMITIVE_TOPOLOGY_UNDEFINED};
    std::optional<D3D12_INDEX_BUFFER_VIEW> indexBuffer;
    std::array<D3D12_VERTEX_BUFFER_VIEW, 2> vertexBuffers{};
};

static_assert(sizeof(GraphicsState) <= 2560, "Keep the Arke state shadow within 2.5 KiB");

struct Entry {
    std::atomic_bool open{true};
    UINT rtvStep{};
    GraphicsState state{};
};

inline std::shared_mutex listMutex;
inline std::unordered_map<IUnknown*, std::shared_ptr<Entry>> openLists;

inline constexpr std::size_t kMaxOpenLists = 4096;
inline std::atomic_uint64_t listGeneration{1}, shadowReset{1};
inline thread_local probe::RecentFour<ID3D12GraphicsCommandList*, std::shared_ptr<Entry>> recentLists;

inline IUnknown* listIdentity(ID3D12GraphicsCommandList* list) noexcept {
    IUnknown* identity{};
    if (list && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&identity)))) {
        identity->Release(); // The host owns the command list.
        return identity;
    }
    return nullptr;
}

inline Entry* find(ID3D12GraphicsCommandList* list) noexcept {
    if (!list) return nullptr;
    const auto generation = listGeneration.load(std::memory_order_acquire);
    if (const auto* cached = recentLists.find(list, generation))
        return *cached && (*cached)->open.load(std::memory_order_acquire) ? cached->get() : nullptr;

    const auto key = listIdentity(list);
    std::shared_lock lock(listMutex);
    const auto it = openLists.find(key);
    return recentLists.put(list, it == openLists.end() ? nullptr : it->second,
                           listGeneration.load(std::memory_order_relaxed)).get();
}

inline void resetForNewList(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial,
                            bool (*accept)() noexcept = nullptr, bool fresh = false) noexcept {
    const auto reset = shadowReset.load(std::memory_order_acquire);
    const auto key = listIdentity(list);
    if (!key) return;
    std::unique_lock lock(listMutex);
    if (reset != shadowReset.load(std::memory_order_relaxed) || (accept && !accept())) return;
    try {
        auto it = openLists.find(key);
        if (it == openLists.end()) {
            if (openLists.size() >= kMaxOpenLists) return;
            it = openLists.emplace(key, std::make_shared<Entry>()).first;
            listGeneration.fetch_add(1, std::memory_order_release);
        } else if (fresh) {
            auto entry = std::make_shared<Entry>();
            it->second->open.store(false, std::memory_order_release);
            it->second = std::move(entry);
            listGeneration.fetch_add(1, std::memory_order_release);
        }
        auto& state = it->second->state;
        state.descriptorHeapCount = state.viewportCount = state.scissorCount = state.renderTargetCount = 0;
        state.graphics.reset();
        state.compute.reset();
        state.pipeline = initial;
        state.renderTargetsSet = true;
        state.hasDepthStencil = state.renderPassOpen = false;
        state.topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        state.indexBuffer.reset();
        state.vertexBuffers = {};
        if (auto* cached = recentLists.find(list, listGeneration.load(std::memory_order_relaxed))) *cached = it->second;
        else recentLists.put(list, it->second, listGeneration.load(std::memory_order_relaxed));
    } catch (const std::bad_alloc&) {
        // Hook callbacks cannot throw into the host. An untracked list will not receive a splice.
    }
}

inline void closeList(ID3D12GraphicsCommandList* list) noexcept {
    const auto key = listIdentity(list);
    if (!key) return;
    std::unique_lock lock(listMutex);
    if (const auto it = openLists.find(key); it != openLists.end()) {
        it->second->open.store(false, std::memory_order_release);
        openLists.erase(it);
        listGeneration.fetch_add(1, std::memory_order_release);
    }
}

inline void clearOpenLists() noexcept {
    std::unique_lock lock(listMutex);
    for (const auto& [_, entry] : openLists) entry->open.store(false, std::memory_order_release);
    openLists.clear();
    shadowReset.fetch_add(1, std::memory_order_release);
    listGeneration.fetch_add(1, std::memory_order_release);
    recentLists = {};
}

inline std::optional<GraphicsState> snapshot(ID3D12GraphicsCommandList* list) {
    // Recording and handoff of a single D3D12 list are externally serialized.
    if (const auto* entry = find(list)) return entry->state;
    return std::nullopt;
}

// The provider owns terrain recording while it is driving Arke. The host
// shadow still needs to observe the attachment commands before that short circuit.
template <class Update>
bool observeBeforeRecording(bool captureHostState, bool arkeDriving, Update&& update) {
    if (captureHostState) update();
    return !arkeDriving;
}

inline void setRenderTargets(ID3D12GraphicsCommandList* list, UINT count,
                             const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL contiguous,
                             const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept {
    auto* entry = find(list);
    if (!entry) return;
    auto& state = entry->state;
    state.renderTargetsSet = true;
    state.renderTargetCount = handles ? std::min<UINT>(count, static_cast<UINT>(state.renderTargets.size())) : 0;
    state.hasDepthStencil = depth != nullptr;
    state.depthStencil = depth ? *depth : D3D12_CPU_DESCRIPTOR_HANDLE{};
    if (contiguous && state.renderTargetCount > 1 && !entry->rtvStep) {
        ID3D12Device* device{};
        if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device)))) {
            entry->rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            device->Release();
        }
        if (!entry->rtvStep) {
            state.renderTargetsSet = false;
            return;
        }
    }
    for (UINT i = 0; i < state.renderTargetCount; ++i) {
        state.renderTargets[i] = contiguous
            ? D3D12_CPU_DESCRIPTOR_HANDLE{handles[0].ptr + SIZE_T{i} * entry->rtvStep}
            : handles[i];
    }
}

inline void beginRenderPass(ID3D12GraphicsCommandList4* list, UINT count,
                            const D3D12_RENDER_PASS_RENDER_TARGET_DESC* colors,
                            const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth,
                            D3D12_RENDER_PASS_FLAGS) noexcept {
    if (auto* entry = find(list)) {
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> handles{};
        count = colors ? std::min<UINT>(count, static_cast<UINT>(handles.size())) : 0;
        for (UINT i = 0; i < count; ++i) handles[i] = colors[i].cpuDescriptor;
        setRenderTargets(list, count, handles.data(), FALSE, depth ? &depth->cpuDescriptor : nullptr);
        entry->state.renderPassOpen = true;
    }
}

inline void endRenderPass(ID3D12GraphicsCommandList4* list) noexcept {
    if (auto* entry = find(list)) {
        entry->state.renderPassOpen = false;
        // BeginRenderPass attachments are undefined on the command list after EndRenderPass.
        entry->state.renderTargetsSet = false;
        entry->state.renderTargetCount = 0;
        entry->state.hasDepthStencil = false;
    }
}

inline void setDescriptorHeaps(ID3D12GraphicsCommandList* list, UINT count,
                               ID3D12DescriptorHeap* const* heaps) noexcept {
    auto* entry = find(list);
    if (!entry) return;
    auto& state = entry->state;
    std::array<ID3D12DescriptorHeap*, 2> next{};
    count = heaps ? std::min<UINT>(count, 2) : 0;
    if (count) std::copy_n(heaps, count, next.begin());
    if (state.descriptorHeapCount != count ||
        !std::is_permutation(state.descriptorHeaps.begin(), state.descriptorHeaps.begin() + count, next.begin())) {
        for (auto* root : {&state.graphics, &state.compute}) {
            for (auto mask = root->boundMask; mask; mask &= mask - 1) {
                const auto slot = std::countr_zero(mask);
                if (root->kinds[slot] == RootKind::DescriptorTable) root->boundMask &= ~(std::uint64_t{1} << slot);
            }
        }
    }
    state.descriptorHeapCount = count;
    state.descriptorHeaps = next;
}

inline void setPipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) noexcept {
    if (auto* entry = find(list)) entry->state.pipeline = pipeline;
}

template <bool Compute>
RootState& root(GraphicsState& state) noexcept {
    if constexpr (Compute) return state.compute;
    else return state.graphics;
}

template <bool Compute>
void setRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* signature) noexcept {
    if (auto* entry = find(list)) {
        auto& bindings = root<Compute>(entry->state);
        if (bindings.signature != signature) bindings.reset(signature);
    }
}

inline std::uint64_t lowBits(UINT count) noexcept {
    return count == 64 ? ~std::uint64_t{} : (std::uint64_t{1} << count) - 1;
}

inline UINT constantOffset(const RootState& state, UINT index) noexcept {
    UINT offset{};
    for (auto mask = state.constantSlots & lowBits(index); mask; mask &= mask - 1)
        offset += std::popcount(state.values[std::countr_zero(mask)]);
    return offset;
}

template <bool Compute, RootKind Kind>
void setRootAddress(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) noexcept {
    if (index >= 64) return;
    if (auto* entry = find(list)) {
        auto& state = root<Compute>(entry->state);
        const auto bit = std::uint64_t{1} << index;
        // A bound signature fixes each parameter's type.
        if (state.constantSlots & bit) return;
        state.kinds[index] = Kind;
        state.values[index] = address;
        state.boundMask |= bit;
    }
}

template <bool Compute>
void setDescriptorTable(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept {
    setRootAddress<Compute, RootKind::DescriptorTable>(list, index, handle.ptr);
}

template <bool Compute>
void setConstants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) noexcept {
    if (!data || !count || index >= 64 || offset >= 64) return;
    auto* entry = find(list);
    if (!entry) return;
    auto& state = root<Compute>(entry->state);
    const auto bit = std::uint64_t{1} << index;
    auto previous = (state.constantSlots & bit) ? state.values[index] : 0;
    count = std::min(count, 64 - offset);
    const auto written = lowBits(count) << offset;
    const auto base = constantOffset(state, index);
    auto* values = state.constants.data();
    if ((previous & written) == written) {
        std::memcpy(values + base + std::popcount(previous & lowBits(offset)), data, count * sizeof(UINT));
        return;
    }

    // Extend the packed slice only the first time new offsets are written.
    const auto merged = previous | written;
    const auto added = std::popcount(merged ^ previous);
    const auto end = constantOffset(state, 64);
    if (end + added > state.constants.size()) return;
    const auto previousCount = std::popcount(previous);
    std::move_backward(values + base + previousCount, values + end, values + end + added);
    UINT oldPosition = base + previousCount;
    UINT position = base + std::popcount(merged);
    for (auto mask = merged; mask;) {
        const UINT dword = 63u - std::countl_zero(mask);
        const auto slotBit = std::uint64_t{1} << dword;
        if (previous & slotBit) --oldPosition;
        --position;
        if (written & slotBit) {
            const auto* source = static_cast<const std::byte*>(data) + (dword - offset) * sizeof(UINT);
            std::memcpy(values + position, source, sizeof(UINT));
        } else {
            values[position] = values[oldPosition];
        }
        mask ^= slotBit;
    }
    state.kinds[index] = RootKind::Constants;
    state.values[index] = merged;
    state.constantSlots |= bit;
    state.boundMask |= bit;
}

template <bool Compute>
void setConstant(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) noexcept {
    setConstants<Compute>(list, index, 1, &value, offset);
}

inline void setViewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports) noexcept {
    if (auto* entry = find(list)) {
        auto& state = entry->state;
        state.viewportCount = viewports ? std::min<UINT>(count, static_cast<UINT>(state.viewports.size())) : 0;
        if (state.viewportCount) std::copy_n(viewports, state.viewportCount, state.viewports.begin());
    }
}

inline void setScissors(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects) noexcept {
    if (auto* entry = find(list)) {
        auto& state = entry->state;
        state.scissorCount = rects ? std::min<UINT>(count, static_cast<UINT>(state.scissors.size())) : 0;
        if (state.scissorCount) std::copy_n(rects, state.scissorCount, state.scissors.begin());
    }
}

inline void setTopology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology) noexcept {
    if (auto* entry = find(list)) entry->state.topology = topology;
}

inline void setIndexBuffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view) noexcept {
    if (auto* entry = find(list)) {
        if (view) entry->state.indexBuffer = *view;
        else entry->state.indexBuffer.reset();
    }
}

inline void setVertexBuffers(ID3D12GraphicsCommandList* list, UINT start, UINT count,
                             const D3D12_VERTEX_BUFFER_VIEW* views) noexcept {
    if (auto* entry = find(list)) {
        auto& buffers = entry->state.vertexBuffers;
        if (start >= buffers.size()) return;
        count = std::min<UINT>(count, static_cast<UINT>(buffers.size()) - start);
        for (UINT i = 0; i < count; ++i) buffers[start + i] = views ? views[i] : D3D12_VERTEX_BUFFER_VIEW{};
    }
}

template <bool Compute>
void restoreRoot(ID3D12GraphicsCommandList* list, const RootState& rootState) {
    if constexpr (Compute) list->SetComputeRootSignature(rootState.signature);
    else list->SetGraphicsRootSignature(rootState.signature);
    if (!rootState.signature) return;

    UINT constantPosition{};
    for (auto bound = rootState.boundMask; bound; bound &= bound - 1) {
        const UINT i = std::countr_zero(bound);
        const auto value = rootState.values[i];
        switch (rootState.kinds[i]) {
        case RootKind::DescriptorTable:
            if constexpr (Compute) list->SetComputeRootDescriptorTable(i, {value});
            else list->SetGraphicsRootDescriptorTable(i, {value});
            break;
        case RootKind::ConstantBuffer:
            if constexpr (Compute) list->SetComputeRootConstantBufferView(i, value);
            else list->SetGraphicsRootConstantBufferView(i, value);
            break;
        case RootKind::ShaderResource:
            if constexpr (Compute) list->SetComputeRootShaderResourceView(i, value);
            else list->SetGraphicsRootShaderResourceView(i, value);
            break;
        case RootKind::UnorderedAccess:
            if constexpr (Compute) list->SetComputeRootUnorderedAccessView(i, value);
            else list->SetGraphicsRootUnorderedAccessView(i, value);
            break;
        case RootKind::Constants:
            for (auto remaining = value; remaining;) {
                const UINT begin = std::countr_zero(remaining);
                const UINT count = std::countr_one(remaining >> begin);
                const auto* data = rootState.constants.data() + constantPosition;
                if constexpr (Compute) list->SetComputeRoot32BitConstants(i, count, data, begin);
                else list->SetGraphicsRoot32BitConstants(i, count, data, begin);
                constantPosition += count;
                remaining &= ~(lowBits(count) << begin);
            }
            break;
        }
    }
}

inline void restore(ID3D12GraphicsCommandList* list, const GraphicsState& state) {
    if (!list) return;
    list->SetDescriptorHeaps(state.descriptorHeapCount, state.descriptorHeaps.data());
    restoreRoot<false>(list, state.graphics);
    restoreRoot<true>(list, state.compute);
    // Reset permits an unset PSO and topology; do not replay invalid setter arguments.
    if (state.pipeline) list->SetPipelineState(state.pipeline);
    if (state.topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) list->IASetPrimitiveTopology(state.topology);
    list->IASetIndexBuffer(state.indexBuffer ? &*state.indexBuffer : nullptr);
    list->IASetVertexBuffers(0, static_cast<UINT>(state.vertexBuffers.size()), state.vertexBuffers.data());
    list->RSSetViewports(state.viewportCount, state.viewportCount ? state.viewports.data() : nullptr);
    list->RSSetScissorRects(state.scissorCount, state.scissorCount ? state.scissors.data() : nullptr);
    if (state.renderTargetsSet && !state.renderPassOpen) {
        list->OMSetRenderTargets(state.renderTargetCount, state.renderTargetCount ? state.renderTargets.data() : nullptr,
                                 FALSE, state.hasDepthStencil ? &state.depthStencil : nullptr);
    }
}

} // namespace horizon::rd::live::arke_state
