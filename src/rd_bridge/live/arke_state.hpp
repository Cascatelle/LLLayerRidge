#pragma once

// Shadow of the host's graphics command-list state for the Arke distant
// terrain provider callback.
//
// Arke calls the provider's record callback in the middle of its own command
// list. The LOD renderer uses its own descriptor heap, root signature, PSO,
// depth buffer and render targets, so the host bindings must be restored after
// the callback. D3D12 has no getters for this state, therefore the bridge
// tracks the host's setter calls in a thread-local shadow while Arke is active.

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace horizon::rd::live::arke_state {

struct RootParameter {
    enum class Kind : std::uint8_t {
        None,
        ConstantBuffer,
        ShaderResource,
        UnorderedAccess,
        DescriptorTable,
        Constants,
    };

    Kind kind{Kind::None};
    std::uint64_t value{};
    std::uint16_t constantCount{};
    std::array<std::uint32_t, 64> constants{};
};

struct GraphicsState {
    bool descriptorHeapsSet{};
    std::array<ID3D12DescriptorHeap*, 2> descriptorHeaps{};
    std::uint32_t descriptorHeapCount{};
    bool rootSignatureSet{};
    ID3D12RootSignature* rootSignature{};
    bool pipelineSet{};
    ID3D12PipelineState* pipeline{};
    std::array<RootParameter, 64> rootParameters{};
    bool renderTargetsSet{};
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> renderTargets{};
    std::uint32_t renderTargetCount{};
    bool hasDepthStencil{};
    D3D12_CPU_DESCRIPTOR_HANDLE depthStencil{};
    bool viewportsSet{};
    std::array<D3D12_VIEWPORT, 16> viewports{};
    std::uint32_t viewportCount{};
    bool scissorsSet{};
    std::array<D3D12_RECT, 16> scissors{};
    std::uint32_t scissorCount{};
    bool renderPassOpen{};
};

inline thread_local GraphicsState current{};

inline void resetForNewList(ID3D12PipelineState* initialPipeline) {
    current = {};
    // D3D12 Reset/ClearState leave the command list with a known empty state.
    current.descriptorHeapsSet = true;
    current.rootSignatureSet = true;
    current.pipelineSet = true;
    current.pipeline = initialPipeline;
    current.renderTargetsSet = true;
    current.viewportsSet = true;
    current.scissorsSet = true;
}

inline void setRenderPassOpen(bool open) {
    current.renderPassOpen = open;
}

inline void setDescriptorHeaps(std::uint32_t count, ID3D12DescriptorHeap* const* heaps) {
    current.descriptorHeapsSet = true;
    current.descriptorHeapCount = std::min<std::uint32_t>(count, 2);
    current.descriptorHeaps = {};
    for (std::uint32_t i = 0; i < current.descriptorHeapCount; ++i) {
        current.descriptorHeaps[i] = heaps ? heaps[i] : nullptr;
    }
}

inline void setRootSignature(ID3D12RootSignature* signature) {
    if (current.rootSignature != signature) {
        current.rootParameters = {};
        current.rootSignature = signature;
    }
    current.rootSignatureSet = true;
}

inline void setPipeline(ID3D12PipelineState* pipeline) {
    current.pipelineSet = true;
    current.pipeline = pipeline;
}

inline RootParameter* parameter(std::uint32_t index) {
    return index < current.rootParameters.size() ? &current.rootParameters[index] : nullptr;
}

inline void setDescriptorTable(std::uint32_t index, D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    if (auto* p = parameter(index)) {
        p->kind = RootParameter::Kind::DescriptorTable;
        p->value = handle.ptr;
    }
}

inline void setConstantBuffer(std::uint32_t index, D3D12_GPU_VIRTUAL_ADDRESS address) {
    if (auto* p = parameter(index)) {
        p->kind = RootParameter::Kind::ConstantBuffer;
        p->value = address;
    }
}

inline void setShaderResource(std::uint32_t index, D3D12_GPU_VIRTUAL_ADDRESS address) {
    if (auto* p = parameter(index)) {
        p->kind = RootParameter::Kind::ShaderResource;
        p->value = address;
    }
}

inline void setUnorderedAccess(std::uint32_t index, D3D12_GPU_VIRTUAL_ADDRESS address) {
    if (auto* p = parameter(index)) {
        p->kind = RootParameter::Kind::UnorderedAccess;
        p->value = address;
    }
}

inline void setConstant(std::uint32_t index, std::uint32_t value, std::uint32_t offset) {
    if (auto* p = parameter(index); p && offset < p->constants.size()) {
        p->kind = RootParameter::Kind::Constants;
        p->constants[offset] = value;
        p->constantCount = std::max<std::uint16_t>(p->constantCount, static_cast<std::uint16_t>(offset + 1));
    }
}

inline void setConstants(std::uint32_t index, std::uint32_t count, void const* data, std::uint32_t offset) {
    auto* p = parameter(index);
    if (!p || !data || offset >= p->constants.size()) return;
    p->kind = RootParameter::Kind::Constants;
    const auto copy = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(p->constants.size()) - offset);
    std::memcpy(p->constants.data() + offset, data, static_cast<std::size_t>(copy) * sizeof(std::uint32_t));
    p->constantCount = std::max<std::uint16_t>(
        p->constantCount, static_cast<std::uint16_t>(offset + copy));
}

