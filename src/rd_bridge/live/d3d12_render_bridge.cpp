#include "rd_bridge/probe/hook_activity.hpp"
#include "rd_bridge/probe/hook_filter.hpp"
#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "rd_bridge/live/bridge_test_access.hpp"
#include "rd_bridge/live/v2_transfer_queue.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "rd_bridge/live/splice_planner.hpp"
#include "rd_bridge/live/clear_depth_probe.hpp"
#include "rd_bridge/live/metadata_budget.hpp"
#include "rd_bridge/live/lod_projection.hpp"
#include "rd_bridge/live/voxy_camera_history.hpp"
#include "rd_bridge/live/arke_frame.hpp"
#include "rd_bridge/live/arke_state.hpp"
#include <unordered_set>

#include <Windows.h>
#include <DirectXMath.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <memory_resource>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace horizon::rd::live {
namespace {

using Microsoft::WRL::ComPtr;
using render::RenderMode;
constexpr std::size_t kFrameSlots = horizon::render::v2::kFrameRingCount;
constexpr std::size_t kPendingTiles = 1024;
constexpr DWORD kWaitMs = 2000;
constexpr std::size_t kHookImplementations = 4;
constexpr std::size_t kMaxPasses = 512;
constexpr std::size_t kMaxResources = 32768;
constexpr std::size_t kMaxDescriptors = 65536;
constexpr GUID kAttachmentIdentity{0xc95efcac, 0x98e1, 0x4164, {0x94, 0x54, 0x7a, 0x97, 0x23, 0x24, 0x9d, 0x71}};
constexpr GUID kMaterialIdStorage{0x9cfc9231, 0xfc69, 0x49e3, {0xba,0xcf,0xdf,0xa3,0x08,0x55,0x32,0xf5}};
constexpr GUID kShaderpackStorage{0x1f332ab9, 0x332c, 0x4bcb, {0xa6,0x91,0x76,0x67,0xa4,0x11,0xb0,0x0f}};
constexpr auto kPixelResource = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

struct D3dError : std::runtime_error {
    HRESULT result;
    D3dError(HRESULT hr, const char* operation)
        : std::runtime_error(std::format("{} failed (0x{:08X})", operation, static_cast<UINT>(hr))), result(hr) {}
};

void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw D3dError(hr, operation);
}

bool deviceLost(HRESULT result) noexcept {
    return result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET;
}

HRESULT d3dResult(const std::exception& error) noexcept {
    if (const auto* d3d = dynamic_cast<const D3dError*>(&error)) return d3d->result;
    return S_OK;
}

std::int64_t now() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

const char* modeName(std::optional<RenderMode> mode) {
    if (!mode) return "none";
    switch (*mode) {
    case RenderMode::ArkeL1Composite: return "ArkeL1Composite";
    case RenderMode::VanillaDeferredHdr: return "VanillaDeferredHdr";
    case RenderMode::VanillaClassicDx12: return "VanillaClassicDx12";
    case RenderMode::ArkeShaderpack: return "ArkeShaderpack";
    case RenderMode::VanillaRayTracedComposite: return "VanillaRayTracedComposite";
    case RenderMode::StandaloneViewer: return "StandaloneViewer";
    }
    return "unknown";
}

template<class Desc>
bool isAttachmentDesc(const Desc& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
        desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
}

bool isAttachment(const D3D12_RESOURCE_DESC& desc) { return isAttachmentDesc(desc); }

bool trackedState(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
        format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        format == DXGI_FORMAT_B8G8R8A8_TYPELESS || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
        format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
        format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
        format == DXGI_FORMAT_R11G11B10_FLOAT ||
        format == DXGI_FORMAT_R32_TYPELESS || format == DXGI_FORMAT_D32_FLOAT ||
        format == DXGI_FORMAT_D24_UNORM_S8_UINT || format == DXGI_FORMAT_R24G8_TYPELESS;
}

auto makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count) {
    const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "Create host view descriptors");
    return heap;
}

void makeSrv(ID3D12Device* device, ID3D12Resource* texture, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(texture, &desc, handle);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

struct GpuFrame {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::uint64_t fence{};
    std::array<ComPtr<ID3D12Resource>, 3> spliceTextures;
};

struct GpuContext {
    ComPtr<ID3D12CommandQueue> queue; // Only our queue/device and objects are owned here.
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    std::array<GpuFrame, kFrameSlots> frames;
    ComPtr<ID3D12DescriptorHeap> rtv, dsv, srv;
    UINT srvStride{};
    struct CachedViewKey {
        ID3D12Resource* resource{};
        std::uint64_t identity{};
        std::uint64_t generation{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        UINT samples{};
        bool operator==(const CachedViewKey&) const = default;
    };
    CachedViewKey cachedRtv{}, cachedDsv{}, cachedDepthSrv{}, cachedSkySrv{};
    std::unique_ptr<render::LodRendererD3D12> renderer;
    std::unique_ptr<render::v2::V2GpuRenderer> v2Renderer;
    std::uint64_t lastExecuted{}, lastSignalled{}, lastReserved{}, tileGeneration{};
    bool arkeSubmitting{};
    std::uint64_t v2Generation{}, v2StyleRevision{}, v2AtlasRevision{};
    std::size_t nextFrame{};
    std::unique_ptr<ClearDepthSample> clearDepthSample, retiredClearDepthSample;
    std::uint64_t clearDepthFence{}, retiredClearDepthFence{};
    std::int64_t clearDepthEpoch{}, clearDepthQpc{};
    std::array<std::uint64_t, 5> clearDepthCounts{};
    bool clearDepthReady{}, clearDepthUnavailable{};
    ClassicClearCapture clearCapture;

    ~GpuContext() { if (event) CloseHandle(event); }

    render::v2::V2GpuRenderer& ensureV2Renderer(RenderMode mode) {
        if (!v2Renderer) {
            v2Renderer = std::make_unique<render::v2::V2GpuRenderer>(device.Get(), mode);
        }
        return *v2Renderer;
    }

    void initialize(ID3D12CommandQueue* hostQueue) {
        queue = hostQueue;
        check(queue->GetDevice(IID_PPV_ARGS(&device)), "Get swap-chain queue device");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "Create LOD fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) check(HRESULT_FROM_WIN32(GetLastError()), "Create LOD fence event");
        for (auto& frame : frames) {
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)),
                  "Create LOD command allocator");
            check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame.allocator.Get(), nullptr,
                  IID_PPV_ARGS(&frame.list)), "Create LOD command list");
            check(frame.list->SetName(L"HorizonLodCmdList"), "Name LOD command list");
            check(frame.list->Close(), "Close initial LOD command list");
        }
        rtv = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
        dsv = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
        srv = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2);
        srvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    }

    bool wait(std::uint64_t value, DWORD timeoutMs = kWaitMs) {
        auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= value) return true;
        // A previous timeout may still have an outstanding event registration. Check the
        // fence after every wake, and keep the timeout total bounded.
        ResetEvent(event);
        if (FAILED(fence->SetEventOnCompletion(value, event))) return false;
        const auto deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const auto time = GetTickCount64();
            if (time >= deadline || WaitForSingleObject(event, static_cast<DWORD>(deadline - time)) != WAIT_OBJECT_0) {
                return fence->GetCompletedValue() >= value;
            }
            completed = fence->GetCompletedValue();
            if (completed >= value) return true;
        }
    }

    void retireSpliceTextures(std::uint64_t completed) {
        for (auto& frame : frames)
            if (frame.fence <= completed) frame.spliceTextures = {};
        if (retiredClearDepthSample && retiredClearDepthFence <= completed) retiredClearDepthSample.reset();
    }

    void discardClearDepth() noexcept {
        if (clearDepthSample && fence->GetCompletedValue() < clearDepthFence) {
            retiredClearDepthFence = clearDepthFence;
            retiredClearDepthSample = std::move(clearDepthSample);
        }
        clearDepthSample.reset();
        clearDepthFence = 0;
        clearDepthReady = clearDepthUnavailable = false;
        clearCapture = {};
    }

    bool drain(bool allowWait = true) {
        if (arkeSubmitting) return false;
        if (!lastExecuted || fence->GetCompletedValue() >= lastExecuted) {
            retireSpliceTextures(lastExecuted);
            return true;
        }
        if (lastSignalled < lastExecuted) {
            if (FAILED(queue->Signal(fence.Get(), lastExecuted))) return FAILED(device->GetDeviceRemovedReason());
            lastSignalled = lastExecuted;
        }
        const bool done = allowWait ? wait(lastExecuted) : fence->GetCompletedValue() >= lastExecuted;
        if (done) retireSpliceTextures(lastExecuted);
        return done;
    }
};

struct alignas(64) DrawBatchEpoch {
    std::atomic_uint32_t value{};
};

struct DrawFastCache {
    const void* list{};
    // Keep only the epoch alive after a Recording is evicted or the bridge stops.
    std::shared_ptr<DrawBatchEpoch> batch;
    std::uint64_t generation{};
    std::uint32_t epoch{};
};

enum class Timing { RecordBefore, RecordAfter, Before, After, HotBefore, HotAfter, HotVoidAfter, Factory, Execute, Present, Resize, State, StateAfter, ResultAfter };

constexpr char const* hresultName(HRESULT hr) noexcept {
    switch (hr) {
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    case E_INVALIDARG: return "E_INVALIDARG";
#ifdef D3D12_ERROR_ADAPTER_NOT_FOUND
    case D3D12_ERROR_ADAPTER_NOT_FOUND: return "D3D12_ERROR_ADAPTER_NOT_FOUND";
#endif
#ifdef D3D12_ERROR_DRIVER_VERSION_MISMATCH
    case D3D12_ERROR_DRIVER_VERSION_MISMATCH: return "D3D12_ERROR_DRIVER_VERSION_MISMATCH";
#endif
    default: return "unknown";
    }
}

} // namespace

struct D3d12RenderBridge::Impl {
    // Declared first so the allocator outlives even retained planner/list snapshots.
    std::pmr::synchronized_pool_resource cameraStorage;
    inline static std::shared_mutex gate;
    // Serializes submission+signal against resize and unload. Never held by metadata detours.
    inline static std::mutex submissionGate;
    // Preserve ordering between calls forwarding to the host queue. The
    // recorder never acquires this mutex and can run while origin is active.
    inline static std::mutex arkeForwardGate;
    inline static Impl* observer{};
    inline static std::atomic<bool> tracking{};
    inline static std::atomic<bool> arkeStateTracking{};
    inline static std::atomic<std::uint64_t> drawCacheGen{1};
    // Protected by gate; cache pointers are only used while holding a shared lock.
    inline static std::uint64_t recordingGeneration{1};
    inline static std::uint64_t arkeSubmissionCookie{}; // gate
    inline static probe::AttachmentFilter transitionResources;
    inline static probe::AttachmentFilter attachmentDescriptors;
    inline static thread_local DrawFastCache tlsDraw{};
    inline static thread_local bool internal{};
    inline static thread_local unsigned factoryDepth{}, exportDepth{}, executeDepth{}, presentDepth{}, resizeDepth{};

    struct InternalScope {
        bool previous = std::exchange(internal,true);
        ~InternalScope() { internal = previous; }
    };
    struct DepthScope {
        unsigned& depth;
        explicit DepthScope(unsigned& value) : depth(value) { ++depth; }
        ~DepthScope() { --depth; }
    };
    struct Origin { void* function; bool occupied; };
    struct Hook { void* target; void* detour; Origin* origin; };

    template <class Fn>
    static void observe(Fn&& fn) noexcept {
        if (internal) return;
        std::lock_guard lock(gate);
        if (auto* state = observer) {
            try {
                fn(*state);
            } catch (const std::exception& e) {
                state->fail(e.what());
            } catch (...) {
                state->fail("D3D12 metadata observation failed");
            }
        }
    }

    template <class Method> struct Signature;

    template <class Result, class Interface, class... Args>
    struct Signature<Result(STDMETHODCALLTYPE Interface::*)(Args...)> {
        template <auto Method, auto Callback, Timing When, auto HostState>
        struct Detours {
            using Fn = Result(STDMETHODCALLTYPE*)(Interface*, Args...);
            inline static std::array<Origin, kHookImplementations> origins{};
            inline static thread_local unsigned depth{};

            template <std::size_t I>
            static Result STDMETHODCALLTYPE call(Interface* self, Args... args) {
                probe::HookActivity activity;
                const auto origin = reinterpret_cast<Fn>(origins[I].function);
                const auto captureHostState = [] {
                    return !internal && arkeStateTracking.load(std::memory_order_relaxed) &&
                           tracking.load(std::memory_order_relaxed);
                };
                if constexpr (When == Timing::State) {
                    if (depth) return origin(self, args...);
                    DepthScope scope(depth);
                    if (captureHostState()) Callback(self, args...);
                    return origin(self, args...);
                } else if constexpr (When == Timing::StateAfter) {
                    if (depth) return origin(self, args...);
                    DepthScope scope(depth);
                    const auto result = origin(self, args...);
                    if (SUCCEEDED(result) && captureHostState()) Callback(self, args...);
                    return result;
                } else if constexpr (When == Timing::RecordAfter && HostState != nullptr) {
                    if (depth) return origin(self, args...);
                    DepthScope scope(depth);
                    const auto result = origin(self, args...);
                    if (SUCCEEDED(result) && depth == 1) {
                        if (captureHostState()) HostState(self, args...);
                        if (!internal && tracking.load(std::memory_order_relaxed) &&
                            horizon::rd::probe::observeHook<Method, true>(isAttachment, args...)) {
                            observeRecording(self, [&](Impl& state) { (state.*Callback)(self, args...); });
                        }
                    }
                    return result;
                } else {
                if (depth && (When == Timing::RecordBefore || When == Timing::HotVoidAfter))
                    return origin(self, args...);
                if constexpr (When == Timing::RecordBefore && HostState != nullptr) {
                    DepthScope scope(depth);
                    if (!arke_state::observeBeforeRecording(captureHostState(), arkeDriving.load(std::memory_order_relaxed),
                                                            [&] { HostState(self, args...); })) return origin(self, args...);
                } else if constexpr (When == Timing::RecordBefore || When == Timing::HotVoidAfter) {
                    if (arkeDriving.load(std::memory_order_relaxed)) return origin(self, args...);
                }
                if constexpr (probe::sameMethod<Method, &ID3D12GraphicsCommandList::ResourceBarrier>) {
                    if (!transitionMayMatter(args...)) return origin(self, args...);
                } else if (!probe::observeHook<Method, true>(isAttachment, args...)) {
                    return origin(self, args...);
                }
                if (internal) return origin(self, args...);
                if constexpr (When == Timing::Execute) {
                    if (!tracking.load(std::memory_order_relaxed) && !arkePendingSubmission.load(std::memory_order_acquire))
                        return origin(self, args...);
                } else if constexpr (When == Timing::HotBefore || When == Timing::HotAfter || When == Timing::HotVoidAfter) {
                    if (!tracking.load(std::memory_order_relaxed)) return origin(self, args...);
                }
                if constexpr (When == Timing::RecordBefore || When == Timing::RecordAfter) {
                    if (!tracking.load(std::memory_order_relaxed) || depth) return origin(self,args...);
                    if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12GraphicsCommandList::DrawInstanced)> ||
                                  std::is_same_v<decltype(Method), decltype(&ID3D12GraphicsCommandList::DrawIndexedInstanced)>) {
                        if (tlsDraw.list == self && tlsDraw.batch &&
                            tlsDraw.generation == drawCacheGen.load(std::memory_order_relaxed) &&
                            tlsDraw.epoch == tlsDraw.batch->value.load(std::memory_order_relaxed)) {
                            return origin(self, args...);
                        }
                    }
                    DepthScope scope(depth);
                    auto record = [&] {
                        const auto needEntry = [&] {
                            if constexpr (probe::sameMethod<Method, &ID3D12GraphicsCommandList::OMSetRenderTargets>)
                                return descriptorMayMatter(args...);
                            return true;
                        };
                        observeRecording(self, [&](Impl& state) { (state.*Callback)(self,args...); }, needEntry);
                    };
                    if constexpr (When == Timing::RecordBefore) { record(); return origin(self,args...); }
                    else { const auto result = origin(self,args...); if (SUCCEEDED(result)) record(); return result; }
                } else if constexpr (When == Timing::Execute) {
                    return Impl::execute(origin, self, args...);
                } else if constexpr (When == Timing::Present) {
                    return Impl::present(origin, self, args...);
                } else if constexpr (When == Timing::Resize) {
                    return Impl::resize(origin, self, args...);
                } else if constexpr (When == Timing::ResultAfter) {
                    const auto result = origin(self, args...);
                    observe([&](Impl& state) { (state.*Callback)(self, args..., result); });
                    return result;
                } else {
                    auto& level = When == Timing::Factory ? factoryDepth : depth;
                    if (level != 0) return origin(self, args...);
                    DepthScope scope(level);
                    if constexpr (When == Timing::HotVoidAfter) {
                        origin(self, args...);
                        MarkerCopy copy = observeClearColor(self, args...);
                        recordMarkerCopy(self, copy);
                        return;
                    } else if constexpr (When == Timing::After || When == Timing::HotAfter || When == Timing::Factory) {
                        const auto result = origin(self, args...);
                        if (SUCCEEDED(result)) {
                            if constexpr (probe::sameMethod<Method, &ID3D12Object::SetName>)
                                observeName(self, args...);
                            else observe([&](Impl& state) { (state.*Callback)(self, args...); });
                        }
                        return result;
                    } else {
                        observe([&](Impl& state) { (state.*Callback)(self, args...); });
                        return origin(self, args...);
                    }
                }
                }
            }

            template <std::size_t... I>
            static constexpr auto addresses(std::index_sequence<I...>) {
                return std::array<Fn, sizeof...(I)>{&call<I>...};
            }

