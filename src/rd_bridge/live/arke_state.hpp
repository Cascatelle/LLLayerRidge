#pragma once

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>

namespace horizon::rd::live::arke_state {

// State setters run on the host's recording threads. A bounded thread-local
// table separates interleaved lists without taking the bridge metadata lock.
struct RootParameter {
    enum class Kind : std::uint8_t { None, ConstantBuffer, ShaderResource, UnorderedAccess, DescriptorTable, Constants };
    Kind kind{};
    std::uint64_t value{}, writtenConstants{};
    std::array<std::uint32_t, 64> constants{};
};

struct RootState {
    ID3D12RootSignature* signature{};
    std::array<RootParameter, 64> parameters{};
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

struct Entry {
    ID3D12GraphicsCommandList* list{};
    std::uint64_t lastUse{};
    UINT rtvStep{};
    GraphicsState state{};
};

struct ListStates {
    std::uint64_t use{};
    std::array<Entry, 16> entries{};
};

inline thread_local std::unique_ptr<ListStates> listStates;

inline Entry* find(ID3D12GraphicsCommandList* list) noexcept {
    if (!list || !listStates) return nullptr;
    for (auto& entry : listStates->entries) {
        if (entry.list == list) {
            entry.lastUse = ++listStates->use;
            return &entry;
        }
    }
    return nullptr;
}

inline void resetForNewList(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial) noexcept {
    if (!list) return;
    if (!listStates) listStates.reset(new (std::nothrow) ListStates);
    if (!listStates) return;
    auto* entry = find(list);
    if (!entry) {
        entry = &*std::ranges::min_element(listStates->entries, {}, &Entry::lastUse);
        entry->list = list;
        entry->lastUse = ++listStates->use;
        entry->rtvStep = 0;
    }
    entry->state = {};
    entry->state.pipeline = initial;
}

inline void closeList(ID3D12GraphicsCommandList* list) noexcept {
    if (auto* entry = find(list)) {
        entry->list = nullptr;
        entry->lastUse = 0;
    }
}

inline std::optional<GraphicsState> snapshot(ID3D12GraphicsCommandList* list) {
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
        for (auto* root : {&state.graphics, &state.compute})
            for (auto& parameter : root->parameters)
                if (parameter.kind == RootParameter::Kind::DescriptorTable) parameter.kind = RootParameter::Kind::None;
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
        if (bindings.signature != signature) {
            bindings.parameters = {};
            bindings.signature = signature;
        }
    }
}

template <bool Compute>
RootParameter* parameter(ID3D12GraphicsCommandList* list, UINT index) noexcept {
    if (auto* entry = find(list)) {
        auto& parameters = root<Compute>(entry->state).parameters;
        if (index < parameters.size()) return &parameters[index];
    }
    return nullptr;
}

template <bool Compute, RootParameter::Kind Kind>
void setRootAddress(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) noexcept {
    if (auto* p = parameter<Compute>(list, index)) {
        p->kind = Kind;
        p->value = address;
    }
}

template <bool Compute>
void setDescriptorTable(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept {
    setRootAddress<Compute, RootParameter::Kind::DescriptorTable>(list, index, handle.ptr);
}

template <bool Compute>
void setConstants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) noexcept {
    auto* p = parameter<Compute>(list, index);
    if (!p || !data || offset >= p->constants.size()) return;
    p->kind = RootParameter::Kind::Constants;
    const auto copy = std::min<UINT>(count, static_cast<UINT>(p->constants.size()) - offset);
    std::memcpy(p->constants.data() + offset, data, copy * sizeof(UINT));
    for (UINT i = 0; i < copy; ++i) p->writtenConstants |= std::uint64_t{1} << (offset + i);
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

    for (UINT i = 0; i < rootState.parameters.size(); ++i) {
        const auto& parameter = rootState.parameters[i];
        switch (parameter.kind) {
        case RootParameter::Kind::DescriptorTable:
            if constexpr (Compute) list->SetComputeRootDescriptorTable(i, {parameter.value});
            else list->SetGraphicsRootDescriptorTable(i, {parameter.value});
            break;
        case RootParameter::Kind::ConstantBuffer:
            if constexpr (Compute) list->SetComputeRootConstantBufferView(i, parameter.value);
            else list->SetGraphicsRootConstantBufferView(i, parameter.value);
            break;
        case RootParameter::Kind::ShaderResource:
            if constexpr (Compute) list->SetComputeRootShaderResourceView(i, parameter.value);
            else list->SetGraphicsRootShaderResourceView(i, parameter.value);
            break;
        case RootParameter::Kind::UnorderedAccess:
            if constexpr (Compute) list->SetComputeRootUnorderedAccessView(i, parameter.value);
            else list->SetGraphicsRootUnorderedAccessView(i, parameter.value);
            break;
        case RootParameter::Kind::Constants:
            for (UINT begin = 0; begin < parameter.constants.size();) {
                if (!(parameter.writtenConstants & (std::uint64_t{1} << begin))) {
                    ++begin;
                    continue;
                }
                UINT end = begin + 1;
                while (end < parameter.constants.size() && (parameter.writtenConstants & (std::uint64_t{1} << end))) ++end;
                if constexpr (Compute) list->SetComputeRoot32BitConstants(i, end - begin, parameter.constants.data() + begin, begin);
                else list->SetGraphicsRoot32BitConstants(i, end - begin, parameter.constants.data() + begin, begin);
                begin = end;
            }
            break;
        case RootParameter::Kind::None:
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