inline void setViewports(std::uint32_t count, D3D12_VIEWPORT const* viewports) {
    current.viewportsSet = true;
    current.viewportCount = std::min<std::uint32_t>(count, current.viewports.size());
    if (viewports) {
        std::memcpy(current.viewports.data(), viewports, current.viewportCount * sizeof(D3D12_VIEWPORT));
    }
}

inline void setScissors(std::uint32_t count, D3D12_RECT const* rects) {
    current.scissorsSet = true;
    current.scissorCount = std::min<std::uint32_t>(count, current.scissors.size());
    if (rects) {
        std::memcpy(current.scissors.data(), rects, current.scissorCount * sizeof(D3D12_RECT));
    }
}

inline void setRenderTargets(std::uint32_t count, D3D12_CPU_DESCRIPTOR_HANDLE const* handles,
                             bool hasDepth, D3D12_CPU_DESCRIPTOR_HANDLE depth) {
    current.renderTargetsSet = true;
    current.renderTargetCount = std::min<std::uint32_t>(count, current.renderTargets.size());
    if (handles) {
        std::memcpy(current.renderTargets.data(), handles, current.renderTargetCount * sizeof(D3D12_CPU_DESCRIPTOR_HANDLE));
    }
    current.hasDepthStencil = hasDepth;
    current.depthStencil = depth;
}

inline GraphicsState snapshot() {
    return current;
}

inline void restore(ID3D12GraphicsCommandList* list, GraphicsState const& state) {
    if (!list) return;
    if (state.descriptorHeapsSet) {
        list->SetDescriptorHeaps(state.descriptorHeapCount,
                                 state.descriptorHeapCount ? state.descriptorHeaps.data() : nullptr);
    }
    if (state.rootSignatureSet) {
        list->SetGraphicsRootSignature(state.rootSignature);
        // Root parameter values are restored only for the parameters the host
        // explicitly set. Parameters it never set have undefined values after
        // a root signature change; the host sets what it uses before drawing.
        if (state.rootSignature) {
            for (std::uint32_t i = 0; i < state.rootParameters.size(); ++i) {
                const auto& parameter = state.rootParameters[i];
                switch (parameter.kind) {
                case RootParameter::Kind::DescriptorTable:
                    list->SetGraphicsRootDescriptorTable(i, D3D12_GPU_DESCRIPTOR_HANDLE{parameter.value});
                    break;
                case RootParameter::Kind::ConstantBuffer:
                    list->SetGraphicsRootConstantBufferView(i, parameter.value);
                    break;
                case RootParameter::Kind::ShaderResource:
                    list->SetGraphicsRootShaderResourceView(i, parameter.value);
                    break;
                case RootParameter::Kind::UnorderedAccess:
                    list->SetGraphicsRootUnorderedAccessView(i, parameter.value);
                    break;
                case RootParameter::Kind::Constants:
                    list->SetGraphicsRoot32BitConstants(
                        i, std::min<std::uint32_t>(parameter.constantCount, parameter.constants.size()),
                        parameter.constants.data(), 0);
                    break;
                case RootParameter::Kind::None:
                    break;
                }
            }
        }
    }
    if (state.pipelineSet) {
        list->SetPipelineState(state.pipeline);
    }
    if (state.viewportsSet) {
        list->RSSetViewports(state.viewportCount, state.viewportCount ? state.viewports.data() : nullptr);
    }
    if (state.scissorsSet) {
        list->RSSetScissorRects(state.scissorCount, state.scissorCount ? state.scissors.data() : nullptr);
    }
    if (state.renderTargetsSet && !state.renderPassOpen) {
        list->OMSetRenderTargets(state.renderTargetCount,
                                 state.renderTargetCount ? state.renderTargets.data() : nullptr, FALSE,
                                 state.hasDepthStencil ? &state.depthStencil : nullptr);
    }
}

} // namespace horizon::rd::live::arke_state