            static void install(Impl& state, const char* name, void* target) {
                const auto slot = std::ranges::find(origins, false, &Origin::occupied);
                if (slot == origins.end()) throw std::runtime_error(std::format("{} exceeded hook implementations", name));
                constexpr auto detours = addresses(std::make_index_sequence<kHookImplementations>{});
                state.install(name, target, reinterpret_cast<void*>(detours[slot - origins.begin()]), *slot);
            }
        };
    };

    template <auto Method, auto Callback, Timing When, auto HostState = nullptr>
    void hook(const char* name, const void* object, std::size_t slot) {
        if (!object) return;
        auto* target = (*reinterpret_cast<void* const* const*>(object))[slot];
        if (target && !attempted.contains(target)) {
            Signature<decltype(Method)>::template Detours<Method, Callback, When, HostState>::install(*this, name, target);
        }
    }

    void install(const char* name, void* target, void* detour, Origin& origin) {
        if (!target) throw std::runtime_error(std::format("{} export unavailable", name));
        attempted.try_emplace(target, name);
        HMODULE module{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(target), &module)) {
            if (std::ranges::find(modules, module) == modules.end()) {
                try {
                    modules.push_back(module);
                } catch (...) {
                    FreeLibrary(module);
                    throw;
                }
            } else {
                FreeLibrary(module);
            }
        }
        hooks.push_back({target, detour, &origin});
        if (const auto error = ops.hook(target, detour, &origin.function, true); error != 0) {
            hooks.pop_back();
            throw std::runtime_error(std::format("{} hook failed ({})", name, error));
        }
        origin.occupied = true;
    }

    struct Resource {
        D3D12_RESOURCE_DESC desc{};
        std::uint64_t identity{};
        AttachmentName name{};
        IDXGISwapChain* swap{};
        std::optional<UINT> index;
        std::uint64_t lastUse{};
    };
    struct View {
        ID3D12Resource* resource{};
        std::uint64_t identity{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        bool readOnly{};
        std::uint64_t lastUse{};
    };
    struct ShaderpackInput {
        ShaderpackPayload payload{};
        std::uint64_t identity{};
        ComPtr<ID3D12Resource> texture;
        ComPtr<ID3D12DescriptorHeap> rtv;
        std::atomic_bool initialized{};
    };
    std::shared_ptr<ShaderpackInput> currentInput, currentTranslucent;
    struct Recording {
        std::shared_ptr<ShaderpackInput> shaderpack;
        std::shared_ptr<ShaderpackInput> translucent;
        // State at list entry, before Arke changes or draws to the feedback target.
        struct TimingTarget {
            ComPtr<ID3D12Resource> resource;
            D3D12_RESOURCE_STATES before{};
            bool usable{};
        };
        std::array<TimingTarget, 2> timing{};
        bool consumesTranslucent{};
        bool consumesInput{};
        CommandListSummary summary{.complete=false};
        PassSummary bindings;
        std::shared_ptr<const CameraState> shaderpackCamera;
        UINT rtvStep{};
        bool batchOpen{};
        bool closed{};
        bool submitted{};
        std::uint64_t lastUse{}, submissionCookie{};
        std::shared_ptr<DrawBatchEpoch> batchEpoch;

        void invalidateDrawBatch() noexcept {
            if (batchEpoch) batchEpoch->value.fetch_add(1, std::memory_order_relaxed);
        }

        void releaseAttachments() noexcept {
            timing = {};
            translucent.reset();
            shaderpack.reset();
            shaderpackCamera.reset();
            summary.shaderpackTranslucent.reset();
            summary.shaderpackInput.reset();
            summary.resolvedHdrWidth = summary.resolvedHdrHeight = 0;
            summary.passes.clear();
            summary.endStates.clear();
            summary.suspendsRenderPass = summary.resumesRenderPass = false;
            bindings = {};
            consumesInput = consumesTranslucent = batchOpen = false;
        }
    };
    struct Swap {
        IDXGISwapChain3* chain3{}; // Non-owning alias, valid during calls on this swap.
        DXGI_COLOR_SPACE_TYPE colorSpace{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
        ID3D12CommandQueue* queue{};
        ID3D12Device* device{};
        UINT width{}, height{};
        std::optional<UINT> backBuffer;
        std::int64_t lastPresent{};
        bool gameWindow{};
        HWND window{};
    };
    probe::HookOps ops{};
    probe::D3d12TopologyProbe::ErrorHandler onError;
    BridgeSettings settings;
    // Read/write only under submissionGate. Never invoke user callbacks under gate.
    std::vector<Hook> hooks;
    std::unordered_map<void*, std::string_view> attempted;
    std::vector<HMODULE> modules;
    std::unordered_map<ID3D12Resource*, Resource> resources;
    std::unordered_map<SIZE_T, View> rtvs, dsvs;
    std::unordered_map<const void*, Recording> recordings;
    // ID3D12GraphicsCommandList4's inherited methods are allowed a different COM address.
    std::unordered_map<const void*, const void*> listAliases;
    std::unordered_map<IDXGISwapChain*, Swap> swaps;
    std::unordered_map<const void*, IDXGISwapChain*> swapAliases;
    IDXGISwapChain* mainSwap{};
    inline static std::atomic<ID3D12CommandQueue*> mainSwapQueue{};
    std::uint64_t mainPresentCount{};
    VoxyCameraHistory voxyCameras;
    std::condition_variable_any queueSpace;
    std::deque<std::vector<lod::TileUpdate>> pending;
    std::size_t pendingCount{};
    V2TransferQueue v2Queue;
    std::mutex v2StyleMutex;
    lod::v2::QuadStyleTable v2StyleTable;
    bool v2StyleSynced{};
    mutable std::shared_mutex cameraMutex;
    std::shared_ptr<const CameraState> camera{std::make_shared<const CameraState>()};
    std::uint64_t metadataUse{};
    Recording untrackedList;
    SplicePlannerScratch plannerScratch;
    std::vector<lod::TileUpdate> legacyUploads;
    std::vector<const CommandListSummary*> submissionSummaries;
    std::vector<ID3D12CommandList*> patchedLists;
    std::unordered_map<ID3D12Device*,std::array<UINT,2>> descriptorSteps;
    std::array<std::uint64_t, 3> lastTargets{};
    unsigned lastSamples{};
    DXGI_FORMAT lastDepthFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT lastDepthViewFormat{DXGI_FORMAT_UNKNOWN};
    bool lastDepthShaderReadable{}, lastHardwareDepth{};
    std::uint64_t lastDepthContractFence{};
    std::int64_t worldEpoch{}, frequency{};
    std::uint64_t resourceId{}, resourceGeneration{}, tileGeneration{}, spliceCount{}, errors{};
    std::atomic<std::int64_t> requestedEpoch{}, uploadedEpoch{};
    std::atomic<std::int64_t> classicCaptureRequestedEpoch{};
    std::atomic_bool clearCaptureReady{};
    struct DiagGpuState {
        HRESULT removed{S_OK};
        render::OcclusionStats occlusion{};
        bool clearDepthReady{}, clearDepthUnavailable{};
        std::uint64_t clearDepthFence{};
        std::int64_t clearDepthEpoch{}, clearDepthQpc{};
        std::array<std::uint64_t, 5> clearDepthCounts{};
    } diagGpu;
    bool deviceLossLogged{};
    std::atomic_bool drawPermitted{};
    std::atomic<std::size_t> uploaded{};
    enum class TerrainWork { None, Draw, Clear };
    std::atomic<TerrainWork> lastTerrainWork{TerrainWork::None};
    std::optional<RenderMode> lastMode;
    struct MatchedPath { std::int64_t epoch{}; RenderMode mode{}; };
    std::atomic<MatchedPath> matchedPath{};
    std::atomic_bool vanillaMode{}, continuousSurface{};
    std::atomic<std::int64_t> lastSplice{};
    std::int64_t lastEmptyModeCheck{};
    bool active{}, failed{};
    std::shared_ptr<GpuContext> gpu;
    std::atomic<std::int64_t> reuploadEpoch{};
    struct ArkeApi {
        PFN_ArkeLodRegister registerProvider{};
        PFN_ArkeLodUnregister unregisterProvider{};
        PFN_ArkeLodDefineBlocks defineBlocks{};
    };
    ArkeApi arkeApi;
    std::mutex arkeMutex;
    inline static std::atomic<PFN_ArkeLodStatus> arkeStatus{};
    inline static std::atomic<bool> arkeDriving{}, arkePendingSubmission{};
    std::vector<std::pair<std::string, std::uint32_t>> arkeBlocks;
    const void* arkePendingList{};
    std::uint64_t arkePendingFence{};

    void syncEpoch() {
        const auto epoch = requestedEpoch.load();
        if (worldEpoch == epoch) return;
        worldEpoch = epoch;
        voxyCameras = {};
        ++tileGeneration;
        lastEmptyModeCheck = 0;
        lastTerrainWork = TerrainWork::None;
        vanillaMode = false;
        continuousSurface = false;
        pending.clear();
        pendingCount = 0;
        uploaded = 0;
        v2Queue.setEpoch(epoch);
        queueSpace.notify_all();
    }

    lod::TileUpdate* pendingSingle(const lod::TileKey& key) {
        // Cut changes are ordered transactions. Coalesce single-tile edits only
        // within the suffix after the last cut change.
        for (auto it = pending.rbegin(); it != pending.rend() && it->size() == 1; ++it) {
            if (it->front().key == key) return &it->front();
        }
        return nullptr;
    }

    bool queueTiles(std::int64_t epoch, std::vector<lod::TileUpdate> changes) {
        if (!active || failed || epoch != worldEpoch || epoch != requestedEpoch) return false;
        if (changes.empty()) return true;
        if (changes.size() == 1) {
            if (auto* previous = pendingSingle(changes.front().key)) {
                *previous = std::move(changes.front());
                return true;
            }
        }
        if (changes.size() > kPendingTiles - pendingCount) return false;
        pendingCount += changes.size();
        pending.push_back(std::move(changes));
        return true;
    }

    bool queueTile(std::int64_t epoch, const lod::TileKey& key, std::optional<lod::TileMesh> mesh) {
        std::vector<lod::TileUpdate> changes;
        changes.push_back({key, std::move(mesh)});
        return queueTiles(epoch, std::move(changes));
    }

    void fail(std::string_view message) noexcept {
        ++errors;
        if (std::exchange(failed, true)) return;
        matchedPath.store({});
        tracking.store(false, std::memory_order_relaxed);
        pending.clear();
        pendingCount = 0;
        uploaded = 0;
        v2Queue.setFailed(true);
        queueSpace.notify_all();
        try {
            if (onError) onError(message);
        } catch (...) {
        }
    }

    // 在持有 gate 时调用。DXGI/D3D12 设备丢失的详细原因只在这里落日志，
    // 并保留第一次结果，避免后续 Present/GetDeviceRemovedReason 反复刷屏。
    void logDeviceLoss(HRESULT result, HRESULT reason, char const* source) noexcept {
        if (deviceLossLogged || (SUCCEEDED(result) && SUCCEEDED(reason))) return;
        deviceLossLogged = true;
        diagGpu.removed = FAILED(reason) ? reason : result;
        if (!onError) return;
        try {
            onError(std::format(
                "D3D12 device lost ({}) result=0x{:08X} ({}), deviceRemovedReason=0x{:08X} ({})",
                source, static_cast<std::uint32_t>(result), hresultName(result),
                static_cast<std::uint32_t>(reason), hresultName(reason)));
        } catch (...) {
        }
    }

    void clearPendingArkeList() noexcept {
        arkePendingList = nullptr;
        arkePendingFence = 0;
        arkePendingSubmission.store(false, std::memory_order_release);
    }

    void releaseInactiveGpu() {
        InternalScope internal;
        auto* ctx = gpu.get();
        if (!ctx) return;
        ctx->discardClearDepth();
        if (arkePendingList || !ctx->drain()) {
            ctx->v2Generation = 0;
            return;
        }
        const auto completed = ctx->fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            recoverDeviceLoss(ctx->device.Get(), DXGI_ERROR_DEVICE_REMOVED, "Release world resources");
            return;
        }
        if (!ctx->renderer || ctx->renderer->releaseWorldResources(completed))
            ctx->tileGeneration = tileGeneration;
        if (ctx->v2Renderer)
            ctx->v2Generation = ctx->v2Renderer->releaseWorldResources(completed) ? v2Queue.generation() : 0;
    }

    // Both bridge producers use this recovery entry with submissionGate held.
    // A removed device can have in-flight host forwarding holding its own GPU pin.
    bool recoverDeviceLoss(ID3D12Device* device, HRESULT result, const char* source) {
        InternalScope internal;
        const auto reason = device ? device->GetDeviceRemovedReason() : S_OK;
        if (!deviceLost(result) && SUCCEEDED(reason)) return false;
        std::unique_lock lock(gate);
        if (gpu && device && gpu->device.Get() != device) return true;
        if (mainSwap && device) {
            const auto main = swaps.find(mainSwap);
            if (main != swaps.end() && main->second.device && main->second.device != device) return true;
        }
        logDeviceLoss(result, reason, source);
        gpu.reset();
        resources.clear();
        rtvs.clear();
        dsvs.clear();
        recordings.clear();
        untrackedList = {};
        submissionSummaries.clear();
        listAliases.clear();
        descriptorSteps.clear();
        ++recordingGeneration;
        ++resourceGeneration;
        drawCacheGen.fetch_add(1, std::memory_order_relaxed);
        transitionResources.clear();
        attachmentDescriptors.clear();
        currentInput.reset();
        currentTranslucent.reset();
        voxyCameras = {};
        clearPendingArkeList();
        arke_state::clearOpenLists();
        arkeDriving.store(false, std::memory_order_release);
        std::erase_if(swaps, [&](const auto& item) { return !device || item.second.device == device; });
        std::erase_if(swapAliases, [&](const auto& item) { return !swaps.contains(item.second); });
        if (!swaps.contains(mainSwap)) {
            mainSwap = nullptr;
            mainSwapQueue.store(nullptr, std::memory_order_release);
        }
        clearCaptureReady.store(false, std::memory_order_release);
        diagGpu.clearDepthReady = diagGpu.clearDepthUnavailable = false;
        uploaded = 0;
        v2Queue.resetUploadedCounter();
        vanillaMode = false;
        matchedPath.store({});
        lastSplice = 0;
        lastTargets = {};
        reuploadEpoch.store(worldEpoch);
        ++errors;
        return true;
    }

    // 游戏或 Arke 调用 ID3D12Device::GetDeviceRemovedReason 时记录真实原因。
    void getDeviceRemovedReason(ID3D12Device*, HRESULT result) {
        if (FAILED(result)) logDeviceLoss(result, result, "GetDeviceRemovedReason");
    }

    // Present/Present1 失败时，即使游戏还没主动查询 reason，也主动读取一次。
    void presentFailed(IDXGISwapChain* chain, HRESULT result) {
        HRESULT reason = result;
        InternalScope scope;
        if (auto* key = canonicalSwap(chain)) {
            const auto& swap = swaps.at(key);
            if (swap.queue) {
                ComPtr<ID3D12Device> device;
                if (SUCCEEDED(swap.queue->GetDevice(IID_PPV_ARGS(&device)))) {
                    const auto removed = device->GetDeviceRemovedReason();
                    if (FAILED(removed)) reason = removed;
                }
            }
        }
        logDeviceLoss(result, reason, "Present");
    }

    static bool captureArkeLists() noexcept {
        return arkeStateTracking.load(std::memory_order_acquire) && tracking.load(std::memory_order_acquire);
    }

    void deviceHooks(ID3D12Device* device) {
        descriptorSteps[device] = {device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
                                   device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV)};
        hook<&ID3D12Device::CreateCommandQueue, &Impl::createdQueue, Timing::After>("CreateCommandQueue", device, 8);
        hook<&ID3D12Device::CreateCommandList, &Impl::createdList, Timing::After>("CreateCommandList", device, 12);
        hook<&ID3D12Device::CreateRenderTargetView, &Impl::createRtv, Timing::Before>("CreateRenderTargetView", device, 20);
        hook<&ID3D12Device::CreateDepthStencilView, &Impl::createDsv, Timing::Before>("CreateDepthStencilView", device, 21);
        hook<&ID3D12Device::CopyDescriptors, &Impl::copyDescriptors, Timing::Before>("CopyDescriptors", device, 23);
        hook<&ID3D12Device::CopyDescriptorsSimple, &Impl::copySimple, Timing::Before>("CopyDescriptorsSimple", device, 24);
        hook<&ID3D12Device::CreateCommittedResource, &Impl::committed, Timing::After>("CreateCommittedResource", device, 27);
        hook<&ID3D12Device::CreatePlacedResource, &Impl::placed, Timing::After>("CreatePlacedResource", device, 29);
        hook<&ID3D12Device::GetDeviceRemovedReason, &Impl::getDeviceRemovedReason, Timing::ResultAfter>(
            "GetDeviceRemovedReason", device, 37);
        ComPtr<ID3D12Device4> device4;
        device->QueryInterface(IID_PPV_ARGS(&device4));
        hook<&ID3D12Device4::CreateCommandList1, &Impl::createdList1, Timing::After>(
            "CreateCommandList1", device4.Get(), 51);
#if defined(__ID3D12Device8_INTERFACE_DEFINED__)
        ComPtr<ID3D12Device8> device8;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device8)))) {
            hook<&ID3D12Device8::CreateCommittedResource2, &Impl::committed2, Timing::After>(
                "CreateCommittedResource2", device8.Get(), 74);
            hook<&ID3D12Device8::CreatePlacedResource1, &Impl::placed1, Timing::After>(
                "CreatePlacedResource1", device8.Get(), 75);
        }
#endif
#if defined(__ID3D12Device10_INTERFACE_DEFINED__)
        ComPtr<ID3D12Device10> device10;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device10)))) {
            hook<&ID3D12Device10::CreateCommittedResource3, &Impl::committed3, Timing::After>(
                "CreateCommittedResource3", device10.Get(), 81);
            hook<&ID3D12Device10::CreatePlacedResource2, &Impl::placed2, Timing::After>(
                "CreatePlacedResource2", device10.Get(), 82);
        }
#endif
    }

    void queueHooks(ID3D12CommandQueue* queue) {
        hook<&ID3D12CommandQueue::ExecuteCommandLists, nullptr, Timing::Execute>("ExecuteCommandLists", queue, 10);
    }

    void createdQueue(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID, void** out) {
        if (!desc || desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !out || !*out) return;
        ComPtr<ID3D12CommandQueue> queue;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&queue)))) queueHooks(queue.Get());
    }

    static void clearArkeState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial) noexcept {
        arke_state::resetForNewList(list, initial, &captureArkeLists);
    }

    static void resetArkeState(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator*, ID3D12PipelineState* initial) {
        clearArkeState(list, initial);
    }

    void registerList(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, void** out,
                      bool initiallyOpen, ID3D12PipelineState* initial) {
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT || !out || !*out) return;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list)))) return;
        ComPtr<ID3D12CommandList> base;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        list.As(&base);
        list.As(&list4);
        if (base && base.Get() != list.Get()) listAliases[base.Get()] = list.Get();
        if (list4 && list4.Get() != list.Get()) listAliases[list4.Get()] = list.Get();
#if defined(__ID3D12GraphicsCommandList7_INTERFACE_DEFINED__)
        ComPtr<ID3D12GraphicsCommandList7> list7;
        list.As(&list7);
        if (list7 && list7.Get() != list.Get()) listAliases[list7.Get()] = list.Get();
#endif
        listAliases.erase(list.Get());
        ++recordingGeneration;
        if (const auto old = recordings.find(list.Get()); old != recordings.end()) {
            old->second.invalidateDrawBatch();
            recordings.erase(old);
        }
        auto& record = recording(list.Get());
        const auto found = descriptorSteps.find(device);
        record.rtvStep = found != descriptorSteps.end() ? found->second[0] :
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (active) reset(list.Get(), nullptr, initial);
        if (arkeStateTracking.load(std::memory_order_relaxed)) {
            if (initiallyOpen) arke_state::resetForNewList(list.Get(), initial, &captureArkeLists, true);
            else arke_state::closeList(list.Get());
        }

        using List = ID3D12GraphicsCommandList;
        hook<&List::Reset, &Impl::reset, Timing::RecordAfter, &resetArkeState>("Reset", list.Get(), 10);
        hook<&List::DrawInstanced, &Impl::draw, Timing::RecordBefore>("DrawInstanced", list.Get(), 12);
        hook<&List::DrawIndexedInstanced, &Impl::drawIndexed, Timing::RecordBefore>("DrawIndexedInstanced", list.Get(), 13);
        hook<&List::ResourceBarrier, &Impl::barriers, Timing::RecordBefore>("ResourceBarrier", list.Get(), 26);
        hook<&List::OMSetRenderTargets, &Impl::bind, Timing::RecordBefore, &arke_state::setRenderTargets>(
            "OMSetRenderTargets", list.Get(), 46);
        hook<&List::ClearRenderTargetView, &Impl::clearColor, Timing::HotVoidAfter>("ClearRenderTargetView", list.Get(), 48);
        hook<&List::ClearDepthStencilView, &Impl::clearDepth, Timing::RecordBefore>("ClearDepthStencilView", list.Get(), 47);
        hook<&ID3D12GraphicsCommandList4::BeginRenderPass, &Impl::beginPass, Timing::RecordBefore, &arke_state::beginRenderPass>(
            "BeginRenderPass", list4.Get(), 68);
        hook<&ID3D12GraphicsCommandList4::EndRenderPass, &Impl::endPass, Timing::RecordBefore, &arke_state::endRenderPass>(
            "EndRenderPass", list4.Get(), 69);
#if defined(__ID3D12GraphicsCommandList7_INTERFACE_DEFINED__)
        hook<&ID3D12GraphicsCommandList7::Barrier, &Impl::enhancedBarriers, Timing::RecordBefore>(
            "EnhancedBarrier", list7.Get(), 80);
