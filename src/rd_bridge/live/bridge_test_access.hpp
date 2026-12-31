#pragma once

#include "rd_bridge/live/splice_planner.hpp"

#include <optional>
#include <shared_mutex>

namespace horizon::rd::live {
class D3d12RenderBridge;

// The live tests drive real registered detours through a fake host. These
// controls expose the lock boundary and synthetic producer failures.
struct BridgeTestAccess {
    struct State {
        bool active{}, failed{}, gpu{};
        std::size_t resources{}, transitions{};
        std::optional<AttachmentName> label;
        unsigned submits{};
        std::uint64_t fenceSignalled{};
        const void* v2Renderer{};
    };
    static std::shared_lock<std::shared_mutex> holdReadGate();
    static State read(D3d12RenderBridge& bridge, ID3D12Resource* resource = nullptr, ID3D12GraphicsCommandList* list = nullptr);
    static void stageArkeList(D3d12RenderBridge& bridge, ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list);
    static HRESULT resizeWithBusyContext();
    static void simulateArkeRecordFailure(ID3D12GraphicsCommandList* list, HRESULT result) noexcept;
};
} // namespace horizon::rd::live