#endif

        // Host graphics state shadow, used only while the Arke provider is active.
        // These hooks must stay lightweight: their only work is a thread-local
        // copy of the last state setter call when Arke is connected.
        using RootKind = arke_state::RootKind;
        hook<&List::Close, &arke_state::closeList, Timing::StateAfter>(
            "ArkeStateClose", list.Get(), 9);
        hook<&List::ClearState, &clearArkeState, Timing::State>(
            "ArkeStateClearState", list.Get(), 11);
        hook<&List::IASetPrimitiveTopology, &arke_state::setTopology, Timing::State>(
            "ArkeStateIASetPrimitiveTopology", list.Get(), 20);
        hook<&List::RSSetViewports, &arke_state::setViewports, Timing::State>(
            "ArkeStateRSSetViewports", list.Get(), 21);
        hook<&List::RSSetScissorRects, &arke_state::setScissors, Timing::State>(
            "ArkeStateRSSetScissorRects", list.Get(), 22);
        hook<&List::SetPipelineState, &arke_state::setPipeline, Timing::State>(
            "ArkeStateSetPipelineState", list.Get(), 25);
        hook<&List::SetDescriptorHeaps, &arke_state::setDescriptorHeaps, Timing::State>(
            "ArkeStateSetDescriptorHeaps", list.Get(), 28);
        hook<&List::SetComputeRootSignature, &arke_state::setRootSignature<true>, Timing::State>(
            "ArkeStateSetComputeRootSignature", list.Get(), 29);
        hook<&List::SetGraphicsRootSignature, &arke_state::setRootSignature<false>, Timing::State>(
            "ArkeStateSetGraphicsRootSignature", list.Get(), 30);
        hook<&List::SetComputeRootDescriptorTable, &arke_state::setDescriptorTable<true>, Timing::State>(
            "ArkeStateSetComputeRootDescriptorTable", list.Get(), 31);
        hook<&List::SetGraphicsRootDescriptorTable, &arke_state::setDescriptorTable<false>, Timing::State>(
            "ArkeStateSetGraphicsRootDescriptorTable", list.Get(), 32);
        hook<&List::SetComputeRoot32BitConstant, &arke_state::setConstant<true>, Timing::State>(
            "ArkeStateSetComputeRoot32BitConstant", list.Get(), 33);
        hook<&List::SetGraphicsRoot32BitConstant, &arke_state::setConstant<false>, Timing::State>(
            "ArkeStateSetGraphicsRoot32BitConstant", list.Get(), 34);
        hook<&List::SetComputeRoot32BitConstants, &arke_state::setConstants<true>, Timing::State>(
            "ArkeStateSetComputeRoot32BitConstants", list.Get(), 35);
        hook<&List::SetGraphicsRoot32BitConstants, &arke_state::setConstants<false>, Timing::State>(
            "ArkeStateSetGraphicsRoot32BitConstants", list.Get(), 36);
        hook<&List::SetComputeRootConstantBufferView, &arke_state::setRootAddress<true, RootKind::ConstantBuffer>, Timing::State>(
            "ArkeStateSetComputeRootConstantBufferView", list.Get(), 37);
        hook<&List::SetGraphicsRootConstantBufferView, &arke_state::setRootAddress<false, RootKind::ConstantBuffer>, Timing::State>(
            "ArkeStateSetGraphicsRootConstantBufferView", list.Get(), 38);
        hook<&List::SetComputeRootShaderResourceView, &arke_state::setRootAddress<true, RootKind::ShaderResource>, Timing::State>(
            "ArkeStateSetComputeRootShaderResourceView", list.Get(), 39);
        hook<&List::SetGraphicsRootShaderResourceView, &arke_state::setRootAddress<false, RootKind::ShaderResource>, Timing::State>(
            "ArkeStateSetGraphicsRootShaderResourceView", list.Get(), 40);
        hook<&List::SetComputeRootUnorderedAccessView, &arke_state::setRootAddress<true, RootKind::UnorderedAccess>, Timing::State>(
            "ArkeStateSetComputeRootUnorderedAccessView", list.Get(), 41);
        hook<&List::SetGraphicsRootUnorderedAccessView, &arke_state::setRootAddress<false, RootKind::UnorderedAccess>, Timing::State>(
            "ArkeStateSetGraphicsRootUnorderedAccessView", list.Get(), 42);
        hook<&List::IASetIndexBuffer, &arke_state::setIndexBuffer, Timing::State>(
            "ArkeStateIASetIndexBuffer", list.Get(), 43);
        hook<&List::IASetVertexBuffers, &arke_state::setVertexBuffers, Timing::State>(
            "ArkeStateIASetVertexBuffers", list.Get(), 44);
    }

    void createdList(ID3D12Device* device, UINT, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator*,
                     ID3D12PipelineState* initial, REFIID, void** out) {
        registerList(device, type, out, true, initial);
    }

    void createdList1(ID3D12Device4* device, UINT, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS, REFIID, void** out) {
        registerList(device, type, out, false, nullptr);
    }

    auto recordedAttachments() const {
        std::unordered_set<std::uint64_t> ids;
        const auto add = [&](const PassSummary& pass) {
            if (pass.depth.identity) ids.insert(pass.depth.identity);
            for (unsigned i=0; i<pass.colorCount; ++i)
                if (pass.colors[i].identity) ids.insert(pass.colors[i].identity);
        };
        for (const auto& [list,record] : recordings) {
            if (record.submitted || !record.summary.complete) continue;
            add(record.bindings);
            for (const auto& pass : record.summary.passes) add(pass);
            for (const auto& [id,state] : record.summary.endStates) ids.insert(id);
        }
        return ids;
    }

    bool critical(const Resource& resource) const {
        return (resource.swap && resource.swap == mainSwap) || resource.name != AttachmentName::Other ||
            std::ranges::find(lastTargets,resource.identity) != lastTargets.end();
    }

    Resource* remember(ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc) {
        std::uint64_t identity{};
        UINT size = sizeof(identity);
        const auto found = resources.find(resource);
        if (found != resources.end() && SUCCEEDED(resource->GetPrivateData(kAttachmentIdentity, &size, &identity)) &&
            identity == found->second.identity) {
            found->second.lastUse = ++metadataUse;
            return &found->second;
        }
        if (resources.size() >= kMaxResources && found == resources.end()) {
            const auto activeIds = recordedAttachments();
            if (!makeMetadataRoom(resources,kMaxResources,[&](const Resource& old) {
                return !critical(old) && !activeIds.contains(old.identity);
            }, [](auto) {})) return nullptr;
        }
        identity = ++resourceId;
        transitionResources.insert(reinterpret_cast<std::uintptr_t>(resource));
        check(resource->SetPrivateData(kAttachmentIdentity, sizeof(identity), &identity), "Tag LOD attachment");
        return &resources.insert_or_assign(resource, Resource{desc, identity, AttachmentName::Other, nullptr,
            std::nullopt, ++metadataUse}).first->second;
    }

    void assignView(std::unordered_map<SIZE_T, View>& views, SIZE_T key, View view) {
        if (views.size() >= kMaxDescriptors && !views.contains(key)) {
            const auto activeIds = recordedAttachments();
            if (!makeMetadataRoom(views,kMaxDescriptors,[&](const View& old) {
                const auto it = resources.find(old.resource);
                return it == resources.end() || it->second.identity != old.identity ||
                    (!critical(it->second) && !activeIds.contains(old.identity));
            }, [](auto) {})) return;
        }
        view.lastUse = ++metadataUse;
        attachmentDescriptors.insert(key);
        views.insert_or_assign(key,view);
    }

    template<class Desc>
    void resourceCreated(const Desc* requestedDesc, REFIID iid, void** out) {
        if (!requestedDesc || !out || !*out) return;
        ComPtr<ID3D12Resource> queried;
        auto* resource = iid == __uuidof(ID3D12Resource) ? static_cast<ID3D12Resource*>(*out) : nullptr;
        if (!resource) {
            if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&queried)))) return;
            resource = queried.Get();
        }
        if (!isAttachmentDesc(*requestedDesc)) {
            // An aliasing allocation can reuse this COM address even when the
            // new object is a buffer or a texture that is never bound as a target.
            resources.erase(resource);
            return;
        }
        remember(resource, resource->GetDesc());
        hook<&ID3D12Object::SetName, &Impl::setName, Timing::After>("SetName", resource, 6);
    }

    void committed(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC* desc,
                   D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID iid, void** out) {
        resourceCreated(desc, iid, out);
    }

    void placed(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC* desc,
                D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID iid, void** out) {
        resourceCreated(desc, iid, out);
    }

#if defined(__ID3D12Device8_INTERFACE_DEFINED__)
    void committed2(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1* desc,
                    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*,
                    REFIID iid, void** out) { resourceCreated(desc, iid, out); }

    void placed1(ID3D12Device8*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES,
                 const D3D12_CLEAR_VALUE*, REFIID iid, void** out) { resourceCreated(desc, iid, out); }
#endif
#if defined(__ID3D12Device10_INTERFACE_DEFINED__)
    void committed3(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1* desc,
                    D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32,
                    const DXGI_FORMAT*, REFIID iid, void** out) { resourceCreated(desc, iid, out); }

    void placed2(ID3D12Device10*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT,
                 const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*, REFIID iid, void** out) {
        resourceCreated(desc, iid, out);
    }
#endif

    static void observeName(ID3D12Object* object, LPCWSTR name) noexcept {
        if (!probe::isArkeAttachmentLabel(name)) {
            std::shared_lock lock(gate);
            if (!observer) return;
            const auto found = observer->resources.find(reinterpret_cast<ID3D12Resource*>(object));
            if (found == observer->resources.end() || found->second.name == AttachmentName::Other) return;
        }
        observe([&](Impl& state) { state.setName(object, name); });
    }

    void setName(ID3D12Object* object, LPCWSTR name) {
        const std::wstring_view label(name ? name : L"");
        auto kind = label == L"depthtex0" ? AttachmentName::Depthtex0 :
            label == L"arke final" ? AttachmentName::ArkeFinal :
            label == L"colortex15 main" ? AttachmentName::Colortex15Main :
            label == L"colortex16 main" ? AttachmentName::Colortex16Main :
            label == L"colortex17 main" ? AttachmentName::Colortex17Main :
            label == L"colortex18 main" ? AttachmentName::Colortex18Main :
            label == L"colortex19 main" ? AttachmentName::Colortex19Main :
            label == L"colortex20 main" ? AttachmentName::Colortex20Main :
            (label == L"colortex21 main" || label == L"colortex21 alt") ? AttachmentName::VoxyTiming : AttachmentName::Other;
        if (kind == AttachmentName::Other) {
            const auto found = resources.find(reinterpret_cast<ID3D12Resource*>(object));
            if (found == resources.end() || found->second.name == AttachmentName::Other) return;
        }
        ComPtr<ID3D12Resource> resource;
        if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource))) && isAttachment(resource->GetDesc())) {
            if (auto* record = remember(resource.Get(), resource->GetDesc())) record->name = kind;
        }
    }

    void storeView(std::unordered_map<SIZE_T, View>& views, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                   ID3D12Resource* resource, bool supported, DXGI_FORMAT format, bool readOnly = false) {
        if (!supported || !resource || !isAttachment(resource->GetDesc())) {
            views.erase(handle.ptr);
            return;
        }
        if (const auto* record = remember(resource, resource->GetDesc()))
            assignView(views,handle.ptr, View{resource, record->identity,
                format == DXGI_FORMAT_UNKNOWN ? record->desc.Format : format, readOnly});
        else views.erase(handle.ptr);
    }

    void createRtv(ID3D12Device*, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                   D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        const bool supported = !desc || desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS ||
            (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && !desc->Texture2D.MipSlice &&
             !desc->Texture2D.PlaneSlice);
        storeView(rtvs, handle, resource, supported, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
    }

    void createDsv(ID3D12Device*, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                   D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        const bool supported = !desc || desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS ||
            (desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D && !desc->Texture2D.MipSlice);
        storeView(dsvs, handle, resource, supported, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
                  desc && (desc->Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH));
    }

    void copyDescriptors(ID3D12Device* device, UINT dstCount, const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dstSizes,
                         UINT srcCount, const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* srcSizes,
                         D3D12_DESCRIPTOR_HEAP_TYPE type) {
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
        auto& views = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? rtvs : dsvs;
        const auto known = descriptorSteps.find(device);
        const auto step = known == descriptorSteps.end() ? device->GetDescriptorHandleIncrementSize(type) : known->second[type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV];
        UINT r{}, offset{};
        for (UINT d = 0; d < dstCount; ++d) {
            const auto n = dstSizes ? dstSizes[d] : 1U;
            for (UINT i = 0; i < n; ++i) {
                while (r < srcCount && offset >= (srcSizes ? srcSizes[r] : 1U)) { ++r; offset = 0; }
                if (r == srcCount) return;
                const auto target = dst[d].ptr + static_cast<SIZE_T>(i) * step;
                const auto source = views.find(src[r].ptr + static_cast<SIZE_T>(offset++) * step);
                if (source == views.end()) {
                    views.erase(target);
                } else {
                    source->second.lastUse = ++metadataUse;
                    assignView(views,target,source->second);
                }
            }
        }
    }

    void copySimple(ID3D12Device* device, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                    D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        copyDescriptors(device, 1, &dst, &n, 1, &src, &n, type);
    }

    const void* listKey(const void* list) const {
        if (listAliases.empty()) return list;
        const auto found = listAliases.find(list);
        return found == listAliases.end() ? list : found->second;
    }

    // D3D12 serializes recording on each individual list. Shared access pins
    // its map entry and aliases while unrelated lists can record in parallel.
    inline static thread_local Recording* currentRecording{};
    inline static thread_local probe::RecentFour<const void*, Recording*> recentRecordings;

    static bool transitionMayMatter(UINT count, const D3D12_RESOURCE_BARRIER* barriers) noexcept {
        for (UINT i = 0; barriers && i < count; ++i)
            if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                transitionResources.maybe(reinterpret_cast<std::uintptr_t>(barriers[i].Transition.pResource)))
                return true;
        return false;
    }

    static bool descriptorMayMatter(UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                                    BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept {
        if (depth && attachmentDescriptors.maybe(depth->ptr)) return true;
        if (!handles || !count) return false;
        if (contiguous && count > 1) return true; // The descriptor stride is per device.
        for (UINT i = 0; i < std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT); ++i)
            if (attachmentDescriptors.maybe(handles[i].ptr)) return true;
        return false;
    }

    struct RegisterMissingRecording { bool operator()() const noexcept { return true; } };
    template<class Fn, class NeedEntry = RegisterMissingRecording>
    static void observeRecording(const void* list, Fn fn, NeedEntry needEntry = {}) noexcept {
        try {
            std::shared_lock lock(gate);
            if (!observer) return;
            auto* cached = recentRecordings.find(list, recordingGeneration);
            if (!cached) {
                const auto it = observer->recordings.find(observer->listKey(list));
                cached = &recentRecordings.put(list, it == observer->recordings.end() ? nullptr : &it->second,
                                              recordingGeneration);
            }
            if (*cached) {
                struct Scope {
                    Recording* previous;
                    ~Scope() { currentRecording = previous; }
                } scope{std::exchange(currentRecording, *cached)};
                fn(*observer);
                return;
            }
        } catch (...) { observe([](Impl& state){ state.fail("Command recording observation failed"); }); return; }
        if (needEntry()) observe(fn); // A list created before attachment may need exclusive registration.
    }

    Recording& recording(const void* list) {
        if (currentRecording) return *currentRecording;
        const auto key = listKey(list);
        auto found = recordings.find(key);
        if (found == recordings.end()) {
            constexpr std::size_t limit = 4096;
            if (recordings.size() >= limit) {
                std::array<const void*, limit / 8> victims;
                std::size_t count{};
                if (!makeMetadataRoom(recordings, limit, [](const Recording& rec) {
                    return rec.submitted || !rec.summary.complete;
                }, [&](const void* victim) { victims[count++] = victim; })) {
                    untrackedList = {};
                    return untrackedList;
                }
                const auto evicted = std::span{victims}.first(count);
                const auto order = std::less<const void*>{};
                std::ranges::sort(evicted, order);
                std::erase_if(listAliases, [&](const auto& alias) {
                    return std::ranges::binary_search(evicted, alias.second, order);
                });
                drawCacheGen.fetch_add(1, std::memory_order_relaxed);
                ++recordingGeneration;
            }
            found = recordings.try_emplace(key).first;
            ++recordingGeneration;
        }
        found->second.lastUse = ++metadataUse;
        return found->second;
    }

    void repairListAliases(ID3D12GraphicsCommandList* list) {
        ComPtr<ID3D12GraphicsCommandList> canonical;
        if (FAILED(list->QueryInterface(IID_PPV_ARGS(&canonical)))) return;
        const auto rememberAlias = [&](const void* alias) {
            if (alias && alias != canonical.Get()) listAliases.insert_or_assign(alias, canonical.Get());
        };
        listAliases.erase(canonical.Get());
        rememberAlias(list);
        ComPtr<ID3D12CommandList> base;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        canonical.As(&base);
        canonical.As(&list4);
        rememberAlias(base.Get());
        rememberAlias(list4.Get());
#if defined(__ID3D12GraphicsCommandList7_INTERFACE_DEFINED__)
        ComPtr<ID3D12GraphicsCommandList7> list7;
        canonical.As(&list7);
        rememberAlias(list7.Get());
#endif
        ++recordingGeneration;
    }

    void reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator*, ID3D12PipelineState*) {
        // Aliases cleared by resize are reconstructed once on the first Reset,
        // when observeRecording has already taken the exclusive fallback.
        if (!currentRecording && !recordings.contains(listKey(list))) repairListAliases(list);
        auto& record = recording(list);
        if (&record == &untrackedList) return;
        record.invalidateDrawBatch();
        record.releaseAttachments();
        record.summary.complete = true;
        record.closed = record.submitted = false;
        if (arkeDriving.load(std::memory_order_relaxed)) record.summary.complete = false;
    }

    void close(ID3D12GraphicsCommandList* list) { recording(list).closed = true; }

    Attachment attachment(std::unordered_map<SIZE_T, View>& views, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        if (!attachmentDescriptors.maybe(handle.ptr)) return {};
        const auto view = views.find(handle.ptr);
        if (view == views.end()) return {};
        const auto found = resources.find(view->second.resource);
        if (found == resources.end() || found->second.identity != view->second.identity) return {};

        // Recording readers share the registry. A creation/submit tick suffices
        // for eviction recency; concurrently bound descriptors need no global increment.
        for (auto* stamp : {&view->second.lastUse, &found->second.lastUse}) {
            std::atomic_ref recent(*stamp);
            if (recent.load(std::memory_order_relaxed) != metadataUse)
                recent.store(metadataUse, std::memory_order_relaxed);
        }
        const auto& [desc, id, name, swap, index, lastUse] = found->second;
        return {view->second.resource, id, desc.Format, view->second.format, static_cast<UINT>(desc.Width),
            desc.Height, desc.SampleDesc.Count, desc.SampleDesc.Quality,
            !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE), view->second.readOnly, name, swap, index};
    }

    static void append(Recording& record, const PassSummary& pass) {
        if (record.summary.passes.size() == kMaxPasses) {
            record.summary.complete = false;
            return;
        }
        record.summary.passes.push_back(pass);
    }

    static void clearPassBindings(PassSummary& pass, UINT newColorCount) noexcept {
        for (UINT i = newColorCount; i < pass.colorCount; ++i) pass.colors[i] = {};
        pass.colorCount = newColorCount;
        pass.depth = {};
        pass.hasDepthBinding = false;
        pass.draws = 0;
        pass.clearDepth.reset();
        pass.camera.reset();
    }

    void bind(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
              BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
        auto& record = recording(list);
        record.invalidateDrawBatch();
        record.batchOpen = false;
        auto& pass = record.bindings;
        const UINT newCount = std::min<UINT>(count, static_cast<UINT>(pass.colors.size()));
        clearPassBindings(pass, newCount);
        auto& step = record.rtvStep;
        if (contiguous && count > 1 && !step) {
            ComPtr<ID3D12Device> device;
            if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device)))) {
                step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            }
        }
        for (UINT i = 0; i < pass.colorCount && handles; ++i) {
            if (contiguous && i > 0 && !step) break;
            pass.colors[i] = attachment(rtvs, contiguous ? D3D12_CPU_DESCRIPTOR_HANDLE{handles->ptr + i * step} : handles[i]);
        }
        pass.hasDepthBinding = depth != nullptr;
        if (depth) pass.depth = attachment(dsvs, *depth);
    }

    void clearDepth(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_CLEAR_FLAGS flags,
                    float depth, UINT8, UINT rects, const D3D12_RECT*) {
        if (!(flags & D3D12_CLEAR_FLAG_DEPTH) || rects != 0) return;
        const auto target = attachment(dsvs, handle);
        if (!target.resource) return;
        auto& record = recording(list);
        record.invalidateDrawBatch();
        PassSummary event;
        event.depth = target;
        event.hasDepthBinding = true;
        event.clearDepth = depth;
        append(record, event);
        record.batchOpen = false;
    }

    void cacheDrawBatch(ID3D12GraphicsCommandList* list, Recording& record) {
        if (&record == &untrackedList) return;
        if (!record.batchEpoch) record.batchEpoch = std::make_shared<DrawBatchEpoch>();
        tlsDraw = {list, record.batchEpoch, drawCacheGen.load(std::memory_order_relaxed),
                   record.batchEpoch->value.load(std::memory_order_relaxed)};
    }

    void draw(ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT, UINT) {
        if (!count || !instances) return;
        auto& record = recording(list);
        if (!record.summary.complete) {
            cacheDrawBatch(list, record);
            return;
        }
        if (!record.bindings.colorCount && !record.bindings.hasDepthBinding) return;
        if (!record.batchOpen) {
            // 每个地形批次保留自己的相机，其他深度目标不会覆盖它。
            if (record.bindings.depth.identity && !record.bindings.depth.depthReadOnly) {
                std::shared_lock cameraLock(cameraMutex);
                record.bindings.camera = camera;
            }
            append(record, record.bindings);
            if (!record.summary.complete) {
                cacheDrawBatch(list, record);
                return;
            }
            record.batchOpen = true;
        }
        auto& draws = record.summary.passes.back().draws;
        if (draws != UINT_MAX) ++draws;
        if (draws >= 4U) cacheDrawBatch(list, record);
    }

    void drawIndexed(ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT, INT, UINT) {
        draw(list, count, instances, 0, 0);
    }

    struct MarkerCopy {
        std::shared_ptr<ShaderpackInput> input;
        ComPtr<ID3D12Resource> target;
        bool invalidateHeader{};
    };

    struct ShaderpackAllocSpec {
        ComPtr<ID3D12Resource> targetResource;
        std::uint64_t identity{};
        ShaderpackPayload payload{ShaderpackPayload::None};
        D3D12_RESOURCE_DESC desc{};
    };

    static std::shared_ptr<ShaderpackInput> createShaderpackInput(ID3D12GraphicsCommandList* list,
                                                                  const ShaderpackAllocSpec& spec) {
        InternalScope scope;
        ComPtr<ID3D12Device> device;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return {};
        auto input = std::make_shared<ShaderpackInput>();
        input->payload = spec.payload;
        const auto& storage = spec.payload == ShaderpackPayload::MaterialIds ? kMaterialIdStorage : kShaderpackStorage;
        auto single = spec.desc;
        single.MipLevels = 1;
        single.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = single.Format;
        {
            // Serialize the initial private-data binding so two recorders cannot
            // publish different copy sources for the same host texture.
            static std::mutex storageMutex;
            std::lock_guard storageLock(storageMutex);
            UINT size = sizeof(ID3D12Resource*);
            if (FAILED(spec.targetResource->GetPrivateData(storage, &size, input->texture.GetAddressOf()))) {
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &single,
                        D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&input->texture)))) return {};
                // Retain the copy source for the same GPU lifetime as Arke's destination.
                if (FAILED(spec.targetResource->SetPrivateDataInterface(storage, input->texture.Get()))) return {};
            }
        }
        input->rtv = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
        device->CreateRenderTargetView(input->texture.Get(), nullptr, input->rtv->GetCPUDescriptorHandleForHeapStart());
        input->identity = spec.identity;
        return input;
    }

    static MarkerCopy observeClearColor(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                        const FLOAT* color, UINT rectCount, const D3D12_RECT*) noexcept {
        if (rectCount || !color || color[0] != 0.125F) return {};
        if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
        ShaderpackAllocSpec allocSpec{};
        bool needExclusive = false;
        try {
            // Fast path: steady-state shared_lock (zero exclusive lock contention when cached input matches).
            std::shared_lock lock(gate);
            auto* state = observer;
            if (!state) return {};
            const auto target = state->attachment(state->rtvs, handle);
            const auto payload = shaderpackClearPayload(target.name, color);
            if (payload == ShaderpackPayload::None || target.format != DXGI_FORMAT_R32G32B32A32_FLOAT ||
                target.viewFormat != target.format || target.samples != 1 || !target.shaderReadable) return {};
            if (!state->mainSwap) return {};
            const auto swapIt = state->swaps.find(state->mainSwap);
            if (swapIt == state->swaps.end() ||
                target.width != swapIt->second.width || target.height != swapIt->second.height) return {};
            const auto recIt = state->recordings.find(state->listKey(list));
            const bool trans = payload == ShaderpackPayload::VoxyTranslucent;
            const auto& cached = trans ? state->currentTranslucent : state->currentInput;
            if (recIt != state->recordings.end()) {
                auto& rec = recIt->second;
                auto& recordedTarget = trans ? rec.summary.shaderpackTranslucent : rec.summary.shaderpackInput;
                if (!rec.summary.complete || recordedTarget) return {};
                if (cached && cached->identity == target.identity && cached->payload == payload) {
                    {
                        std::shared_lock cameraLock(state->cameraMutex);
                        rec.shaderpackCamera = state->camera;
                    }
                    (trans ? rec.translucent : rec.shaderpack) = cached;
                    recordedTarget = target;
                    if (!cached->initialized.load()) return {};
                    (trans ? rec.consumesTranslucent : rec.consumesInput) = true;
                    return {cached, target.resource, trans || payload == ShaderpackPayload::VoxyOpaque};
                }
            }
            // Slow path: allocate GPU staging target outside gate, then commit under exclusive gate.
            InternalScope scope;
            const auto desc = target.resource->GetDesc();
            if (desc.DepthOrArraySize != 1) return {};
            allocSpec = {target.resource, target.identity, payload, desc};
            needExclusive = true;
        } catch (...) {
            observe([](Impl& state) { state.fail("ClearRenderTargetView observation failed"); });
            return {};
        }
        if (!needExclusive) return {};

        std::shared_ptr<ShaderpackInput> freshInput;
        try {
            freshInput = createShaderpackInput(list, allocSpec);
        } catch (...) {
            observe([](Impl& state) { state.fail("Shaderpack target allocation failed"); });
            return {};
        }
        if (!freshInput) return {};

        MarkerCopy copy{};
        observe([&](Impl& state) {
            copy = state.commitClearColor(list, handle, color, std::move(freshInput));
        });
        return copy;
    }

    MarkerCopy commitClearColor(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                const FLOAT* color, std::shared_ptr<ShaderpackInput> freshInput) {
        const auto target = attachment(rtvs, handle);
        const auto payload = shaderpackClearPayload(target.name, color);
        if (payload == ShaderpackPayload::None || target.format != DXGI_FORMAT_R32G32B32A32_FLOAT ||
            target.viewFormat != target.format || target.samples != 1 || !target.shaderReadable) return {};
        auto& rec = recording(list);
        const bool trans = payload == ShaderpackPayload::VoxyTranslucent;
        auto& recordedTarget = trans ? rec.summary.shaderpackTranslucent : rec.summary.shaderpackInput;
        auto& cached = trans ? currentTranslucent : currentInput;
        if (!rec.summary.complete || recordedTarget || !mainSwap) return {};
        const auto& swap = swaps.at(mainSwap);
        if (target.width != swap.width || target.height != swap.height) return {};
        if (!cached || cached->identity != target.identity || cached->payload != payload) {
            if (!freshInput || freshInput->identity != target.identity || freshInput->payload != payload) return {};
            cached = std::move(freshInput);
        }
        {
            std::shared_lock cameraLock(cameraMutex);
            rec.shaderpackCamera = camera;
        }
        (trans ? rec.translucent : rec.shaderpack) = cached;
        recordedTarget = target;
        if (!cached->initialized.load()) return {};
        (trans ? rec.consumesTranslucent : rec.consumesInput) = true;
        return {cached, target.resource, trans || payload == ShaderpackPayload::VoxyOpaque};
    }

    // Opt-in marker specified by the shader pack. No host pipeline bindings are changed.
    MarkerCopy clearColor(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                    const FLOAT* color, UINT rectCount, const D3D12_RECT*) {
        return observeClearColor(list, handle, color, rectCount, nullptr);
    }

    static void recordMarkerCopy(ID3D12GraphicsCommandList* list, const MarkerCopy& copy) {
        if (!copy.input) return;
        InternalScope scope;
        auto* source = copy.input->texture.Get();
        std::array barriers{transition(source, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(copy.target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)};
        barriers[1].Transition.Subresource = 0;
        list->ResourceBarrier(2, barriers.data());
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = copy.target.Get();
        src.pResource = source;
        dst.Type = src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(2, barriers.data());
        if (copy.invalidateHeader) {
            constexpr float empty[4]{};
            // A skipped producer must invalidate the copied frame. Readers reject the whole
            // pair on header mismatch, so there is no need to clear two full-resolution images.
            constexpr D3D12_RECT headerPixel{0, 0, 1, 1};
            list->ClearRenderTargetView(copy.input->rtv->GetCPUDescriptorHandleForHeapStart(), empty, 1, &headerPixel);
        }
    }

    void barriers(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
        auto& record = recording(list);
        for (UINT i = 0; i < count; ++i) {
            const auto& barrier = barriers[i];
            if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
            const auto& transition = barrier.Transition;
            if (count > 1 && !transitionResources.maybe(reinterpret_cast<std::uintptr_t>(transition.pResource))) continue;
            const auto found = resources.find(transition.pResource);
            if (found == resources.end()) continue;
            if (found->second.name == AttachmentName::VoxyTiming) {
                const auto& desc = found->second.desc;
                if ((desc.Width == 1 || desc.Width == 2) && desc.Height == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1 &&
                    desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                    for (auto& slot : record.timing) {
                        if (slot.resource.Get() == transition.pResource) break;
                        if (!slot.resource) {
                            slot.resource = transition.pResource;
                            slot.before = transition.StateBefore;
                            slot.usable = barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            break;
                        }
                    }
                }
                continue;
            }
            if (!trackedState(found->second.desc.Format)) continue;
            const auto& desc = found->second.desc;
            auto& summary = record.summary;
            auto& state = summary.endStates[found->second.identity];
            const bool whole = transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                (transition.Subresource == 0 && desc.MipLevels == 1 && desc.DepthOrArraySize == 1 &&
                    (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || desc.Format == DXGI_FORMAT_R32_TYPELESS));
            if (whole && !(barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) &&
                desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                transition.StateBefore == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                (transition.StateAfter & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) {
                summary.resolvedHdrWidth = static_cast<UINT>(desc.Width);
                summary.resolvedHdrHeight = desc.Height;
            }
            if (whole && !(barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) {
                state = transition.StateAfter;
            } else {
                state.reset();
            }
        }
    }

#if defined(__ID3D12GraphicsCommandList7_INTERFACE_DEFINED__)
    void enhancedBarriers(ID3D12GraphicsCommandList7* list, UINT count, const D3D12_BARRIER_GROUP* groups) {
        // The splice planner models legacy states only. Do not guess the resulting
        // layout of any texture touched by an enhanced texture barrier.
        for (UINT i = 0; i < count; ++i) {
            if (groups[i].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[i].NumBarriers) {
                auto& record = recording(list);
                record.invalidateDrawBatch();
                record.summary.complete = false;
                return;
            }
        }
    }
#endif

    void beginPass(ID3D12GraphicsCommandList4* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* colors,
                   const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags) {
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> handles{};
        count = std::min<UINT>(count, static_cast<UINT>(handles.size()));
        for (UINT i = 0; i < count; ++i) handles[i] = colors[i].cpuDescriptor;
        bind(list, count, handles.data(), FALSE, depth ? &depth->cpuDescriptor : nullptr);
        auto& record = recording(list);
        record.summary.suspendsRenderPass |= (flags & D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS) != 0;
        record.summary.resumesRenderPass |= (flags & D3D12_RENDER_PASS_FLAG_RESUMING_PASS) != 0;
        if (depth && depth->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
            clearDepth(list, depth->cpuDescriptor, D3D12_CLEAR_FLAG_DEPTH,
                       depth->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth, 0, 0, nullptr);
        }
        // A discard/resolve ending cannot be treated as a retained full-size source.
        for (UINT i = 0; i < count; ++i) {
            const auto type = colors[i].EndingAccess.Type;
            if (type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE &&
                type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) record.bindings.colors[i] = {};
        }
        if (depth && depth->DepthEndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE &&
            depth->DepthEndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) record.bindings.depth = {};
    }

    void endPass(ID3D12GraphicsCommandList4* list) {
        auto& record = recording(list);
        record.invalidateDrawBatch();
        clearPassBindings(record.bindings, 0);
        record.batchOpen = false;
    }

    void refreshSwap(Swap& swap, IDXGISwapChain* chain) {
        InternalScope scope;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(chain->GetDesc(&desc))) {
            swap.width = desc.BufferDesc.Width;
            swap.height = desc.BufferDesc.Height;
        }
        HWND window = desc.OutputWindow;
        ComPtr<IDXGISwapChain1> chain1;
        DXGI_SWAP_CHAIN_DESC1 desc1{};
        if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain1)))) {
            if (SUCCEEDED(chain1->GetDesc1(&desc1))) {
                swap.width = desc1.Width;
                swap.height = desc1.Height;
            }
            HWND hwnd{};
            if (SUCCEEDED(chain1->GetHwnd(&hwnd))) window = hwnd;
        }
        DWORD pid{};
        if (window) GetWindowThreadProcessId(window, &pid);
        swap.window = window;
        swap.gameWindow = window && pid == GetCurrentProcessId() && GetAncestor(window, GA_ROOT) == window;
        ComPtr<IDXGISwapChain3> swap3;
        if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&swap3)))) {
            swap.backBuffer = swap3->GetCurrentBackBufferIndex();
        }
    }

    IDXGISwapChain* canonicalSwap(const void* ptr) const {
        const auto found = swapAliases.find(ptr);
        return found == swapAliases.end() ? nullptr : found->second;
    }

    void registerSwap(IUnknown* device, IDXGISwapChain* chain) {
        if (!chain || !device) return;
        InternalScope scope;
        ComPtr<ID3D12CommandQueue> queue;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) ||
            queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        ComPtr<IDXGISwapChain> base;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&base)))) return;
        std::erase_if(swapAliases, [&](const auto& item) { return item.second == base.Get(); });
        auto& swap = swaps.insert_or_assign(base.Get(), Swap{}).first->second;
        swap.queue = queue.Get();
        swap.lastPresent = now();
        refreshSwap(swap, base.Get());
        ComPtr<IDXGISwapChain1> swap1;
        ComPtr<IDXGISwapChain3> swap3;
        base.As(&swap1);
        base.As(&swap3);
        swap.chain3 = swap3.Get();
        swapAliases[chain] = base.Get();
        swapAliases[base.Get()] = base.Get();
        if (swap1) swapAliases[swap1.Get()] = base.Get();
        if (swap3) swapAliases[swap3.Get()] = base.Get();
        if (!mainSwap || (swap.gameWindow && (!swaps.at(mainSwap).gameWindow ||
            swap.window == swaps.at(mainSwap).window || !IsWindow(swaps.at(mainSwap).window)))) {
            mainSwap = base.Get();
            mainSwapQueue.store(swap.queue, std::memory_order_release);
        } else if (mainSwap == base.Get()) {
            mainSwapQueue.store(swap.queue, std::memory_order_release);
        }

        auto hookSwap = [&](IDXGISwapChain* iface) {
            hook<&IDXGISwapChain::Present, nullptr, Timing::Present>("Present", iface, 8);
            hook<&IDXGISwapChain::GetBuffer, &Impl::getBuffer, Timing::After>("GetBuffer", iface, 9);
            hook<&IDXGISwapChain::ResizeBuffers, nullptr, Timing::Resize>("ResizeBuffers", iface, 13);
        };
        hookSwap(base.Get());
        if (chain != base.Get()) hookSwap(chain);
        if (swap1 && swap1.Get() != base.Get() && swap1.Get() != chain) hookSwap(swap1.Get());
        if (swap3 && swap3.Get() != base.Get() && swap3.Get() != chain && swap3.Get() != swap1.Get()) hookSwap(swap3.Get());
        hook<&IDXGISwapChain3::SetColorSpace1, &Impl::setColorSpace, Timing::After>("SetColorSpace1", swap3.Get(), 38);
        hook<&IDXGISwapChain3::ResizeBuffers1, nullptr, Timing::Resize>("ResizeBuffers1", swap3.Get(), 39);
        hook<&IDXGISwapChain1::Present1, nullptr, Timing::Present>("Present1", swap1.Get(), 22);
        if (swap3.Get() != swap1.Get())
            hook<&IDXGISwapChain1::Present1, nullptr, Timing::Present>("Present1", swap3.Get(), 22);
        ComPtr<ID3D12Device> realDevice;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&realDevice)))) {
            swap.device = realDevice.Get();
            deviceHooks(realDevice.Get());
        }
        queueHooks(queue.Get());
    }

    void createSwap(IDXGIFactory*, IUnknown* device, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** out) {
        if (out) registerSwap(device, *out);
    }

    void setColorSpace(IDXGISwapChain3* chain, DXGI_COLOR_SPACE_TYPE space) {
        if (const auto key = canonicalSwap(chain)) swaps.at(key).colorSpace = space;
    }

    void presented(IDXGISwapChain* chain, UINT, UINT flags) {
        auto* key = canonicalSwap(chain);
        if (!key || (flags & DXGI_PRESENT_TEST)) return;
        auto& swap = swaps.at(key);
        const auto stamp = now();
        if (key != mainSwap && swap.gameWindow && (!mainSwap || !swaps.at(mainSwap).gameWindow ||
            (swaps.at(mainSwap).lastPresent + frequency < stamp && GetForegroundWindow() == swap.window))) {
            mainSwap = key;
            mainSwapQueue.store(swap.queue, std::memory_order_release);
        }
        swap.lastPresent = stamp;
        if (key != mainSwap) return;
        ++mainPresentCount;
        InternalScope scope;
        if (swap.chain3 == chain) swap.backBuffer = swap.chain3->GetCurrentBackBufferIndex();
        else if (swap.chain3) {
            ComPtr<IDXGISwapChain3> current;
            if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&current)))) swap.backBuffer = current->GetCurrentBackBufferIndex();
        }
    }
    template <class Fn, class Chain, class... Extra>
    static HRESULT present(Fn origin, Chain* chain, UINT interval, UINT flags, Extra... extra) {
        // Both DXGI entry points (and all aliased implementations) share this guard.
        if (presentDepth || resizeDepth) return origin(chain, interval, flags, extra...);
        DepthScope depth(presentDepth);
        if (flags & DXGI_PRESENT_TEST) return origin(chain, interval, flags, extra...);
        const auto result = origin(chain, interval, flags, extra...);
        if (SUCCEEDED(result)) observe([&](Impl& state) { state.presented(chain, interval, flags); });
        else observe([&](Impl& state) { state.presentFailed(chain, result); });
        return result;
    }
    void createSwapHwnd(IDXGIFactory2*, IUnknown* device, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1** out) {
        if (out) registerSwap(device, *out);
    }
    void createSwapCore(IDXGIFactory2*, IUnknown* device, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                        IDXGIOutput*, IDXGISwapChain1** out) {
        if (out) registerSwap(device, *out);
    }
    void createSwapComp(IDXGIFactory2*, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1*,
                        IDXGIOutput*, IDXGISwapChain1** out) {
        if (out) registerSwap(device, *out);
    }

    void getBuffer(IDXGISwapChain* chain, UINT index, REFIID, void** out) {
        auto* swapPtr = canonicalSwap(chain);
        if (!swapPtr || !out || !*out) return;
        InternalScope scope;
        ComPtr<ID3D12Resource> resource;
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
        auto* rec = remember(resource.Get(), resource->GetDesc());
        if (!rec) return;
        rec->swap = swapPtr;
        rec->index = index;
        auto& swap = swaps.at(swapPtr);
        if (swap.width == 0) swap.width = static_cast<UINT>(rec->desc.Width);
        if (swap.height == 0) swap.height = rec->desc.Height;
    }

    template <class Fn, class Chain, class... Args>
    static HRESULT resize(Fn origin, Chain* chain, Args... args) {
        if (resizeDepth != 0) return origin(chain, args...);
        DepthScope depth(resizeDepth);
        std::unique_lock submitLock(submissionGate);
        Impl* state;
        { std::lock_guard lock(gate); state = observer; }
        if (state && state->gpu) {
            InternalScope scope;
            state->gpu->drain();
            state->gpu->discardClearDepth();
        }
        {
            std::lock_guard lock(gate);
            if (auto* state = observer) {
                InternalScope scope;
                state->currentInput.reset();
                state->currentTranslucent.reset();
                state->clearCaptureReady.store(false, std::memory_order_release);
                state->diagGpu.clearDepthReady = state->diagGpu.clearDepthUnavailable = false;
                state->clearPendingArkeList();
                state->listAliases.clear();
                state->recordings.clear();
                ++recordingGeneration;
                drawCacheGen.fetch_add(1, std::memory_order_relaxed);
                if (auto* swapPtr = state->canonicalSwap(chain)) {
                    auto stale = [&](const auto& kv) {
                        auto it = state->resources.find(kv.second.resource);
                        return it == state->resources.end() || it->second.swap == swapPtr;
                    };
                    std::erase_if(state->rtvs,stale);
                    std::erase_if(state->dsvs,stale);
                    std::erase_if(state->resources, [&](const auto& kv) { return kv.second.swap == swapPtr; });
                    ++state->resourceGeneration;
                }
            }
        }
        const auto hr = origin(chain, args...);
        if (SUCCEEDED(hr)) {
            std::lock_guard lock(gate);
            if (auto* state = observer) {
                if (auto* swapPtr = state->canonicalSwap(chain)) {
                    if (const auto it = state->swaps.find(swapPtr); it != state->swaps.end()) {
                        state->refreshSwap(it->second, swapPtr);
                    }
                }
            }
        }
        return hr;
    }

    static render::Matrix4 makeLodProjReverseZ(const render::Matrix4& sceneProj, float lodNear, float lodFar) {
        return rd::live::makeLodProjReverseZ(sceneProj, lodNear, lodFar);
    }

    static render::Matrix4 invertMatrix(const render::Matrix4& matrix) {
        DirectX::XMFLOAT4X4 source;
        std::memcpy(&source, matrix.data(), sizeof(source));
        DirectX::XMFLOAT4X4 inverse;
        DirectX::XMStoreFloat4x4(&inverse, DirectX::XMMatrixInverse(nullptr, DirectX::XMLoadFloat4x4(&source)));
        render::Matrix4 result{};
        std::memcpy(result.data(), &inverse, sizeof(inverse));
        return result;
    }

    static render::Matrix4 reverseDepth(const render::Matrix4& projection) {
        render::Matrix4 result = projection;
        for (std::size_t row = 0; row < 4; ++row) result[4 * row + 2] = projection[4 * row + 3] - projection[4 * row + 2];
        return result;
    }

    static bool arkeConsumes() noexcept {
        const auto status = arkeStatus.load(std::memory_order_acquire);
        return status && (status() & ARKE_LOD_STATUS_CONSUMED) != 0;
    }

    static float arkeRadius(void*) noexcept {
        try {
            std::unique_lock lock(gate);
            auto* state = observer;
            if (!state || !state->active || state->failed) return 0.0F;
            state->syncEpoch();
            CameraState cam;
            { std::lock_guard cameraLock(state->cameraMutex); cam = *state->camera; }
            if (!cam.inLevel || cam.worldEpoch != state->worldEpoch || !cam.drawLod || !state->drawPermitted ||
                !state->v2Queue.shouldUseV2(cam.worldEpoch) || !state->v2Queue.hasPendingOrResident(cam.worldEpoch)) return 0.0F;
            return cam.liveRadiusBlocks > 0.0F && std::isfinite(cam.liveRadiusBlocks) ? cam.liveRadiusBlocks : state->settings.lodFar;
        } catch (...) {
            return 0.0F;
        }
    }

    static void handleArkeRecordFailure(ID3D12GraphicsCommandList* list, HRESULT result, const char* message) noexcept {
        try {
            std::lock_guard submission(submissionGate);
            auto* state = observer;
            if (!state) return;
            InternalScope scope;
            ComPtr<ID3D12Device> device;
            list->GetDevice(IID_PPV_ARGS(&device));
            if (state->recoverDeviceLoss(device.Get(), result, "Arke LOD record")) return;
            std::lock_guard lock(gate);
            state->fail(message);
        } catch (...) {
            std::lock_guard lock(gate);
            if (auto* state = observer) state->fail("Arke distant terrain recording recovery failed");
        }
    }

    static void arkeRecord(void*, ID3D12GraphicsCommandList* list, const ArkeLodFrame* frame) noexcept {
        probe::HookActivity activity;
        if (!list || !frame) return;
        try {
            recordArke(list, *frame);
        } catch (const std::exception& e) {
            handleArkeRecordFailure(list, d3dResult(e), e.what());
        } catch (...) {
            handleArkeRecordFailure(list, S_OK, "Arke distant terrain recording failed");
        }
    }

    static void recordArke(ID3D12GraphicsCommandList* list, const ArkeLodFrame& frame) {
        // 12-20 06:17 的临时 Arke 使用旧尾部 sceneDepth/sceneDepthView/sceneWidth/sceneHeight，
        // 旧结构为 440 字节，当前 occlusion/occlusionView 结构为 432 字节。
        // 旧尾部字段与当前 occlusion/occlusionView 的偏移相同；为捕获设备丢失原因，
        // 这里继续走 provider 绘制，而不是把旧包直接短路掉。
        constexpr std::uint32_t legacyFrameSize = 440;
        const bool currentFrame = frame.size == sizeof(ArkeLodFrame);
        const bool legacyFrame = frame.size == legacyFrameSize;
        if (!currentFrame) {
            static std::atomic_bool sizeWarned{};
            if (!sizeWarned.exchange(true, std::memory_order_relaxed)) {
                std::lock_guard lock(gate);
                if (auto* state = observer; state && state->onError) {
                    if (legacyFrame) {
                        state->onError(std::format(
                            "Arke LOD frame ABI: received {} bytes, expected {} bytes; treating it as the legacy sceneDepth layout and continuing",
                            frame.size, sizeof(ArkeLodFrame)));
                    } else {
                        state->onError(std::format(
                            "Arke LOD frame ABI mismatch: received {} bytes, expected {} bytes; unknown layout, skipping provider record",
                            frame.size, sizeof(ArkeLodFrame)));
                    }
                }
            }
            if (!legacyFrame) return;
        }
        const auto hostState = arke_state::snapshot(list);
        if (!hostState || hostState->renderPassOpen) {
            static std::atomic_bool unknownStateWarned{}, renderPassWarned{};
            auto& warned = hostState ? renderPassWarned : unknownStateWarned;
            if (!warned.exchange(true, std::memory_order_relaxed)) {
                std::lock_guard lock(gate);
                if (auto* state = observer; state && state->onError) {
                    state->onError(hostState ? "Arke provider skipped terrain inside an active render pass"
                                             : "Arke provider skipped terrain because host command list state is unknown");
                }
            }
            return;
        }
        std::unique_lock submitLock(submissionGate);
        CameraState cam{};
        BridgeSettings cfg{};
        std::uint64_t resGen{}, present{}, curV2Gen{};
        ID3D12CommandQueue* queue{};
        {
            std::unique_lock lock(gate);
            auto* state = observer;
            if (!state || !state->active || state->failed || !state->mainSwap) return;
            state->syncEpoch();
            const auto swapIt = state->swaps.find(state->mainSwap);
            if (swapIt == state->swaps.end() || !swapIt->second.queue) return;
            queue = swapIt->second.queue;
            { std::lock_guard cameraLock(state->cameraMutex); cam = *state->camera; }
            if (!cam.inLevel || cam.worldEpoch != state->worldEpoch || !cam.drawLod || !state->drawPermitted ||
                !state->v2Queue.shouldUseV2(cam.worldEpoch) || !state->v2Queue.hasPendingOrResident(cam.worldEpoch)) return;
            cfg = state->settings;
            resGen = state->resourceGeneration;
            present = state->mainPresentCount;
            curV2Gen = state->v2Queue.generation();
        }
        InternalScope scope;
        auto* state = observer;
        if (state->arkePendingList) return; // The preceding list still belongs to the host recorder.
        if (!state->gpu || state->gpu->queue.Get() != queue) {
            if (state->gpu && !state->gpu->drain(false)) return;
            auto replacement = std::make_shared<GpuContext>();
            replacement->initialize(queue);
            if (state->gpu) state->reuploadEpoch.store(cam.worldEpoch);
            state->gpu = std::move(replacement);
            state->clearPendingArkeList();
        }
        auto& ctx = *state->gpu;
        if (!ctx.arkeSubmitting && ctx.lastSignalled < ctx.lastExecuted) {
            check(queue->Signal(ctx.fence.Get(), ctx.lastExecuted), "Signal Arke LOD fence");
            ctx.lastSignalled = ctx.lastExecuted;
        }
        const auto completed = ctx.fence->GetCompletedValue();
        if (completed == UINT64_MAX) check(DXGI_ERROR_DEVICE_REMOVED, "Record Arke distant terrain");
        if (ctx.v2Renderer && ctx.v2Generation != curV2Gen && completed >= ctx.lastExecuted) {
            ctx.v2Renderer->clearNodes(completed);
            if (ctx.v2Renderer->releaseWorldResources(completed)) ctx.v2Generation = curV2Gen;
        }
        auto& slot = ctx.frames[ctx.nextFrame % kFrameSlots];
        if (slot.fence > completed) return;
        ctx.retireSpliceTextures(completed);
        const auto nextFenceValue = ++ctx.lastReserved;
        auto& v2 = ctx.ensureV2Renderer(RenderMode::ArkeShaderpack);
        auto v2Opts = state->v2Queue.consumeToRenderer(list, v2, cam.worldEpoch, completed, nextFenceValue,
            ctx.v2Generation, ctx.v2StyleRevision, ctx.v2AtlasRevision, queue, present);
        const float liveRadius = (cam.liveRadiusBlocks > 0.0F && std::isfinite(cam.liveRadiusBlocks)) ? cam.liveRadiusBlocks : 0.0F;
        if (liveRadius > 0.0F) v2Opts.maxRadiusBlocks = liveRadius;
        const bool hasOcclusion = arkeFrameHasOcclusion(frame);
        v2Opts.useHostDepthForHiZ = hasOcclusion;
        render::FrameViewContext view{};
        std::copy_n(frame.view, view.view.size(), view.view.begin());
        std::copy_n(frame.projection, view.proj.size(), view.proj.begin());
        view.invProj = invertMatrix(view.proj);
        view.lodProjReverseZ = reverseDepth(view.proj);
        view.cameraPosDouble = {frame.camera[0], frame.camera[1], frame.camera[2]};
        view.viewport = {0.0F, 0.0F, static_cast<float>(frame.width), static_cast<float>(frame.height), 0.0F, 1.0F};
        view.fogColor = cam.fogColor;
        view.skyHorizonColor = cam.skyHorizonColor;
        setTerrainFog(view, cfg, cam.renderDistance, liveRadius);
        const bool mirrored = (view.proj[0] < 0.0F) != (view.proj[5] < 0.0F);
        view.rightHanded = (view.proj[11] < 0.0F) != mirrored;
        view.activeRenderMode = RenderMode::ArkeShaderpack;
        view.hostPresent = present;
        view.depthCameraQpc = cam.qpc;
        view.latestCameraQpc = cam.qpc;
        view.sunDirection = cam.sunDirection;
        view.skyLightScale = cam.skyLightScale;
        view.ambientLight = cam.ambientLight;
        view.displayBrightness = cam.displayBrightness;
        view.animationTick = cam.animationTick;
        view.rain = cam.rain;
        render::HostFrameAttachments att{};
        render::ArkeTargets targets{};
        targets.opaque = {D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.opaqueSurface.view)},
                          D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.opaqueDepth.view)}};
        targets.translucent = {D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.translucentSurface.view)},
                               D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.translucentDepth.view)}};
        if (frame.jitter && frame.jitterView) targets.jitter = D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.jitterView)};
        if (hasOcclusion) {
            targets.occlusion = D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(frame.occlusionView)};
            att.sceneDepthSrv = targets.occlusion;
            att.sceneDepthComputeReadable = true;
        }
        att.arke = targets;
        att.resourceGeneration = resGen;
        att.submissionFence = nextFenceValue;
        // Arke calls this provider in the middle of its own command list. The
        // V2 pass switches heaps, root signature, PSO, targets and depth, so
        // restore the host's shadowed state after the pass (or on failure).
        static std::atomic_bool stateLogged{};
        if (!stateLogged.exchange(true, std::memory_order_relaxed) && state->onError) {
            state->onError(std::format(
                "Arke provider host state: heaps={} rootsig={} pso={} targets={} viewports={} scissors={} renderPass={} frameSize={} frame={}x{} views=[{:x},{:x},{:x},{:x}]",
                hostState->descriptorHeapCount, hostState->graphics.signature != nullptr,
                hostState->pipeline != nullptr, hostState->renderTargetsSet ? hostState->renderTargetCount : ~0U,
                hostState->viewportCount, hostState->scissorCount, hostState->renderPassOpen, frame.size,
                frame.width, frame.height, frame.opaqueSurface.view, frame.opaqueDepth.view, frame.translucentSurface.view,
                frame.translucentDepth.view));
        }
        try {
            v2.recordPass(list, view, att, v2Opts, queue);
        } catch (...) {
            arke_state::restore(list, *hostState);
            throw;
        }
        arke_state::restore(list, *hostState);
        slot.fence = nextFenceValue;
        ++ctx.nextFrame;
        state->arkePendingList = static_cast<ID3D12CommandList*>(list);
        state->arkePendingFence = nextFenceValue;
        arkePendingSubmission.store(true, std::memory_order_release);
        std::lock_guard lock(gate);
        state->matchedPath.store({cam.worldEpoch, RenderMode::ArkeShaderpack});
        state->lastMode = RenderMode::ArkeShaderpack;
        state->lastSplice = now();
        state->continuousSurface = true;
        state->vanillaMode = false;
        state->lastTerrainWork = TerrainWork::Draw;
        ++state->spliceCount;
    }

    Recording* markSubmitted(ID3D12CommandList* list, std::uint64_t cookie = 0) noexcept {
        const auto it = recordings.find(listKey(list));
        if (it == recordings.end()) return nullptr;
        auto& record = it->second;
        record.submitted = true;
        record.submissionCookie = cookie;
        record.lastUse = ++metadataUse;
        record.invalidateDrawBatch();
        return &record;
    }

    static void releaseSubmitted(UINT count, ID3D12CommandList* const* lists, std::uint64_t cookie = 0) noexcept {
        std::unique_lock lock(gate);
        if (!observer) return;
        for (UINT i = 0; i < count; ++i) {
            const auto it = observer->recordings.find(observer->listKey(lists[i]));
            // A Reset after native submission belongs to the next recording.
            if (it == observer->recordings.end() || !it->second.submitted ||
                it->second.submissionCookie != cookie) continue;
            it->second.releaseAttachments();
            it->second.summary.complete = false;
        }
    }

    template <class Fn>
    static void executeUnplanned(Fn origin, ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        {
            std::unique_lock lock(gate);
            if (observer) for (UINT i = 0; i < count; ++i) observer->markSubmitted(lists[i]);
        }
        origin(queue, count, lists);
        releaseSubmitted(count, lists);
    }

    template <class Fn>
    static void executeArke(Fn origin, ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        std::lock_guard forward(arkeForwardGate);
        std::unique_lock submitLock(submissionGate);
        auto* state = observer;
        std::shared_ptr<GpuContext> pendingGpu;
        std::uint64_t pendingFence{};
        std::uint64_t cookie{};
        if (state) {
            std::unique_lock lock(gate);
            cookie = ++arkeSubmissionCookie;
            const bool ours = state->arkePendingList && state->gpu && state->gpu->queue.Get() == queue;
            const auto pending = ours ? state->listKey(state->arkePendingList) : nullptr;
            for (UINT i = 0; i < count; ++i) {
                if (!lists[i]) continue;
                const auto key = state->listKey(lists[i]);
                state->markSubmitted(lists[i], cookie);
                if (ours && key == pending && !pendingGpu) {
                    pendingGpu = state->gpu;
                    pendingFence = state->arkePendingFence;
                    state->clearPendingArkeList();
                    pendingGpu->arkeSubmitting = true;
                }
            }
        }
        submitLock.unlock();
        origin(queue, count, lists);
        submitLock.lock();
        if (observer == state) releaseSubmitted(count, lists, cookie);
        if (pendingGpu) {
            auto& ctx = *pendingGpu;
            InternalScope scope;
            ctx.arkeSubmitting = false;
            ctx.lastExecuted = std::max(ctx.lastExecuted, pendingFence);
            const auto hr = queue->Signal(ctx.fence.Get(), ctx.lastExecuted);
            if (SUCCEEDED(hr)) ctx.lastSignalled = ctx.lastExecuted;
            else if (observer == state && state && state->gpu == pendingGpu)
                state->recoverDeviceLoss(ctx.device.Get(), hr, "Arke LOD signal");
            if (observer == state && state && !state->active && state->gpu == pendingGpu)
                state->releaseInactiveGpu();
        }
    }

    template <class Fn>
    static void execute(Fn origin, ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        if (executeDepth != 0 || !queue || !lists || count == 0) {
            origin(queue, count, lists);
            return;
        }
        DepthScope depth(executeDepth);
        if (!tracking.load(std::memory_order_acquire)) {
            executeArke(origin, queue, count, lists);
            return;
        }
        if (const auto* swapQueue = mainSwapQueue.load(std::memory_order_acquire);
            swapQueue && queue != swapQueue) {
            if (arkePendingSubmission.load(std::memory_order_acquire)) executeArke(origin, queue, count, lists);
            else executeUnplanned(origin, queue, count, lists);
            return;
        }
        const bool consuming = arkeConsumes();
        arkeDriving.store(consuming, std::memory_order_release);
        if (!arkeStatus.load(std::memory_order_acquire)) arkeDriving.store(false, std::memory_order_release);
        if (consuming || arkePendingSubmission.load(std::memory_order_acquire)) {
            executeArke(origin, queue, count, lists);
            return;
        }
        std::unique_lock submitLock(submissionGate, std::try_to_lock);
        if (!submitLock) {
            executeUnplanned(origin, queue, count, lists);
            return;
        }
        if (auto* state = observer; state && state->gpu && state->gpu->queue.Get() == queue &&
            (state->gpu->arkeSubmitting || state->arkePendingList)) {
            submitLock.unlock();
            executeArke(origin, queue, count, lists);
            return;
        }
        const auto submit = [&](UINT submittedCount, ID3D12CommandList* const* submittedLists) {
            origin(queue, submittedCount, submittedLists);
            releaseSubmitted(count, lists);
        };

        std::optional<SplicePlan> plan;
        std::shared_ptr<ShaderpackInput> packInput, packTranslucent;
        ComPtr<ID3D12Resource> packTiming;
        D3D12_RESOURCE_STATES timingState{};
        std::optional<render::Matrix4> packReferenceView;
        bool uncertainPackView{};
        std::array<float,2> packFocalScale{1,1};
        bool consumePackInput{};
        CameraState cam{};
        std::int64_t depthCameraQpc{};
        BridgeSettings cfg{};
        std::uint64_t resGen{};
        std::uint64_t curTileGen{};
        std::uint64_t present{};
        UINT swapW{}, swapH{};
        bool needClearTiles{};
        bool useV2ThisFrame{};
        bool shouldSplice{};
        GpuFrame* recordedSlot{};
        std::uint64_t nextFenceValue{};
        std::uint32_t packExportSerial{};
        TerrainWork terrainWork = TerrainWork::None;

        try {
        {
            std::unique_lock lock(gate);
            auto* state = observer;
            if (state) {
                state->syncEpoch();
                if (state->gpu && state->gpu->queue.Get() == queue &&
                    state->gpu->fence->GetCompletedValue() >= state->gpu->lastExecuted) {
                    const bool staleV1 = state->gpu->tileGeneration != state->tileGeneration;
                    const auto curV2Gen = state->v2Queue.generation();
                    const bool staleV2 = state->gpu->v2Renderer && state->gpu->v2Generation != curV2Gen;
                    if (staleV1 || staleV2) {
                        auto& ctx = *state->gpu;
                        const auto generation = state->tileGeneration;
                        lock.unlock();
                        {
                            InternalScope scope;
                            const auto done = ctx.fence->GetCompletedValue();
                            if (staleV1 && (!ctx.renderer || ctx.renderer->releaseWorldResources(done)))
                                ctx.tileGeneration = generation;
                            if (staleV2 && ctx.v2Renderer) {
                                ctx.v2Renderer->clearNodes(done);
                                if (ctx.v2Renderer->releaseWorldResources(done))
                                    ctx.v2Generation = curV2Gen;
                            }
                        }
                        lock.lock();
                    }
                }
            }
            if (!state || !state->active || state->failed || !state->mainSwap) {
                if (state) for (UINT i = 0; i < count; ++i) state->markSubmitted(lists[i]);
                lock.unlock();
                submit(count, lists);
                return;
            }
            auto& summaries = state->submissionSummaries;
            summaries.clear();
            summaries.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const auto* record = state->markSubmitted(lists[i]);
                summaries.push_back(record ? &record->summary : nullptr);
            }
            const auto swapIt = state->swaps.find(state->mainSwap);
            if (swapIt == state->swaps.end() || swapIt->second.queue != queue) {
                lock.unlock();
                submit(count, lists);
                return;
            }
            present = state->mainPresentCount;
            const auto qpcNow = now();
            { std::shared_lock cameraLock(state->cameraMutex); cam = *state->camera; }
            const bool camFresh = cam.inLevel && cam.worldEpoch == state->worldEpoch &&
                state->frequency > 0 && (qpcNow - cam.qpc) < (state->frequency / 2);
            const bool hasV1Geometry = !state->pending.empty() || state->uploaded > 0;
            const bool hasV2Geometry = state->v2Queue.hasPendingOrResident(state->worldEpoch);
            const bool hasGeometry = hasV1Geometry || hasV2Geometry;
            const auto& projection = cam.proj;
            if (!camFresh || (!hasGeometry && qpcNow - state->lastEmptyModeCheck < state->frequency / 4) ||
                !std::isfinite(projection[0]) || std::abs(projection[0]) < 1e-6F ||
                !std::isfinite(projection[5]) || std::abs(projection[5]) < 1e-6F ||
                !std::ranges::all_of(cam.invProj,[](float v){ return std::isfinite(v); })) {
                lock.unlock();
                submit(count, lists);
                return;
            }

            swapW = swapIt->second.width;
            swapH = swapIt->second.height;
            const SubmissionSummary sub{summaries, state->mainSwap, swapIt->second.backBuffer};
            plan = planSplice(sub, swapW, swapH, state->settings.allowLegacyComposite, state->settings.allowArkeComposite, cam.rayTraced,&state->plannerScratch);
            if (plan) {
                auto recordedCamera = plan->depthCamera;
                if (plan->mode == RenderMode::ArkeShaderpack) {
                    const auto& record = state->recordings.at(state->listKey(lists[plan->insertBeforeIndex]));
                    packInput = record.shaderpack;
                    if (packInput->payload == ShaderpackPayload::VoxyOpaque) packTranslucent = record.translucent;
                    consumePackInput = record.consumesInput && (!packTranslucent || record.consumesTranslucent);
                    // 适配包必须使用自己的采样视图；不能借别的深度通道的相机。
                    recordedCamera = record.shaderpackCamera;
                    if (packTranslucent) {
                        // Only inspect the list immediately following our splice. Its first
                        // transition supplies the exact prior state without a queue-wide guess.
                        for (const auto& slot : record.timing) {
                            if (slot.usable) {
                                packTiming = slot.resource;
                                timingState = slot.before;
                                break;
                            }
                        }
                    }
                } else {
                    state->voxyCameras = {};
                    state->currentInput.reset();
                    state->currentTranslucent.reset();
                }
                // 使用选中深度批次的矩阵，不从提交时正在录制的下一帧重新取样。
                const auto finiteMatrices = [](const CameraState& c) {
                    const auto ok = [](float v) { return std::isfinite(v); };
                    return std::isfinite(c.proj[0]) && std::abs(c.proj[0]) >= 1e-6F &&
                           std::isfinite(c.proj[5]) && std::abs(c.proj[5]) >= 1e-6F &&
                           std::ranges::all_of(c.view, ok) && std::ranges::all_of(c.proj, ok) &&
                           std::ranges::all_of(c.invProj, ok);
                };
                const auto paired = [&](const std::shared_ptr<const CameraState>& sample) {
                    return sample && sample->inLevel && sample->worldEpoch == cam.worldEpoch &&
                           sample->qpc <= cam.qpc && cam.qpc - sample->qpc < state->frequency / 2 &&
                           finiteMatrices(*sample);
                };
                if (packTranslucent) {
                    auto& history = state->voxyCameras;
                    const bool currentValid = paired(recordedCamera) && recordedCamera->drawLod &&
                                              cam.drawLod && state->drawPermitted;
                    if (!currentValid || history.identity != packInput->identity || history.generation != state->resourceGeneration)
                        history = {};
                    if (currentValid) {
                        history.identity = packInput->identity;
                        history.generation = state->resourceGeneration;
                        packReferenceView = recordedCamera->view;
                        history.record(present,recordedCamera);
                        if (state->gpu && state->gpu->v2Renderer && packTiming)
                            history.observe(present,state->gpu->v2Renderer->shaderpackCameraFeedback(history.identity));
                        const auto* match = history.select(present,history.lag);
                        const bool validMatch = match && paired(match->clear);
                        if (validMatch) recordedCamera = match->clear;
                        uncertainPackView = !packTiming || !validMatch || match->present+history.lag != present ||
                                            !history.at(present,1) || present <= history.uncertainUntil;
                        packFocalScale = history.focalScale;
                    } else {
                        recordedCamera.reset();
                    }
                }
                const bool pairedCamera = paired(recordedCamera);
                if (plan->mode == RenderMode::ArkeShaderpack && !pairedCamera) {
                    consumePackInput = false;
                }
                if (!pairedCamera && plan->mode != RenderMode::ArkeShaderpack) {
                    lock.unlock();
                    submit(count, lists);
                    return;
                }
                if (pairedCamera) {
                    depthCameraQpc = recordedCamera->qpc;
                    cam.view = recordedCamera->view;
                    cam.proj = recordedCamera->proj;
                    cam.invProj = recordedCamera->invProj;
                    cam.cameraPosDouble = recordedCamera->cameraPosDouble;
                    cam.renderDistance = recordedCamera->renderDistance;
                    cam.distanceFogAtNativeEdge = recordedCamera->distanceFogAtNativeEdge;
                }
                plan->outputHdr10 = plan->colorTarget.viewFormat == DXGI_FORMAT_R10G10B10A2_UNORM &&
                    swapIt->second.colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                auto known = [&](const Attachment& a) {
                    const auto it = state->resources.find(a.resource);
                    return it != state->resources.end() && it->second.identity == a.identity;
                };
                if (!known(plan->colorTarget) || !known(plan->depthTarget) ||
                    (plan->hostSkyColor && !known(*plan->hostSkyColor))) plan.reset();
            }
            if (plan && !hasGeometry) {
                // Classic needs an overlapping terrain surface. Tell the scheduler even when its first cut is empty.
                state->continuousSurface = packInput || plan->mode == RenderMode::VanillaClassicDx12;
                state->lastEmptyModeCheck = qpcNow;
                state->matchedPath.store({cam.worldEpoch, plan->mode});
            }
            if (!plan || (!hasGeometry && !packInput)) {
                lock.unlock();
                submit(count, lists);
                return;
            }
            cfg = state->settings;
            resGen = state->resourceGeneration;
            curTileGen = state->tileGeneration;
            needClearTiles = state->gpu && state->gpu->tileGeneration != curTileGen;
            useV2ThisFrame = state->v2Queue.shouldUseV2(cam.worldEpoch) && (hasV2Geometry || !hasV1Geometry);
            shouldSplice = true;
        }

        if (!shouldSplice || !plan) {
            submit(count, lists);
            return;
        }

            InternalScope scope;
            auto* state = observer;
            auto& patched = state->patchedLists;
            if (count == UINT_MAX) { submit(count, lists); return; }
            // 先完成可能分配内存的步骤，不把未提交的命令写入 fence 账本。
            patched.resize(static_cast<std::size_t>(count) + 1);
            const auto split = std::min<std::size_t>(plan->insertBeforeIndex, count);
            std::copy_n(lists, split, patched.begin());
            std::copy_n(lists + split, count - split, patched.begin() + split + 1);
            if (!state->gpu || state->gpu->queue.Get() != queue) {
                ComPtr<ID3D12Device> device;
                check(queue->GetDevice(IID_PPV_ARGS(&device)), "Get LOD splice device");
                check(device->GetDeviceRemovedReason(), "Get LOD splice device status");
                if (state->gpu && !state->gpu->drain(false)) { submit(count, lists); return; }
                auto replacement = std::make_shared<GpuContext>();
                replacement->initialize(queue);
                replacement->tileGeneration = curTileGen;
                if (state->gpu) state->reuploadEpoch.store(cam.worldEpoch);
                state->gpu = std::move(replacement);
                needClearTiles = false;
            }
            auto& ctx = *state->gpu;
            auto& toUpload = state->legacyUploads;
            toUpload.clear();
            if (ctx.lastSignalled < ctx.lastExecuted) {
                if (FAILED(queue->Signal(ctx.fence.Get(),ctx.lastExecuted))) {
                    check(ctx.device->GetDeviceRemovedReason(),"Device removed while signalling LOD fence");
                    submit(count, lists); return;
                }
                ctx.lastSignalled = ctx.lastExecuted;
            }
            auto& slot = ctx.frames[ctx.nextFrame % kFrameSlots];
            const auto completed = ctx.fence->GetCompletedValue();
            if (completed == UINT64_MAX) {
                check(DXGI_ERROR_DEVICE_REMOVED, "Record LOD splice");
            }
            // 不在宿主提交线程等待 GPU。Marker 消费端会拒绝无新生产者的数据。
            if (slot.fence > completed) {
                submit(count, lists);
                return;
            }
            ctx.retireSpliceTextures(completed);
            if (ctx.clearDepthSample && ctx.clearDepthFence <= completed) {
                try {
                    if (ctx.clearDepthEpoch == cam.worldEpoch) {
                        ctx.clearCapture.counts = ctx.clearDepthSample->readCounts();
                        ctx.clearCapture.lodDepth = ctx.clearDepthSample->readLodDepth();
                        ctx.clearCapture.compositedRgba = ctx.clearDepthSample->readColor();
                        if (ctx.v2Renderer) {
                            ctx.v2Renderer->collectCompleted(completed);
                            auto selected = ctx.v2Renderer->takeCaptureStats();
                            if (selected && selected->submissionFence == ctx.clearDepthFence &&
                                selected->worldEpoch == ctx.clearDepthEpoch && selected->depthCameraQpc == ctx.clearDepthQpc)
                                ctx.clearCapture.selection = std::move(selected);
                        }
                        for (const auto n : ctx.clearCapture.counts) ++ctx.clearDepthCounts[n];
                        ctx.clearDepthReady = true;
                        state->clearCaptureReady.store(true, std::memory_order_release);
                    }
                } catch (const std::exception&) {
                    ctx.clearCapture = {};
                    ctx.clearDepthUnavailable = true;
                    state->clearCaptureReady.store(false, std::memory_order_release);
                }
                ctx.clearDepthSample.reset();
            }
            if (!useV2ThisFrame) {
                if (!ctx.renderer) ctx.renderer = std::make_unique<render::LodRendererD3D12>(ctx.device.Get(),plan->mode);
                ctx.renderer->collectCompleted(completed);
            }
            if (!useV2ThisFrame && ctx.v2Renderer) {
                ctx.v2Renderer->collectCompleted(completed);
                state->v2Queue.publishFeedback(ctx.v2Renderer->worldEpoch(), ctx.v2Renderer->takePageRequests(),
                                               ctx.v2Renderer->lastFrameStats(), ctx.v2Renderer->megaBufferStats(),
                                               ctx.v2Renderer->budget());
            }
            if (needClearTiles) {
                if (ctx.renderer) ctx.renderer->clearTiles();
                ctx.tileGeneration = curTileGen;
            }

            if (!useV2ThisFrame) {
                std::lock_guard lock(gate);
                if (state->requestedEpoch == cam.worldEpoch) {
                    std::size_t uploads{}, changes{};
                    while (!state->pending.empty()) {
                        auto& batch = state->pending.front();
                        const auto batchUploads = static_cast<std::size_t>(std::ranges::count_if(batch,
                            [](const auto& item) { return item.mesh.has_value(); }));
                        if (changes && (uploads + batchUploads > V2TransferQueue::uploadLimits(cfg.uploadBudgetMode).meshes || changes + batch.size() > 256)) break;
                        uploads += batchUploads;
                        changes += batch.size();
                        state->pendingCount -= batch.size();
                        std::move(batch.begin(), batch.end(), std::back_inserter(toUpload));
                        state->pending.pop_front();
                    }
                    if (!toUpload.empty()) state->queueSpace.notify_all();
                }
            }

            nextFenceValue = ++ctx.lastReserved;
            check(slot.allocator->Reset(), "Reset LOD allocator");
            check(slot.list->Reset(slot.allocator.Get(), nullptr), "Reset LOD command list");
            auto* cmd = slot.list.Get();

            render::v2::V2PassOptions v2Opts{};
            std::size_t v2ResidentNow{};
            if (useV2ThisFrame) {
                auto& v2 = ctx.ensureV2Renderer(plan->mode);
                const bool scopedBurst = std::abs(cam.proj[5]) > 5.5F;
                v2Opts = state->v2Queue.consumeToRenderer(
                    cmd, v2, cam.worldEpoch, completed, nextFenceValue,
                    ctx.v2Generation, ctx.v2StyleRevision, ctx.v2AtlasRevision, queue, present, scopedBurst);
                v2ResidentNow = v2.residentNodeCount();
            } else {
                for (const auto& item : toUpload) {
                    if (item.mesh) ctx.renderer->uploadTile(cmd, item.key, *item.mesh, nextFenceValue);
                    else ctx.renderer->removeTile(item.key);
                }
                toUpload.clear();
            }

            const auto tileCountNow = useV2ThisFrame ? (needClearTiles ? 0 : state->uploaded.load()) : ctx.renderer->tileCount();
            const bool hasDrawableLod = useV2ThisFrame ? (v2ResidentNow > 0) : (tileCountNow > 0);
            const bool canDrawThisFrame = hasDrawableLod && cam.drawLod && state->drawPermitted && state->requestedEpoch == cam.worldEpoch;
            if (packInput && (!consumePackInput || !canDrawThisFrame || (packTranslucent && !useV2ThisFrame))) {
                constexpr float empty[4]{};
                cmd->ClearRenderTargetView(packInput->rtv->GetCPUDescriptorHandleForHeapStart(), empty, 0, nullptr);
                if (packTranslucent) cmd->ClearRenderTargetView(packTranslucent->rtv->GetCPUDescriptorHandleForHeapStart(), empty, 0, nullptr);
                terrainWork = TerrainWork::Clear;
            } else if (canDrawThisFrame) {
                // Create/reuse cached non-owning host RTV view.
                auto* rtvRes = packInput ? packInput->texture.Get() : plan->colorTarget.resource;
                const auto rtvId = packInput ? packInput->identity : plan->colorTarget.identity;
                const GpuContext::CachedViewKey rtvKey{rtvRes, rtvId, resGen, plan->colorTarget.viewFormat, plan->colorTarget.samples};
                const auto rtvHandle = ctx.rtv->GetCPUDescriptorHandleForHeapStart();
                if (ctx.cachedRtv != rtvKey) {
                    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
                    rtvDesc.Format = plan->colorTarget.viewFormat;
                    rtvDesc.ViewDimension = plan->colorTarget.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
                    ctx.device->CreateRenderTargetView(rtvRes, &rtvDesc, rtvHandle);
                    ctx.cachedRtv = rtvKey;
                }

                render::HostFrameAttachments att{};
                att.rtv = rtvHandle;
                att.rtvFormat = plan->colorTarget.viewFormat;
                att.resourceGeneration = resGen;
                att.submissionFence = nextFenceValue;
                att.hostSampleCount = plan->colorTarget.samples;
                att.hostSampleQuality = plan->colorTarget.sampleQuality;

                bool transitionedDepth = false;
                D3D12_RESOURCE_STATES depthSrvStateUsed = kPixelResource;
                const auto srvBase = ctx.srv->GetCPUDescriptorHandleForHeapStart();
                if (plan->useHardwareDepthTest) {
                    const GpuContext::CachedViewKey dsvKey{plan->depthTarget.resource, plan->depthTarget.identity, resGen,
                                                           plan->depthTarget.viewFormat, plan->depthTarget.samples};
                    const auto dsvHandle = ctx.dsv->GetCPUDescriptorHandleForHeapStart();
                    if (ctx.cachedDsv != dsvKey) {
                        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
                        dsvDesc.Format = plan->depthTarget.viewFormat;
                        dsvDesc.ViewDimension = plan->depthTarget.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
                        ctx.device->CreateDepthStencilView(plan->depthTarget.resource, &dsvDesc, dsvHandle);
                        ctx.cachedDsv = dsvKey;
                    }
                    att.hostDsv = dsvHandle;
                    att.hostDsvFormat = plan->depthTarget.viewFormat;
                } else if (!packInput && plan->depthTarget.shaderReadable && plan->depthTarget.samples == 1) {
                    // Classic / MSAA frames skip compute Hi-Z; Deferred HDR & Arke L1 get compute-readable SRV depth.
                    const bool wantComputeDepth = useV2ThisFrame && v2Opts.enableHiZ &&
                        plan->mode != RenderMode::VanillaClassicDx12;
                    depthSrvStateUsed = wantComputeDepth
                        ? (kPixelResource | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                        : kPixelResource;
                    if ((plan->depthState & depthSrvStateUsed) != depthSrvStateUsed) {
                        const auto b = transition(plan->depthTarget.resource, plan->depthState, depthSrvStateUsed);
                        cmd->ResourceBarrier(1, &b);
                        transitionedDepth = true;
                    }
                    const DXGI_FORMAT depthSrvFmt =
                        (plan->depthTarget.format == DXGI_FORMAT_R32_TYPELESS ||
                         plan->depthTarget.viewFormat == DXGI_FORMAT_D32_FLOAT)
                            ? DXGI_FORMAT_R32_FLOAT
                            : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                    const GpuContext::CachedViewKey depthSrvKey{plan->depthTarget.resource, plan->depthTarget.identity, resGen, depthSrvFmt, 1};
                    if (ctx.cachedDepthSrv != depthSrvKey) {
                        makeSrv(ctx.device.Get(), plan->depthTarget.resource, depthSrvFmt, srvBase);
                        ctx.cachedDepthSrv = depthSrvKey;
                    }
                    att.sceneDepthSrv = srvBase;
                    att.sceneDepthComputeReadable = wantComputeDepth;
                    if (plan->hostSkyColor) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE skySrv{srvBase.ptr + ctx.srvStride};
                        const GpuContext::CachedViewKey skySrvKey{plan->hostSkyColor->resource, plan->hostSkyColor->identity,
                                                                  resGen, plan->hostSkyColor->viewFormat, 1};
                        if (ctx.cachedSkySrv != skySrvKey) {
                            makeSrv(ctx.device.Get(), plan->hostSkyColor->resource, plan->hostSkyColor->viewFormat, skySrv);
                            ctx.cachedSkySrv = skySrvKey;
                        }
                        att.hostColorSrv = skySrv;
                    }
                }

                const float liveRadius = (cam.liveRadiusBlocks > 0.0F && std::isfinite(cam.liveRadiusBlocks))
                    ? cam.liveRadiusBlocks : 0.0F;
                if (useV2ThisFrame) {
                    if (liveRadius > 0.0F) {
                        v2Opts.maxRadiusBlocks = liveRadius;
                    }
                    const bool canRunHostHiZ = plan->mode != RenderMode::VanillaClassicDx12 &&
                        !plan->useHardwareDepthTest && att.hostSampleCount == 1 &&
                        att.sceneDepthSrv.has_value() && att.sceneDepthComputeReadable &&
                        plan->depthTarget.width == plan->colorTarget.width && plan->depthTarget.height == plan->colorTarget.height;
                    if (!canRunHostHiZ) {
                        v2Opts.useHostDepthForHiZ = false;
                    }
                }
                const float effectiveLodFar = (useV2ThisFrame && liveRadius > 0.0F)
                    ? std::max(cfg.lodFar, std::min(131072.0F, liveRadius * 1.5F + 1024.0F))
                    : cfg.lodFar;

                render::FrameViewContext view{};
                if (packInput) {
                    att.shaderpackTarget = packInput->texture.Get();
                    if (packTranslucent) {
                        view.shaderpackReferenceView = packReferenceView;
                        view.shaderpackUncertainView = uncertainPackView;
                        att.shaderpackIdentity = packInput->identity;
                        att.shaderpackTiming = packTiming.Get();
                        att.shaderpackTimingState = timingState;
                        att.shaderpackTranslucentTarget = packTranslucent->texture.Get();
                        att.shaderpackTranslucentRtv = packTranslucent->rtv->GetCPUDescriptorHandleForHeapStart();
                    }
                    att.shaderpackMaterialIds = packInput->payload == ShaderpackPayload::MaterialIds;
                }
                view.view = cam.view;
                view.proj = cam.proj;
                view.invProj = cam.invProj;
                view.lodProjReverseZ = makeLodProjReverseZ(cam.proj, cfg.lodNear, effectiveLodFar);
                if (packTranslucent) {
                    view.lodProjReverseZ[0] *= packFocalScale[0];
                    view.lodProjReverseZ[5] *= packFocalScale[1];
                }
                view.cameraPosDouble = cam.cameraPosDouble;
                view.depthCameraQpc = depthCameraQpc;
                view.latestCameraQpc = cam.qpc;
                view.viewport = {0.0F, 0.0F, static_cast<float>(plan->colorTarget.width), static_cast<float>(plan->colorTarget.height), 0.0F, 1.0F};
                view.fogColor = cam.fogColor;
                view.skyHorizonColor = cam.skyHorizonColor;
                setTerrainFog(view, cfg, cam.renderDistance, liveRadius);
                view.deferredLighting = plan->mode == RenderMode::VanillaDeferredHdr;
                view.skyLightColor = cam.skyLightColor;
                view.sunriseColor = cam.sunriseColor;
                view.sceneDepthClearValue = 1.0F;
                view.sceneDepthIsReverseZ = false;
                view.enableDepthCompare = att.sceneDepthSrv.has_value() || att.hostDsv.has_value();
                view.clearDepthOnly = liveRadius > 0.0F;
                view.scaledSceneDepth = plan->depthTarget.width != plan->colorTarget.width ||
                    plan->depthTarget.height != plan->colorTarget.height;
                view.blendLodAtVanillaEdge = cfg.blendLodAtVanillaEdge;
                if (view.clearDepthOnly && !packInput && std::isfinite(cam.renderDistance))
                    view.nativeTerrainDistance = std::max(0.0F, cam.renderDistance);
                if (plan->mode == RenderMode::VanillaClassicDx12)
                    view.classicFogDistance = view.nativeTerrainDistance;
                if (cam.distanceFogAtNativeEdge &&
                    (plan->mode == RenderMode::VanillaDeferredHdr || plan->mode == RenderMode::ArkeL1Composite))
                    view.shadedFogDistance = view.nativeTerrainDistance;
                view.depthEpsilon = 1.25F;

                view.rightHanded = cam.proj[11] < 0.0F;
                view.useHostSkyFog = plan->hostSkyColor.has_value();
                view.hostSkySrgb = plan->hostSkyColor &&
                    (plan->hostSkyColor->viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                     plan->hostSkyColor->viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM);
                view.flipHostTexturesY = plan->mode == RenderMode::ArkeL1Composite;
                view.outputSrgbEncode = plan->outputSrgbEncode && !plan->outputHdr10;
                view.outputHdr10 = plan->outputHdr10;
                view.outputRadianceScale = (plan->mode == RenderMode::VanillaDeferredHdr) ? cfg.hdrRadianceScale : 1.0F;
                view.hostPresent = present;
                view.activeRenderMode = plan->mode;
                view.sunDirection = cam.sunDirection;
                view.skyLightScale = cam.skyLightScale;
                view.ambientLight = cam.ambientLight;
                view.displayBrightness = cam.displayBrightness;
                view.animationTick = cam.animationTick;
                view.rain = cam.rain;

                if (useV2ThisFrame) {
                    // 显式抓取才采集；只保留一份在途或待取的样本，不等待 GPU。
                    auto captureEpoch = cam.worldEpoch;
                    if (v2Opts.watchedNode && captureEpoch > 0 && !ctx.clearDepthSample && !ctx.retiredClearDepthSample &&
                        (ctx.clearCapture.counts.empty() || ctx.clearDepthEpoch != captureEpoch) &&
                        plan->mode == RenderMode::VanillaClassicDx12 &&
                        view.clearDepthOnly && att.hostDsv && plan->depthState == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
                        plan->depthTarget.format == DXGI_FORMAT_D24_UNORM_S8_UINT &&
                        att.hostDsvFormat == DXGI_FORMAT_D24_UNORM_S8_UINT && plan->depthTarget.samples == 4 &&
                        plan->depthTarget.width == plan->colorTarget.width &&
                        plan->depthTarget.height == plan->colorTarget.height &&
                        state->classicCaptureRequestedEpoch.compare_exchange_strong(captureEpoch, 0)) {
                        ctx.clearDepthReady = false;
                        ctx.clearDepthUnavailable = false;
                        ctx.clearDepthCounts = {};
                        try {
                            auto sample = std::make_unique<ClearDepthSample>(ctx.device.Get(),
                                plan->depthTarget.width, plan->depthTarget.height,
                                DXGI_SAMPLE_DESC{4, plan->depthTarget.sampleQuality});
                            sample->prepareLodDepth(ctx.device.Get());
                            if (plan->colorState == D3D12_RESOURCE_STATE_RENDER_TARGET) {
                                // 不支持的颜色附件不影响原版与 LOD 深度采集。
                                try { sample->prepareColor(ctx.device.Get(), plan->colorTarget.resource, att.rtvFormat); }
                                catch (const std::exception&) {}
                            }
                            ctx.clearDepthSample = std::move(sample);
                            ctx.clearDepthSample->record(cmd, *att.hostDsv);
                            att.inspectLodDepthContext = ctx.clearDepthSample.get();
                            att.inspectLodDepth = [](ID3D12GraphicsCommandList* list, ID3D12Resource* opaque,
                                                     ID3D12Resource* transparent, void* context) noexcept {
                                static_cast<ClearDepthSample*>(context)->recordLodDepth(list, opaque, transparent);
                            };
                            ctx.clearDepthFence = nextFenceValue;
                            ctx.clearDepthEpoch = cam.worldEpoch;
                            ctx.clearDepthQpc = depthCameraQpc;
                            ctx.clearCapture = {nextFenceValue, cam, view.lodProjReverseZ,
                                ctx.clearDepthSample->width(), ctx.clearDepthSample->height(), {}, {}, {}, {}};
                            ctx.clearCapture.camera.qpc = depthCameraQpc;
                        } catch (const std::exception&) {
                            ctx.clearDepthUnavailable = true;
                        }
                    }
                    v2Opts.retainCaptureStats = att.inspectLodDepthContext != nullptr;
                    const auto priorSerial = ctx.v2Renderer->shaderpackExportSerial();
                    ctx.v2Renderer->recordPass(cmd, view, att, v2Opts, queue);
                    if (packTranslucent && ctx.v2Renderer->shaderpackExportSerial() != priorSerial)
                        packExportSerial = ctx.v2Renderer->shaderpackExportSerial();
                    if (att.inspectLodDepthContext)
                        ctx.clearDepthSample->recordColor(cmd);
                } else {
                    ctx.renderer->recordLodPass(cmd, view, att);
                }

                terrainWork = TerrainWork::Draw;
                if (transitionedDepth) {
                    const auto b = transition(plan->depthTarget.resource, depthSrvStateUsed, plan->depthState);
                    cmd->ResourceBarrier(1, &b);
                }
            }

            check(cmd->Close(), "Close LOD command list");
            patched[split] = cmd;

            std::lock_guard lock(gate);
            if (packExportSerial &&
                state->voxyCameras.identity == packInput->identity && state->worldEpoch == cam.worldEpoch) {
                auto& samples = state->voxyCameras.samples;
                samples[present % samples.size()].serial = packExportSerial;
            }
            state->uploaded = tileCountNow;
            state->uploadedEpoch = cam.worldEpoch;
            state->lastSamples = plan->depthTarget.samples;
            state->lastDepthFormat = plan->depthTarget.format;
            state->lastDepthViewFormat = plan->depthTarget.viewFormat;
            state->lastDepthShaderReadable = plan->depthTarget.shaderReadable;
            state->lastHardwareDepth = plan->useHardwareDepthTest;
            state->lastDepthContractFence = nextFenceValue;
            state->lastTargets = {plan->colorTarget.identity, plan->depthTarget.identity,
                                  plan->hostSkyColor ? plan->hostSkyColor->identity : 0};
            state->lastMode = plan->mode;
            state->matchedPath.store({cam.worldEpoch, plan->mode});
            state->lastSplice = now();
            state->continuousSurface = packInput || plan->mode == RenderMode::VanillaClassicDx12;
            state->vanillaMode = plan->mode == RenderMode::VanillaClassicDx12 || plan->mode == RenderMode::VanillaDeferredHdr;
            ++state->spliceCount;
            state->diagGpu.removed = S_OK;
            if (ctx.renderer) state->diagGpu.occlusion = ctx.renderer->completedOcclusion();
            state->diagGpu.clearDepthReady = ctx.clearDepthReady;
            state->diagGpu.clearDepthUnavailable = ctx.clearDepthUnavailable;
            state->diagGpu.clearDepthFence = ctx.clearDepthFence;
            state->diagGpu.clearDepthEpoch = ctx.clearDepthEpoch;
            state->diagGpu.clearDepthQpc = ctx.clearDepthQpc;
            state->diagGpu.clearDepthCounts = ctx.clearDepthCounts;
            recordedSlot = &slot;
        } catch (const std::exception& e) {
            auto* state = observer;
            InternalScope scope;
            ComPtr<ID3D12Device> device;
            queue->GetDevice(IID_PPV_ARGS(&device));
            if (!state || !state->recoverDeviceLoss(device.Get(), d3dResult(e), "LOD splice")) {
                std::lock_guard lock(gate);
                if (state) state->fail(e.what());
            }
        } catch (...) {
            std::lock_guard lock(gate);
            if (auto* state = observer) state->fail("Unknown D3D12 render bridge error");
        }

        if (recordedSlot) {
            auto& patched = observer->patchedLists;
            auto& ctx = *observer->gpu;
            // The host texture owns the marker's copy source via private data.
            // Keep additional references for our splice, including its timing read.
            recordedSlot->spliceTextures = {
                packInput ? packInput->texture : nullptr,
                packTranslucent ? packTranslucent->texture : nullptr,
                packTiming
            };
            submit(static_cast<UINT>(patched.size()), patched.data());
            recordedSlot->fence = nextFenceValue;
            ++ctx.nextFrame;
            ctx.lastExecuted = nextFenceValue;
            if (packInput) packInput->initialized.store(true);
            if (packTranslucent) packTranslucent->initialized.store(true);
            if (auto* state = observer) state->lastTerrainWork.store(terrainWork, std::memory_order_relaxed);
            InternalScope scope;
            if (auto* state = observer; state && state->gpu && state->gpu->fence) {
                const auto result = queue->Signal(state->gpu->fence.Get(), nextFenceValue);
                if (SUCCEEDED(result)) state->gpu->lastSignalled = nextFenceValue;
                else state->recoverDeviceLoss(state->gpu->device.Get(), result, "LOD splice signal");
            }
        } else {
            submit(count, lists);
        }
    }

    inline static Origin d3d12CreateOrigin{};
    inline static Origin dxgiFactoryOrigin{};
    inline static Origin dxgiFactory1Origin{};
    inline static Origin dxgiFactory2Origin{};

    static HRESULT WINAPI detourD3D12Create(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(d3d12CreateOrigin.function);
        if (internal || exportDepth != 0) return fn(adapter, level, riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(adapter, level, riid, out);
        if (SUCCEEDED(hr) && out && *out) {
            ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&dev)))) {
                observe([&](Impl& state) { state.deviceHooks(dev.Get()); });
            }
        }
        return hr;
    }

    static void onFactory(void** out) {
        if (!out || !*out) return;
        ComPtr<IDXGIFactory> base;
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&base)))) return;
        ComPtr<IDXGIFactory2> f2;
        base.As(&f2);
        observe([&](Impl& state) {
            state.hook<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>("CreateSwapChain", base.Get(), 10);
            if (f2) {
                if (f2.Get() != base.Get()) {
                    state.hook<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>("CreateSwapChain", f2.Get(), 10);
                }
                state.hook<&IDXGIFactory2::CreateSwapChainForHwnd, &Impl::createSwapHwnd, Timing::Factory>("CreateSwapChainForHwnd", f2.Get(), 15);
                state.hook<&IDXGIFactory2::CreateSwapChainForCoreWindow, &Impl::createSwapCore, Timing::Factory>("CreateSwapChainForCoreWindow", f2.Get(), 16);
                state.hook<&IDXGIFactory2::CreateSwapChainForComposition, &Impl::createSwapComp, Timing::Factory>("CreateSwapChainForComposition", f2.Get(), 24);
            }
        });
    }

    static HRESULT WINAPI detourFactory(REFIID riid, void** out) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiFactoryOrigin.function);
        if (internal || exportDepth != 0) return fn(riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(riid, out);
        if (SUCCEEDED(hr)) onFactory(out);
        return hr;
    }
    static HRESULT WINAPI detourFactory1(REFIID riid, void** out) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiFactory1Origin.function);
        if (internal || exportDepth != 0) return fn(riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(riid, out);
        if (SUCCEEDED(hr)) onFactory(out);
        return hr;
    }
    static HRESULT WINAPI detourFactory2(UINT flags, REFIID riid, void** out) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiFactory2Origin.function);
        if (internal || exportDepth != 0) return fn(flags, riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(flags, riid, out);
        if (SUCCEEDED(hr)) onFactory(out);
        return hr;
    }

    void installBootstrap() {
        auto hookExport = [&](const char* name, const wchar_t* dll, const char* proc, void* detour, Origin& slot) {
            HMODULE mod = GetModuleHandleW(dll);
            if (!mod) mod = LoadLibraryW(dll);
            void* target = mod ? reinterpret_cast<void*>(GetProcAddress(mod, proc)) : nullptr;
            if (target && !attempted.contains(target) && !slot.occupied) install(name, target, detour, slot);
        };
        hookExport("D3D12CreateDevice", L"d3d12.dll", "D3D12CreateDevice", reinterpret_cast<void*>(&detourD3D12Create), d3d12CreateOrigin);
        hookExport("CreateDXGIFactory", L"dxgi.dll", "CreateDXGIFactory", reinterpret_cast<void*>(&detourFactory), dxgiFactoryOrigin);
        hookExport("CreateDXGIFactory1", L"dxgi.dll", "CreateDXGIFactory1", reinterpret_cast<void*>(&detourFactory1), dxgiFactory1Origin);
        hookExport("CreateDXGIFactory2", L"dxgi.dll", "CreateDXGIFactory2", reinterpret_cast<void*>(&detourFactory2), dxgiFactory2Origin);
    }
};

void setTerrainFog(render::FrameViewContext& view, const BridgeSettings& settings,
                   float nativeDistance, float liveRadius) {
    view.terrainRadius = liveRadius;
    view.fogStart = settings.lodFogStart;
    view.fogEnd = settings.lodFogEnd;
    if (liveRadius <= 0.0F) return;
    // Start the default veil just beyond native terrain; closer presets approach the seam gently.
    const float edge = std::max(64.0F, nativeDistance);
    view.fogStart = edge * (0.85F + 0.25F * settings.lodFogStart / 280.0F);
    view.fogEnd = std::max(view.fogStart + 64.0F, liveRadius * (settings.lodFogEnd / 2400.0F));
}

D3d12RenderBridge::D3d12RenderBridge() : impl_(std::make_unique<Impl>()) {}
D3d12RenderBridge::~D3d12RenderBridge() { static_cast<void>(stop()); }

void D3d12RenderBridge::start(probe::HookOps ops, BridgeSettings settings,
                              probe::D3d12TopologyProbe::ErrorHandler onError) {
    if (!ops.hook || !ops.unhook) throw std::invalid_argument("D3d12RenderBridge requires inline hook operations");
    auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    if (Impl::observer) throw std::logic_error("D3d12RenderBridge already started");
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    state.ops = ops;
    state.settings = settings;
    state.onError = std::move(onError);
    state.frequency = freq.QuadPart;
    state.failed = false;
    state.active = false;
    state.clearCaptureReady.store(false, std::memory_order_release);
    Impl::mainSwapQueue.store(nullptr, std::memory_order_release);
    state.diagGpu = {};
    state.deviceLossLogged = false;
    state.v2Queue.setFailed(false);
    state.v2Queue.setActive(false);
    Impl::observer = &state;
    state.installBootstrap();
}

static void defineArkeBlocks(PFN_ArkeLodDefineBlocks define, const std::vector<std::pair<std::string, std::uint32_t>>& blocks) {
    if (!define || blocks.empty()) return;
    std::vector<ArkeLodBlock> entries;
    entries.reserve(blocks.size());
    for (const auto& [name, key] : blocks) entries.push_back(ArkeLodBlock{name.c_str(), key});
    define(entries.data(), static_cast<std::uint32_t>(entries.size()));
}

bool D3d12RenderBridge::connectArke() {
    auto& state = *impl_;
    std::lock_guard lock(state.arkeMutex);
    if (state.arkeApi.registerProvider) {
        Impl::arkeStateTracking.store(true, std::memory_order_release);
        return true;
    }
    const HMODULE module = GetModuleHandleW(L"arke.dll");
    if (!module) return false;
    Impl::ArkeApi api{};
    api.registerProvider = reinterpret_cast<PFN_ArkeLodRegister>(GetProcAddress(module, "ArkeLodRegister"));
    api.unregisterProvider = reinterpret_cast<PFN_ArkeLodUnregister>(GetProcAddress(module, "ArkeLodUnregister"));
    api.defineBlocks = reinterpret_cast<PFN_ArkeLodDefineBlocks>(GetProcAddress(module, "ArkeLodDefineBlocks"));
    const auto status = reinterpret_cast<PFN_ArkeLodStatus>(GetProcAddress(module, "ArkeLodStatus"));
    if (!api.registerProvider || !api.unregisterProvider || !api.defineBlocks || !status) return false;
    defineArkeBlocks(api.defineBlocks, state.arkeBlocks);
    const ArkeLodProvider provider{sizeof(ArkeLodProvider), ARKE_LOD_VERSION, &state, &Impl::arkeRadius, &Impl::arkeRecord};
    if (api.registerProvider(&provider) != ARKE_LOD_VERSION) return false;
    state.arkeApi = api;
    Impl::arkeStatus.store(status, std::memory_order_release);
    Impl::arkeStateTracking.store(true, std::memory_order_release);
    return true;
}

void D3d12RenderBridge::setArkeBlocks(std::vector<std::pair<std::string, std::uint32_t>> blocks) {
    auto& state = *impl_;
    std::lock_guard lock(state.arkeMutex);
    state.arkeBlocks = std::move(blocks);
    defineArkeBlocks(state.arkeApi.defineBlocks, state.arkeBlocks);
}

void D3d12RenderBridge::disconnectArke() noexcept {
    auto& state = *impl_;
    std::lock_guard lock(state.arkeMutex);
    Impl::arkeStateTracking.store(false, std::memory_order_release);
    Impl::arkeStatus.store(nullptr, std::memory_order_release);
    Impl::arkeDriving.store(false, std::memory_order_release);
    arke_state::clearOpenLists();
    if (!state.arkeApi.unregisterProvider) return;
    state.arkeApi.unregisterProvider(&state);
    state.arkeApi = {};
}

bool D3d12RenderBridge::arkeConnected() const noexcept {
    return Impl::arkeStatus.load(std::memory_order_acquire) != nullptr;
}

bool D3d12RenderBridge::stop() noexcept {
    auto& state = *impl_;
    disconnectArke();
    std::unique_lock submitLock(Impl::submissionGate);
    Impl::arkeDriving.store(false, std::memory_order_release);
    if (state.arkePendingList) return false;
    if (state.gpu) {
        Impl::InternalScope scope;
        if (!state.gpu->drain()) return false;
    }
    {
        std::lock_guard lock(Impl::gate);
        if (Impl::observer == &state) {
            Impl::tracking.store(false, std::memory_order_release);
            Impl::drawCacheGen.fetch_add(1, std::memory_order_relaxed);
            ++Impl::recordingGeneration;
            Impl::transitionResources.clear();
            Impl::attachmentDescriptors.clear();
            state.active = false;
            Impl::observer = nullptr;
        }
        state.pending.clear();
        state.pendingCount = 0;
        state.v2Queue.setActive(false);
        state.queueSpace.notify_all();
        if (state.gpu) {
            Impl::InternalScope scope;
            state.gpu.reset();
        }
    }
    submitLock.unlock();
    const auto detach = [](void* context) {
        auto& st = *static_cast<Impl*>(context);
        for (auto i = st.hooks.size(); i != 0; --i) {
            const auto& h = st.hooks[i - 1];
            if (st.ops.unhook(h.target, h.detour, st.ops.detachWhenIdle == nullptr)) {
                h.origin->occupied = false;
                st.hooks.erase(st.hooks.begin() + static_cast<std::ptrdiff_t>(i - 1));
            }
        }
    };
    if (!state.hooks.empty()) {
        if (state.ops.detachWhenIdle) {
            if (!state.ops.detachWhenIdle(&state,detach)) return false;
        } else {
            if (horizon::rd::probe::HookActivity::active.load()) return false;
            detach(&state);
        }
    }
    const bool ok = state.hooks.empty();
    if (ok) {
        for (const auto mod : state.modules) FreeLibrary(mod);
        state.modules.clear();
        state.attempted.clear();
        state.descriptorSteps.clear();
        state.resources.clear();
        state.rtvs.clear();
        state.dsvs.clear();
        state.recordings.clear();
        state.voxyCameras = {};
        state.currentInput.reset();
        state.currentTranslucent.reset();
        state.listAliases.clear();
        state.swaps.clear();
        state.swapAliases.clear();
        state.mainSwap = nullptr;
        Impl::mainSwapQueue.store(nullptr, std::memory_order_release);
        state.clearCaptureReady.store(false, std::memory_order_release);
    }
    return ok;
}

void D3d12RenderBridge::updateSettings(BridgeSettings settings) {
    if (!(std::isfinite(settings.lodFar) && settings.lodNear > 0 && settings.lodFar > settings.lodNear &&
        settings.lodFogStart >= 0 && std::isfinite(settings.lodFogEnd) && settings.lodFogEnd > settings.lodFogStart &&
        std::isfinite(settings.hdrRadianceScale) && settings.hdrRadianceScale > 0))
        throw std::invalid_argument("Invalid LOD projection, fog or exposure");
    std::lock_guard lock(Impl::gate);
    impl_->settings = settings;
}

BridgeSettings D3d12RenderBridge::settings() const {
    std::lock_guard lock(Impl::gate);
    return impl_->settings;
}

void D3d12RenderBridge::setActive(bool active) {
    auto& state = *impl_;
    std::lock_guard submission(Impl::submissionGate);
    {
        std::lock_guard lock(Impl::gate);
        if (state.active != (active && !state.failed)) {
            Impl::drawCacheGen.fetch_add(1, std::memory_order_relaxed);
            for (auto& [list, record] : state.recordings) {
                const auto stride = record.rtvStep;
                record = {};
                record.rtvStep = stride;
            }
        }
        state.active = active && !state.failed;
        state.v2Queue.setActive(state.active);
        Impl::tracking.store(state.active, std::memory_order_release);
        if (state.active) return;
        arke_state::clearOpenLists();
        state.currentInput.reset();
        state.currentTranslucent.reset();
        state.voxyCameras = {};
        state.clearCaptureReady.store(false, std::memory_order_release);
        state.diagGpu.clearDepthReady = state.diagGpu.clearDepthUnavailable = false;
        state.pending.clear();
        state.pendingCount = 0;
        state.uploaded = 0;
        ++state.tileGeneration;
        const auto cutoff = now() - 10 * state.frequency;
        std::erase_if(state.swaps, [&](const auto& item) {
            const auto& swap = item.second;
            return (swap.window && !IsWindow(swap.window)) ||
                   (item.first != state.mainSwap && swap.lastPresent < cutoff);
        });
        std::erase_if(state.swapAliases, [&](const auto& item) { return !state.swaps.contains(item.second); });
        if (!state.swaps.contains(state.mainSwap)) {
            state.mainSwap = nullptr;
            Impl::mainSwapQueue.store(nullptr, std::memory_order_release);
        }
        state.queueSpace.notify_all();
    }
    state.releaseInactiveGpu();
}

void D3d12RenderBridge::setWorldEpoch(std::int64_t epoch) noexcept {
    if (impl_->requestedEpoch.exchange(epoch) != epoch) {
        impl_->drawPermitted = false;
        try { impl_->v2Queue.setEpoch(epoch); } catch (...) {}
    }
}

void D3d12RenderBridge::suspendDrawing() noexcept { impl_->drawPermitted = false; }

std::int64_t D3d12RenderBridge::takeReuploadEpoch() noexcept { return impl_->reuploadEpoch.exchange(0); }

void D3d12RenderBridge::publishCamera(const CameraState& camera) {
    auto& state = *impl_;
    if (camera.worldEpoch != state.requestedEpoch) return;
    if (!camera.inLevel || !camera.drawLod) state.drawPermitted = false;
    std::lock_guard lock(state.cameraMutex);
    if (camera.worldEpoch == state.requestedEpoch) {
        state.camera = std::allocate_shared<const CameraState>(
            std::pmr::polymorphic_allocator<CameraState>(&state.cameraStorage), camera);
        state.drawPermitted = camera.inLevel && camera.drawLod;
    }
}

bool D3d12RenderBridge::enqueueTile(std::int64_t epoch, const lod::TileKey& key, lod::TileMesh mesh,
                                    std::stop_token stop) {
    auto& state = *impl_;
    std::unique_lock lock(Impl::gate);
    state.queueSpace.wait(lock, stop, [&] {
        state.syncEpoch();
        return !state.active || state.failed || epoch != state.worldEpoch || state.pendingCount < kPendingTiles || state.pendingSingle(key);
    });
    return !stop.stop_requested() && state.queueTile(epoch, key, std::move(mesh));
}

bool D3d12RenderBridge::tryEnqueueTile(std::int64_t epoch, const lod::TileKey& key, lod::TileMesh mesh) {
    auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    state.syncEpoch();
    return state.queueTile(epoch, key, std::move(mesh));
}

bool D3d12RenderBridge::removeTile(std::int64_t epoch, const lod::TileKey& key) {
    auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    state.syncEpoch();
    return state.queueTile(epoch, key, std::nullopt);
}

bool D3d12RenderBridge::enqueueTileUpdates(std::int64_t epoch, std::vector<lod::TileUpdate> changes) {
    auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    state.syncEpoch();
    return state.queueTiles(epoch, std::move(changes));
}

std::size_t D3d12RenderBridge::uploadedTileCount() const noexcept {
    return impl_->uploadedEpoch == impl_->requestedEpoch ? impl_->uploaded.load() : 0;
}

void D3d12RenderBridge::setV2Enabled(bool enabled) noexcept {
    impl_->v2Queue.setEnabled(enabled);
}

bool D3d12RenderBridge::v2Enabled() const noexcept {
    return impl_->v2Queue.enabled();
}

void D3d12RenderBridge::setV2StyleTable(lod::v2::QuadStyleTable table) {
    std::lock_guard lock(impl_->v2StyleMutex);
    impl_->v2StyleSynced = false;
    impl_->v2StyleTable = std::move(table);
    impl_->v2Queue.setStyleTable(impl_->v2StyleTable);
    impl_->v2StyleSynced = true;
}

std::optional<RenderMode> D3d12RenderBridge::matchedRenderMode(std::int64_t epoch) const noexcept {
    const auto path = impl_->matchedPath.load();
    if (epoch && epoch == path.epoch && epoch == impl_->requestedEpoch) return path.mode;
    return {};
}

void D3d12RenderBridge::resetV2StyleTable() {
    setV2StyleTable({});
}

void D3d12RenderBridge::setV2TextureAtlas(std::shared_ptr<const lod::FaceTextureAtlas> atlas) {
    impl_->v2Queue.setTextureAtlas(std::move(atlas));
}

void D3d12RenderBridge::setV2PassOptions(render::v2::V2PassOptions options) {
    impl_->v2Queue.setPassOptions(options);
}

render::v2::V2PassOptions D3d12RenderBridge::v2PassOptions() const {
    return impl_->v2Queue.passOptions();
}

bool D3d12RenderBridge::deliverV2Mesh(std::int64_t epoch, lod::v2::NodeKey key,
                                     std::shared_ptr<const lod::v2::NodeQuadMesh> mesh,
                                     std::span<const lod::v2::GpuQuadStyle> styles,
                                     bool highPriority) {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    if (!impl_->v2Queue.canAccept(epoch)) return false;
    if (!mesh) return impl_->v2Queue.removeNode(epoch, key);
    if (mesh->key != key) return false;

    V2NodeUpdate update{.key = key, .page = std::move(mesh)};
    if (styles.size() > 65536) throw std::overflow_error("Local style palette exhausted");
    constexpr auto unused = UINT32_MAX;
    update.palette.resize(styles.size(), unused);
    for (const auto& channel : update.page->channels) {
        for (const auto quad : channel) {
            const auto index = (quad.hi >> 4) & 0xffffu;
            if (index >= styles.size()) throw std::out_of_range("Invalid local quad style ID");
            update.palette[index] = 0;
        }
    }
    while (!update.palette.empty() && update.palette.back() == unused) update.palette.pop_back();
    {
        std::lock_guard lock{impl_->v2StyleMutex};
        const auto version = impl_->v2StyleTable.version();
        const auto unchanged = impl_->v2StyleSynced ? impl_->v2StyleTable.entries().size() : 0;
        bool identity = true;
        for (std::size_t index = 0; index < update.palette.size(); ++index) {
            auto& id = update.palette[index];
            if (id == unused) continue;
            id = impl_->v2StyleTable.internResident(styles[index]);
            identity &= id == index;
        }
        if (identity) update.palette.clear();
        if (!impl_->v2StyleSynced || impl_->v2StyleTable.version() != version) {
            impl_->v2StyleSynced = false;
            impl_->v2Queue.setStyleTable(impl_->v2StyleTable, unchanged);
            impl_->v2StyleSynced = true;
        }
    }
    return impl_->v2Queue.tryEnqueueUpdate(epoch, std::move(update), highPriority);
}

std::vector<lod::v2::NodeKey> D3d12RenderBridge::takeV2RequestedChildren(std::int64_t epoch) {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    return impl_->v2Queue.takeRequestedChildren(epoch);
}

bool D3d12RenderBridge::tryEnqueueV2Node(std::int64_t epoch, lod::v2::NodeQuadMesh mesh) {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    return impl_->v2Queue.tryEnqueueNode(epoch, std::move(mesh));
}

bool D3d12RenderBridge::removeV2Node(std::int64_t epoch, const lod::v2::NodeKey& key) {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    return impl_->v2Queue.removeNode(epoch, key);
}

void D3d12RenderBridge::clearV2Nodes(std::int64_t epoch) {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    impl_->v2Queue.clearNodes(epoch);
}

std::vector<render::v2::PageMissRequest> D3d12RenderBridge::takeV2PageRequests() {
    impl_->v2Queue.setEpoch(impl_->requestedEpoch.load());
    return impl_->v2Queue.takePageRequests();
}

render::v2::GpuFrameStats D3d12RenderBridge::v2FrameStats() const noexcept {
    return impl_->v2Queue.frameStats();
}

render::v2::MegaBufferStats D3d12RenderBridge::v2MegaBufferStats() const noexcept {
    return impl_->v2Queue.megaBufferStats();
}

render::v2::BudgetFeedback D3d12RenderBridge::v2Budget() const noexcept {
    return impl_->v2Queue.budget();
}

std::size_t D3d12RenderBridge::uploadedV2NodeCount() const noexcept {
    return impl_->v2Queue.uploadedNodeCount(impl_->requestedEpoch.load());
}

D3d12RenderBridge::HudUploadStats D3d12RenderBridge::hudUploadStats() const noexcept {
    const auto snapshot = impl_->v2Queue.hudUploadStats();
    return {snapshot.frame.submissionFence, snapshot.frame.recordedBytes, snapshot.frame.cpuMicros,
            snapshot.frame.acceptedNodes, snapshot.frame.retriedNodes, snapshot.pendingCount,
            snapshot.pendingFeedbackCount};
}

bool D3d12RenderBridge::usingVanillaPipeline() const noexcept {
    return impl_->vanillaMode.load(std::memory_order_relaxed) && now()-impl_->lastSplice < impl_->frequency/2;
}

bool D3d12RenderBridge::needsContinuousSurface() const noexcept {
    return impl_->continuousSurface.load(std::memory_order_relaxed);
}

void D3d12RenderBridge::requestClassicClearCapture(std::int64_t epoch) noexcept {
    if (epoch > 0 && epoch == impl_->requestedEpoch.load())
        impl_->classicCaptureRequestedEpoch.store(epoch);
}

std::optional<ClassicClearCapture> D3d12RenderBridge::takeClassicClearCapture() {
    auto& state = *impl_;
    if (!state.clearCaptureReady.load(std::memory_order_acquire)) return {};
    std::lock_guard submitLock(Impl::submissionGate);
    state.clearCaptureReady.store(false, std::memory_order_release);
    if (!state.gpu || !state.gpu->clearDepthReady || state.gpu->clearCapture.counts.empty() ||
        state.gpu->clearDepthEpoch != state.requestedEpoch) return {};
    ClassicClearCapture result;
    std::swap(result, state.gpu->clearCapture);
    return result;
}

std::string D3d12RenderBridge::diagnostics() const {
    const auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    const HRESULT removed = state.diagGpu.removed;
    const auto regions = state.diagGpu.occlusion;
    const auto v2Mb = state.v2Queue.megaBufferStats();
    const auto v2Frame = state.v2Queue.frameStats();
    const auto uploadSnapshot = state.v2Queue.hudUploadStats();
    const auto& uploads = uploadSnapshot.frame;
    std::string selectedLods;
    for (std::size_t lod = 0; lod < v2Frame.selectedNodesByLod.size(); ++lod) {
        if (const auto count = v2Frame.selectedNodesByLod[lod]) {
            if (!selectedLods.empty()) selectedLods += ',';
            selectedLods += std::format("{}:{}", lod, count);
        }
    }
    std::string depthProbe;
    if (state.diagGpu.clearDepthReady && state.diagGpu.clearDepthEpoch == state.requestedEpoch) {
        const auto& counts = state.diagGpu.clearDepthCounts;
        depthProbe = std::format(" clearProbeFence={} clearProbeEpoch={} clearProbeQpc={} clearProbeCounts=[{},{},{},{},{}]",
            state.diagGpu.clearDepthFence, state.diagGpu.clearDepthEpoch, state.diagGpu.clearDepthQpc,
            counts[0], counts[1], counts[2], counts[3], counts[4]);
    } else if (state.diagGpu.clearDepthUnavailable) {
        depthProbe = " clearProbe=unavailable";
    }
    std::lock_guard cameraLock(state.cameraMutex);
    return std::format(
        "active={} failed={} mode={} terrainWork={} splices={} uploaded={} pending={} swaps={} res={} rtv={} dsv={} hooks={} errs={} devRemoved=0x{:08X} rain={:.3f} target={:.3f} saved={:.3f} sky={:.3f} ambient={:.3f} regionQueries={} regionHidden={} samples={} v2Nodes={} v2Pending={} v2Miss={} v2LiveMB={:.1f} v2Drawn={} v2SelectedLods=[{}] v2HiZCulled={} v2GpuMs={:.3f} hizMs={:.3f} cullMs={:.3f} geomMs={:.3f} compMs={:.3f} totalGpuMs={:.3f} drawnQuads=[{},{},{},{}] totalQuads={} v2UploadFence={} v2UploadBytes={} v2UploadCpuUs={} v2UploadAccepted={} v2UploadRetried={} v2DrawFence={} v2DrawEpoch={} depthCameraQpc={} latestCameraQpc={} drawEye=({:.6f},{:.6f},{:.6f}) qpcFrequency={} depthContractFence={} depthFormat={} depthViewFormat={} depthShaderReadable={} hardwareDepth={}{}",
        state.active, state.failed, modeName(state.lastMode),
        state.lastTerrainWork.load(std::memory_order_relaxed) == Impl::TerrainWork::Draw ? "draw" :
            state.lastTerrainWork.load(std::memory_order_relaxed) == Impl::TerrainWork::Clear ? "clear" : "none",
        state.spliceCount, uploadedTileCount(),
        state.pendingCount, state.swaps.size(), state.resources.size(), state.rtvs.size(),
        state.dsvs.size(), state.hooks.size(), state.errors, static_cast<UINT>(removed),
        state.camera->rain, state.camera->rainTarget, state.camera->savedRain, state.camera->skyLightScale, state.camera->ambientLight,
        regions.tested, regions.hidden, state.lastSamples,
        uploadedV2NodeCount(), state.v2Queue.pendingCount(), state.v2Queue.pendingFeedbackCount(),
        static_cast<double>(v2Mb.liveUsedBytes) / (1024.0 * 1024.0),
        v2Frame.drawnNodes, selectedLods, v2Frame.hiZCulled, v2Frame.gpuTotalMs,
        v2Frame.gpuHiZMs, v2Frame.gpuSelectMs, v2Frame.gpuDrawMs, v2Frame.gpuCompositeMs, v2Frame.gpuTotalMs,
        v2Frame.drawnQuads[0], v2Frame.drawnQuads[1], v2Frame.drawnQuads[2], v2Frame.drawnQuads[3],
        std::uint64_t(v2Frame.drawnQuads[0]) + v2Frame.drawnQuads[1] + v2Frame.drawnQuads[2] + v2Frame.drawnQuads[3],
        uploads.submissionFence, uploads.recordedBytes, uploads.cpuMicros, uploads.acceptedNodes, uploads.retriedNodes,
        v2Frame.submissionFence, v2Frame.worldEpoch, v2Frame.depthCameraQpc, v2Frame.latestCameraQpc,
        v2Frame.cameraPosition[0], v2Frame.cameraPosition[1], v2Frame.cameraPosition[2], state.frequency,
        state.lastDepthContractFence, static_cast<unsigned>(state.lastDepthFormat),
        static_cast<unsigned>(state.lastDepthViewFormat), state.lastDepthShaderReadable, state.lastHardwareDepth, depthProbe);
}

std::shared_lock<std::shared_mutex> BridgeTestAccess::holdReadGate() {
    return std::shared_lock(D3d12RenderBridge::Impl::gate);
}

BridgeTestAccess::State BridgeTestAccess::read(D3d12RenderBridge& bridge, ID3D12Resource* resource,
                                              ID3D12GraphicsCommandList* list) {
    auto& state = *bridge.impl_;
    std::lock_guard submission(state.submissionGate);
    std::shared_lock lock(state.gate);
    State out{};
    out.active = state.active;
    out.failed = state.failed;
    out.gpu = bool(state.gpu);
    out.resources = state.resources.size();
    if (const auto found = state.resources.find(resource); found != state.resources.end()) out.label = found->second.name;
    if (const auto found = state.recordings.find(state.listKey(list)); found != state.recordings.end()) {
        const auto& transitions = found->second.summary.endStates;
        out.transitions = static_cast<std::size_t>(std::distance(transitions.begin(), transitions.end()));
    }
    if (state.gpu) {
        out.submits = state.gpu->arkeSubmitting;
        out.fenceSignalled = state.gpu->lastSignalled;
        out.v2Renderer = state.gpu->v2Renderer.get();
    }
    return out;
}

void BridgeTestAccess::stageArkeList(D3d12RenderBridge& bridge, ID3D12CommandQueue* queue,
                                   ID3D12GraphicsCommandList* list) {
    using Impl = D3d12RenderBridge::Impl;
    auto& state = *bridge.impl_;
    std::lock_guard submission(state.submissionGate);
    if (!state.gpu) {
        Impl::InternalScope internal;
        auto gpu = std::make_shared<GpuContext>();
        gpu->initialize(queue);
        gpu->ensureV2Renderer(RenderMode::ArkeShaderpack);
        state.gpu = std::move(gpu);
    }
    std::lock_guard lock(state.gate);
    state.syncEpoch();
    state.arkePendingList = static_cast<ID3D12CommandList*>(list);
    state.arkePendingFence = ++state.gpu->lastReserved;
    state.arkePendingSubmission.store(true, std::memory_order_release);
}

HRESULT BridgeTestAccess::resizeWithBusyContext() {
    // Exercise the detour dispatch without creating a real window or swapping buffers.
    return D3d12RenderBridge::Impl::resize([](IDXGISwapChain*) { return S_FALSE; },
                                           static_cast<IDXGISwapChain*>(nullptr));
}

void BridgeTestAccess::simulateArkeRecordFailure(ID3D12GraphicsCommandList* list, HRESULT result) noexcept {
    D3d12RenderBridge::Impl::handleArkeRecordFailure(list, result, "Synthetic Arke recording failure");
}

} // namespace horizon::rd::live
