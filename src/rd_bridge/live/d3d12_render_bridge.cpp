#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "rd_bridge/live/splice_planner.hpp"

#include <Windows.h>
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
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace horizon::rd::live {
namespace {

using Microsoft::WRL::ComPtr;
using render::RenderMode;
constexpr std::size_t kFrameSlots = 4;
constexpr std::size_t kPendingTiles = 1024;
constexpr std::size_t kUploadsPerFrame = 32;
constexpr DWORD kWaitMs = 2000;
constexpr std::size_t kHookImplementations = 4;
constexpr std::size_t kMaxPasses = 512;
constexpr std::size_t kMaxResources = 32768;
constexpr std::size_t kMaxDescriptors = 65536;
constexpr GUID kAttachmentIdentity{0xc95efcac, 0x98e1, 0x4164, {0x94, 0x54, 0x7a, 0x97, 0x23, 0x24, 0x9d, 0x71}};
constexpr auto kPixelResource = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(std::format("{} failed (0x{:08X})", operation, static_cast<UINT>(hr)));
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
    case RenderMode::ArkeL2Hdr: return "ArkeL2Hdr";
    case RenderMode::StandaloneViewer: return "StandaloneViewer";
    }
    return "unknown";
}

bool isAttachment(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
        desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
}

bool trackedState(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R11G11B10_FLOAT ||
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
};

struct GpuContext {
    ComPtr<ID3D12CommandQueue> queue; // Only our queue/device and objects are owned here.
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    std::array<GpuFrame, kFrameSlots> frames;
    ComPtr<ID3D12DescriptorHeap> rtv, dsv, srv;
    std::unique_ptr<render::LodRendererD3D12> renderer;
    std::uint64_t lastExecuted{}, lastSignalled{}, tileGeneration{};
    std::size_t nextFrame{};

    ~GpuContext() { if (event) CloseHandle(event); }

    void initialize(ID3D12CommandQueue* hostQueue, RenderMode mode) {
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
        renderer = std::make_unique<render::LodRendererD3D12>(device.Get(), mode);
    }

    bool wait(std::uint64_t value) {
        auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= value) return true;
        // A previous timeout may still have an outstanding event registration. Check the
        // fence after every wake, and keep the timeout total bounded.
        ResetEvent(event);
        if (FAILED(fence->SetEventOnCompletion(value, event))) return false;
        const auto deadline = GetTickCount64() + kWaitMs;
        for (;;) {
            const auto time = GetTickCount64();
            if (time >= deadline || WaitForSingleObject(event, static_cast<DWORD>(deadline - time)) != WAIT_OBJECT_0) {
                return fence->GetCompletedValue() >= value;
            }
            completed = fence->GetCompletedValue();
            if (completed >= value) return true;
        }
    }

    bool drain() {
        if (!lastExecuted || fence->GetCompletedValue() == UINT64_MAX) return true;
        if (lastSignalled < lastExecuted) {
            if (FAILED(queue->Signal(fence.Get(), lastExecuted))) return FAILED(device->GetDeviceRemovedReason());
            lastSignalled = lastExecuted;
        }
        return wait(lastExecuted);
    }
};

enum class Timing { Before, After, HotBefore, HotAfter, Factory, Execute, Resize };

} // namespace

struct D3d12RenderBridge::Impl {
    inline static std::mutex gate;
    // Serializes submission+signal against resize and unload. Never held by metadata detours.
    inline static std::mutex submissionGate;
    inline static Impl* observer{};
    inline static std::atomic<bool> tracking{};
    inline static thread_local bool internal{};
    inline static thread_local unsigned factoryDepth{}, exportDepth{}, executeDepth{}, resizeDepth{};

    struct InternalScope {
        InternalScope() { internal = true; }
        ~InternalScope() { internal = false; }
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
        template <auto Callback, Timing When>
        struct Detours {
            using Fn = Result(STDMETHODCALLTYPE*)(Interface*, Args...);
            inline static std::array<Origin, kHookImplementations> origins{};
            inline static thread_local unsigned depth{};

            template <std::size_t I>
            static Result STDMETHODCALLTYPE call(Interface* self, Args... args) {
                const auto origin = reinterpret_cast<Fn>(origins[I].function);
                if (internal) return origin(self, args...);
                if constexpr (When == Timing::HotBefore || When == Timing::HotAfter || When == Timing::Execute) {
                    if (!tracking.load(std::memory_order_relaxed)) return origin(self, args...);
                }
                if constexpr (When == Timing::Execute) {
                    return Impl::execute(origin, self, args...);
                } else if constexpr (When == Timing::Resize) {
                    return Impl::resize(origin, self, args...);
                } else {
                    auto& level = When == Timing::Factory ? factoryDepth : depth;
                    if (level != 0) return origin(self, args...);
                    DepthScope scope(level);
                    if constexpr (When == Timing::After || When == Timing::HotAfter || When == Timing::Factory) {
                        const auto result = origin(self, args...);
                        if (SUCCEEDED(result)) observe([&](Impl& state) { (state.*Callback)(self, args...); });
                        return result;
                    } else {
                        observe([&](Impl& state) { (state.*Callback)(self, args...); });
                        return origin(self, args...);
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

    template <auto Method, auto Callback, Timing When>
    void hook(const char* name, const void* object, std::size_t slot) {
        if (!object) return;
        auto* target = (*reinterpret_cast<void* const* const*>(object))[slot];
        if (target && !attempted.contains(target)) {
            Signature<decltype(Method)>::template Detours<Callback, When>::install(*this, name, target);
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
        if (const auto error = ops.hook(target, detour, &origin.function, false); error != 0) {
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
    };
    struct View {
        ID3D12Resource* resource{};
        std::uint64_t identity{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        bool readOnly{};
    };
    struct Recording {
        CommandListSummary summary;
        PassSummary bindings;
        bool batchOpen{};
        bool closed{};
    };
    struct Swap {
        ID3D12CommandQueue* queue{};
        UINT width{}, height{};
        std::optional<UINT> backBuffer;
        std::int64_t lastPresent{};
        bool gameWindow{};
    };
    probe::HookOps ops{};
    probe::D3d12TopologyProbe::ErrorHandler onError;
    BridgeSettings settings;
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
    std::condition_variable_any queueSpace;
    std::deque<std::vector<lod::TileUpdate>> pending;
    std::size_t pendingCount{};
    CameraState camera;
    std::int64_t worldEpoch{}, frequency{};
    std::uint64_t resourceId{}, resourceGeneration{}, tileGeneration{}, spliceCount{}, errors{};
    std::atomic<std::int64_t> requestedEpoch{}, uploadedEpoch{};
    std::atomic_bool drawPermitted{};
    std::atomic<std::size_t> uploaded{};
    std::optional<RenderMode> lastMode;
    std::atomic_bool vanillaMode{};
    bool active{}, failed{};
    std::unique_ptr<GpuContext> gpu;

    void syncEpoch() {
        const auto epoch = requestedEpoch.load();
        if (worldEpoch == epoch) return;
        worldEpoch = epoch;
        ++tileGeneration;
        vanillaMode = false;
        pending.clear();
        pendingCount = 0;
        uploaded = 0;
        if (camera.worldEpoch != epoch) camera.inLevel = false;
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
        if (failed || epoch != worldEpoch || epoch != requestedEpoch) return false;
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
        tracking.store(false, std::memory_order_relaxed);
        pending.clear();
        pendingCount = 0;
        uploaded = 0;
        queueSpace.notify_all();
        try {
            if (onError) onError(message);
        } catch (...) {
        }
    }

    void deviceHooks(ID3D12Device* device) {
        hook<&ID3D12Device::CreateCommandQueue, &Impl::createdQueue, Timing::After>("CreateCommandQueue", device, 8);
        hook<&ID3D12Device::CreateCommandList, &Impl::createdList, Timing::After>("CreateCommandList", device, 12);
        hook<&ID3D12Device::CreateRenderTargetView, &Impl::createRtv, Timing::Before>("CreateRenderTargetView", device, 20);
        hook<&ID3D12Device::CreateDepthStencilView, &Impl::createDsv, Timing::Before>("CreateDepthStencilView", device, 21);
        hook<&ID3D12Device::CopyDescriptors, &Impl::copyDescriptors, Timing::Before>("CopyDescriptors", device, 23);
        hook<&ID3D12Device::CopyDescriptorsSimple, &Impl::copySimple, Timing::Before>("CopyDescriptorsSimple", device, 24);
        hook<&ID3D12Device::CreateCommittedResource, &Impl::committed, Timing::After>("CreateCommittedResource", device, 27);
        hook<&ID3D12Device::CreatePlacedResource, &Impl::placed, Timing::After>("CreatePlacedResource", device, 29);
        ComPtr<ID3D12Device4> device4;
        device->QueryInterface(IID_PPV_ARGS(&device4));
        hook<&ID3D12Device4::CreateCommandList1, &Impl::createdList1, Timing::After>(
            "CreateCommandList1", device4.Get(), 51);
    }

    void queueHooks(ID3D12CommandQueue* queue) {
        hook<&ID3D12CommandQueue::ExecuteCommandLists, nullptr, Timing::Execute>("ExecuteCommandLists", queue, 10);
    }

    void createdQueue(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID, void** out) {
        if (!desc || desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !out || !*out) return;
        ComPtr<ID3D12CommandQueue> queue;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&queue)))) queueHooks(queue.Get());
    }

    void registerList(D3D12_COMMAND_LIST_TYPE type, void** out) {
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT || !out || !*out) return;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list)))) return;
        ComPtr<ID3D12CommandList> base;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        list.As(&base);
        list.As(&list4);
        if (base && base.Get() != list.Get()) listAliases[base.Get()] = list.Get();
        if (list4 && list4.Get() != list.Get()) listAliases[list4.Get()] = list.Get();
        listAliases.erase(list.Get());
        recordings.erase(list.Get());

        using List = ID3D12GraphicsCommandList;
        hook<&List::Close, &Impl::close, Timing::HotAfter>("Close", list.Get(), 9);
        hook<&List::Reset, &Impl::reset, Timing::HotAfter>("Reset", list.Get(), 10);
        hook<&List::DrawInstanced, &Impl::draw, Timing::HotBefore>("DrawInstanced", list.Get(), 12);
        hook<&List::DrawIndexedInstanced, &Impl::drawIndexed, Timing::HotBefore>("DrawIndexedInstanced", list.Get(), 13);
        hook<&List::ResourceBarrier, &Impl::barriers, Timing::HotBefore>("ResourceBarrier", list.Get(), 26);
        hook<&List::OMSetRenderTargets, &Impl::bind, Timing::HotBefore>("OMSetRenderTargets", list.Get(), 46);
        hook<&List::ClearDepthStencilView, &Impl::clearDepth, Timing::HotBefore>("ClearDepthStencilView", list.Get(), 47);
        hook<&ID3D12GraphicsCommandList4::BeginRenderPass, &Impl::beginPass, Timing::HotBefore>(
            "BeginRenderPass", list4.Get(), 68);
        hook<&ID3D12GraphicsCommandList4::EndRenderPass, &Impl::endPass, Timing::HotBefore>(
            "EndRenderPass", list4.Get(), 69);
    }

    void createdList(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator*,
                     ID3D12PipelineState*, REFIID, void** out) {
        registerList(type, out);
    }

    void createdList1(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS, REFIID, void** out) {
        registerList(type, out);
    }

    Resource& remember(ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc) {
        std::uint64_t identity{};
        UINT size = sizeof(identity);
        const auto found = resources.find(resource);
        if (found != resources.end() &&
            SUCCEEDED(resource->GetPrivateData(kAttachmentIdentity, &size, &identity)) &&
            identity == found->second.identity) return found->second;
        if (resources.size() >= kMaxResources) throw std::runtime_error("LOD resource tracking capacity exceeded");
        identity = ++resourceId;
        check(resource->SetPrivateData(kAttachmentIdentity, sizeof(identity), &identity), "Tag LOD attachment");
        return resources.insert_or_assign(resource, Resource{desc, identity, AttachmentName::Other, nullptr, std::nullopt}).first->second;
    }

    void resourceCreated(const D3D12_RESOURCE_DESC* desc, void** out) {
        if (!desc || !out || !*out || !isAttachment(*desc)) return;
        ComPtr<ID3D12Resource> resource;
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
        remember(resource.Get(), *desc);
        hook<&ID3D12Object::SetName, &Impl::setName, Timing::After>("SetName", resource.Get(), 6);
    }

    void committed(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC* desc,
                   D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void** out) {
        resourceCreated(desc, out);
    }

    void placed(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC* desc,
                D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void** out) {
        resourceCreated(desc, out);
    }

    void setName(ID3D12Object* object, LPCWSTR name) {
        if (!name) return;
        const std::wstring_view label(name);
        auto kind = label == L"depthtex0" ? AttachmentName::Depthtex0 :
            label == L"arke final" ? AttachmentName::ArkeFinal : AttachmentName::Other;
        if (kind == AttachmentName::Other && !resources.contains(reinterpret_cast<ID3D12Resource*>(object))) return;
        ComPtr<ID3D12Resource> resource;
        if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource))) && isAttachment(resource->GetDesc())) {
            remember(resource.Get(), resource->GetDesc()).name = kind;
        }
    }

    void storeView(std::unordered_map<SIZE_T, View>& views, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                   ID3D12Resource* resource, bool supported, DXGI_FORMAT format, bool readOnly = false) {
        if (!supported || !resource || !isAttachment(resource->GetDesc())) {
            views.erase(handle.ptr);
            return;
        }
        if (views.size() >= kMaxDescriptors && !views.contains(handle.ptr)) {
            throw std::runtime_error("LOD descriptor tracking capacity exceeded");
        }
        const auto& record = remember(resource, resource->GetDesc());
        views.insert_or_assign(handle.ptr, View{resource, record.identity,
            format == DXGI_FORMAT_UNKNOWN ? record.desc.Format : format, readOnly});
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
        const auto step = device->GetDescriptorHandleIncrementSize(type);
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
                    const auto view = source->second;
                    if (views.size() >= kMaxDescriptors && !views.contains(target)) {
                        throw std::runtime_error("LOD descriptor tracking capacity exceeded");
                    }
                    views.insert_or_assign(target, view);
                }
            }
        }
    }

    void copySimple(ID3D12Device* device, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                    D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        copyDescriptors(device, 1, &dst, &n, 1, &src, &n, type);
    }

    const void* listKey(const void* list) const {
        const auto found = listAliases.find(list);
        return found == listAliases.end() ? list : found->second;
    }

    Recording& recording(const void* list) {
        if (recordings.size() >= 4096 && !recordings.contains(listKey(list))) {
            throw std::runtime_error("LOD command list tracking capacity exceeded");
        }
        return recordings[listKey(list)];
    }

    void reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator*, ID3D12PipelineState*) {
        auto& record = recording(list);
        record.summary.passes.clear();
        record.summary.endStates.clear();
        record.summary.complete = true;
        record.summary.suspendsRenderPass = record.summary.resumesRenderPass = false;
        record.bindings = {};
        record.batchOpen = record.closed = false;
    }

    void close(ID3D12GraphicsCommandList* list) { recording(list).closed = true; }

    Attachment attachment(const std::unordered_map<SIZE_T, View>& views, D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
        const auto view = views.find(handle.ptr);
        if (view == views.end()) return {};
        const auto found = resources.find(view->second.resource);
        if (found == resources.end() || found->second.identity != view->second.identity) return {};
        const auto& [desc, id, name, swap, index] = found->second;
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

    void bind(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
              BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
        auto& record = recording(list);
        record.batchOpen = false;
        auto& pass = record.bindings = {};
        pass.colorCount = std::min<UINT>(count, static_cast<UINT>(pass.colors.size()));
        UINT step{};
        if (contiguous && count > 1) {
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
        PassSummary event;
        event.depth = target;
        event.hasDepthBinding = true;
        event.clearDepth = depth;
        append(record, event);
        record.batchOpen = false;
    }

    void draw(ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT, UINT) {
        if (!count || !instances) return;
        auto& record = recording(list);
        if (!record.summary.complete || (!record.bindings.colorCount && !record.bindings.hasDepthBinding)) return;
        if (!record.batchOpen) {
            append(record, record.bindings);
            if (!record.summary.complete) return;
            record.batchOpen = true;
        }
        auto& draws = record.summary.passes.back().draws;
        if (draws != UINT_MAX) ++draws;
    }

    void drawIndexed(ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT, INT, UINT) {
        draw(list, count, instances, 0, 0);
    }

    void barriers(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
        for (UINT i = 0; i < count; ++i) {
            const auto& barrier = barriers[i];
            if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
            const auto& transition = barrier.Transition;
            const auto found = resources.find(transition.pResource);
            if (found == resources.end() || !trackedState(found->second.desc.Format)) continue;
            const auto& desc = found->second.desc;
            auto& state = recording(list).summary.endStates[found->second.identity];
            const bool whole = transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                (transition.Subresource == 0 && desc.MipLevels == 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
            if (whole && !(barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) {
                state = transition.StateAfter;
            } else {
                state.reset();
            }
        }
    }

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
        record.bindings = {};
        record.batchOpen = false;
    }

    void refreshSwap(Swap& swap, IDXGISwapChain* chain) {
        InternalScope scope;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(chain->GetDesc(&desc))) {
            swap.width = desc.BufferDesc.Width;
            swap.height = desc.BufferDesc.Height;
            DWORD pid{};
            if (desc.OutputWindow) GetWindowThreadProcessId(desc.OutputWindow, &pid);
            swap.gameWindow = pid == GetCurrentProcessId();
        }
        ComPtr<IDXGISwapChain1> chain1;
        DXGI_SWAP_CHAIN_DESC1 desc1{};
        if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain1))) && SUCCEEDED(chain1->GetDesc1(&desc1))) {
            swap.width = desc1.Width;
            swap.height = desc1.Height;
        }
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
        refreshSwap(swap, base.Get());
        ComPtr<IDXGISwapChain1> swap1;
        ComPtr<IDXGISwapChain3> swap3;
        base.As(&swap1);
        base.As(&swap3);
        swapAliases[chain] = base.Get();
        swapAliases[base.Get()] = base.Get();
        if (swap1) swapAliases[swap1.Get()] = base.Get();
        if (swap3) swapAliases[swap3.Get()] = base.Get();
        if (!mainSwap || swap.gameWindow) mainSwap = base.Get();

        auto hookSwap = [&](IDXGISwapChain* iface) {
            hook<&IDXGISwapChain::GetBuffer, &Impl::getBuffer, Timing::After>("GetBuffer", iface, 9);
            hook<&IDXGISwapChain::ResizeBuffers, nullptr, Timing::Resize>("ResizeBuffers", iface, 13);
        };
        hookSwap(base.Get());
        if (chain != base.Get()) hookSwap(chain);
        if (swap1 && swap1.Get() != base.Get() && swap1.Get() != chain) hookSwap(swap1.Get());
        if (swap3 && swap3.Get() != base.Get() && swap3.Get() != chain && swap3.Get() != swap1.Get()) hookSwap(swap3.Get());
        hook<&IDXGISwapChain3::ResizeBuffers1, nullptr, Timing::Resize>("ResizeBuffers1", swap3.Get(), 39);
        ComPtr<ID3D12Device> realDevice;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&realDevice)))) deviceHooks(realDevice.Get());
        queueHooks(queue.Get());
    }

    void createSwap(IDXGIFactory*, IUnknown* device, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** out) {
        if (out) registerSwap(device, *out);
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
        auto& rec = remember(resource.Get(), resource->GetDesc());
        rec.swap = swapPtr;
        rec.index = index;
        auto& swap = swaps.at(swapPtr);
        if (swap.width == 0) swap.width = static_cast<UINT>(rec.desc.Width);
        if (swap.height == 0) swap.height = rec.desc.Height;
    }

    template <class Fn, class Chain, class... Args>
    static HRESULT resize(Fn origin, Chain* chain, Args... args) {
        if (resizeDepth != 0) return origin(chain, args...);
        DepthScope depth(resizeDepth);
        std::unique_lock submitLock(submissionGate);
        {
            std::lock_guard lock(gate);
            if (auto* state = observer) {
                InternalScope scope;
                if (state->gpu) {
                    static_cast<void>(state->gpu->drain());
                }
                if (auto* swapPtr = state->canonicalSwap(chain)) {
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
        render::Matrix4 out{};
        out[0] = sceneProj[0];
        out[5] = sceneProj[5];
        const bool rh = sceneProj[11] < 0.0F;
        const float denom = std::max(lodFar - lodNear, 1.0F);
        if (rh) {
            out[10] = lodNear / denom;
            out[11] = -1.0F;
            out[14] = (lodFar * lodNear) / denom;
        } else {
            out[10] = -lodNear / denom;
            out[11] = 1.0F;
            out[14] = (lodFar * lodNear) / denom;
        }
        return out;
    }

    template <class Fn>
    static void execute(Fn origin, ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        if (executeDepth != 0 || !queue || !lists || count == 0) {
            origin(queue, count, lists);
            return;
        }
        DepthScope depth(executeDepth);
        std::unique_lock submitLock(submissionGate, std::try_to_lock);
        if (!submitLock) {
            origin(queue, count, lists);
            return;
        }

        std::optional<SplicePlan> plan;
        CameraState cam{};
        BridgeSettings cfg{};
        std::vector<lod::TileUpdate> toUpload;
        std::uint64_t resGen{};
        std::uint64_t curTileGen{};
        UINT swapW{}, swapH{};
        bool needClearTiles{};
        bool shouldSplice{};

        {
            std::lock_guard lock(gate);
            auto* state = observer;
            if (!state || !state->active || state->failed || !state->mainSwap) {
                origin(queue, count, lists);
                return;
            }
            state->syncEpoch();
            const auto swapIt = state->swaps.find(state->mainSwap);
            if (swapIt == state->swaps.end() || swapIt->second.queue != queue) {
                origin(queue, count, lists);
                return;
            }
            const auto qpcNow = now();
            const bool camFresh = state->camera.inLevel && state->camera.worldEpoch == state->worldEpoch &&
                state->frequency > 0 && (qpcNow - state->camera.qpc) < (state->frequency / 2);
            const bool hasGeometry = !state->pending.empty() || state->uploaded > 0;
            if (!camFresh || !hasGeometry) {
                origin(queue, count, lists);
                return;
            }

            // Refresh current backbuffer index safely before planning.
            {
                InternalScope scope;
                ComPtr<IDXGISwapChain3> swap3;
                if (SUCCEEDED(state->mainSwap->QueryInterface(IID_PPV_ARGS(&swap3)))) {
                    swapIt->second.backBuffer = swap3->GetCurrentBackBufferIndex();
                }
            }
            swapW = swapIt->second.width;
            swapH = swapIt->second.height;
            std::vector<const CommandListSummary*> summaries;
            summaries.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const auto it = state->recordings.find(state->listKey(lists[i]));
                summaries.push_back(it == state->recordings.end() ? nullptr : &it->second.summary);
            }
            const SubmissionSummary sub{summaries, state->mainSwap, swapIt->second.backBuffer};
            plan = planSplice(sub, swapW, swapH);
            if (!plan) {
                origin(queue, count, lists);
                return;
            }
            cam = state->camera;
            cfg = state->settings;
            resGen = state->resourceGeneration;
            curTileGen = state->tileGeneration;
            needClearTiles = state->gpu && state->gpu->tileGeneration != curTileGen;
            shouldSplice = true;
        }

        if (!shouldSplice || !plan) {
            origin(queue, count, lists);
            return;
        }

        ID3D12GraphicsCommandList* injectedList{};
        std::uint64_t nextFenceValue{};
        bool recordedOk = false;

        try {
            InternalScope scope;
            auto* state = observer;
            if (!state->gpu || state->gpu->queue.Get() != queue) {
                if (state->gpu) static_cast<void>(state->gpu->drain());
                state->gpu = std::make_unique<GpuContext>();
                state->gpu->initialize(queue, plan->mode);
                state->gpu->tileGeneration = curTileGen;
                needClearTiles = false;
            }
            auto& ctx = *state->gpu;
            const auto completed = ctx.fence->GetCompletedValue();
            if (completed == UINT64_MAX) {
                throw std::runtime_error("D3D12 device removed before LOD splice");
            }
            ctx.renderer->collectCompleted(completed);
            if (needClearTiles) {
                ctx.renderer->clearTiles();
                ctx.tileGeneration = curTileGen;
            }

            auto& slot = ctx.frames[ctx.nextFrame % kFrameSlots];
            if (slot.fence > completed) {
                origin(queue, count, lists);
                return;
            }
            {
                std::lock_guard lock(gate);
                if (state->requestedEpoch == cam.worldEpoch) {
                    std::size_t uploads{}, changes{};
                    while (!state->pending.empty()) {
                        auto& batch = state->pending.front();
                        const auto batchUploads = static_cast<std::size_t>(std::ranges::count_if(batch,
                            [](const auto& item) { return item.mesh.has_value(); }));
                        if (changes && (uploads + batchUploads > kUploadsPerFrame || changes + batch.size() > 256)) break;
                        uploads += batchUploads;
                        changes += batch.size();
                        state->pendingCount -= batch.size();
                        std::move(batch.begin(), batch.end(), std::back_inserter(toUpload));
                        state->pending.pop_front();
                    }
                    if (!toUpload.empty()) state->queueSpace.notify_all();
                }
            }

            nextFenceValue = ctx.lastExecuted + 1;
            check(slot.allocator->Reset(), "Reset LOD allocator");
            check(slot.list->Reset(slot.allocator.Get(), nullptr), "Reset LOD command list");
            auto* cmd = slot.list.Get();

            for (const auto& item : toUpload) {
                if (item.mesh) ctx.renderer->uploadTile(cmd, item.key, *item.mesh, nextFenceValue);
                else ctx.renderer->removeTile(item.key);
            }

            const auto tileCountNow = ctx.renderer->tileCount();
            if (tileCountNow > 0 && cam.drawLod && state->drawPermitted && state->requestedEpoch == cam.worldEpoch) {
                // Create non-owning host RTV view.
                D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
                rtvDesc.Format = plan->colorTarget.viewFormat;
                rtvDesc.ViewDimension = plan->colorTarget.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
                const auto rtvHandle = ctx.rtv->GetCPUDescriptorHandleForHeapStart();
                ctx.device->CreateRenderTargetView(plan->colorTarget.resource, &rtvDesc, rtvHandle);

                render::HostFrameAttachments att{};
                att.rtv = rtvHandle;
                att.rtvFormat = plan->colorTarget.viewFormat;
                att.resourceGeneration = resGen;
                att.submissionFence = nextFenceValue;
                att.hostSampleCount = plan->colorTarget.samples;
                att.hostSampleQuality = plan->colorTarget.sampleQuality;

                bool transitionedDepth = false;
                const auto srvStep = ctx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const auto srvBase = ctx.srv->GetCPUDescriptorHandleForHeapStart();
                if (plan->useHardwareDepthTest) {
                    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
                    dsvDesc.Format = plan->depthTarget.viewFormat;
                    dsvDesc.ViewDimension = plan->depthTarget.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
                    const auto dsvHandle = ctx.dsv->GetCPUDescriptorHandleForHeapStart();
                    ctx.device->CreateDepthStencilView(plan->depthTarget.resource, &dsvDesc, dsvHandle);
                    att.hostDsv = dsvHandle;
                    att.hostDsvFormat = plan->depthTarget.viewFormat;
                } else {
                    if ((plan->depthState & kPixelResource) == 0) {
                        const auto b = transition(plan->depthTarget.resource, plan->depthState, kPixelResource);
                        cmd->ResourceBarrier(1, &b);
                        transitionedDepth = true;
                    }
                    makeSrv(ctx.device.Get(), plan->depthTarget.resource, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, srvBase);
                    att.sceneDepthSrv = srvBase;
                    if (plan->optionalHostColor) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE colorSrv{srvBase.ptr + srvStep};
                        makeSrv(ctx.device.Get(), plan->optionalHostColor->resource, plan->optionalHostColor->viewFormat, colorSrv);
                        att.hostColorSrv = colorSrv;
                    }
                }

                render::FrameViewContext view{};
                view.view = cam.view;
                view.proj = cam.proj;
                view.invProj = cam.invProj;
                view.lodProjReverseZ = makeLodProjReverseZ(cam.proj, cfg.lodNear, cfg.lodFar);
                view.cameraPosDouble = cam.cameraPosDouble;
                view.viewport = {0.0F, 0.0F, static_cast<float>(swapW), static_cast<float>(swapH), 0.0F, 1.0F};
                view.fogColor = cam.fogColor;
                view.skyHorizonColor = cam.skyHorizonColor;
                view.fogStart = cam.liveRadiusBlocks > 0 ? std::max(64.0F, cam.renderDistance * 0.75F) * (cfg.lodFogStart / 280.0F) : cfg.lodFogStart;
                view.fogEnd = cam.liveRadiusBlocks > 0 ? std::max(std::max(cam.liveRadiusBlocks * 0.95F, view.fogStart + 512.0F) * (cfg.lodFogEnd / 2400.0F), view.fogStart + 64.0F) : cfg.lodFogEnd;
                view.sceneDepthClearValue = 1.0F;
                view.sceneDepthIsReverseZ = false;
                view.enableDepthCompare = true;
                view.clearDepthOnly = !plan->useHardwareDepthTest && cam.liveRadiusBlocks > 0.0F;
                view.depthEpsilon = 1.25F;
                view.rightHanded = cam.proj[11] < 0.0F;
                view.outputSrgbEncode = plan->outputSrgbEncode;
                view.useHostSkyFog = plan->optionalHostColor.has_value();
                view.flipHostTexturesY = (plan->mode == RenderMode::ArkeL1Composite);
                view.outputRadianceScale = (plan->mode == RenderMode::VanillaDeferredHdr) ? cfg.hdrRadianceScale : 1.0F;
                view.sunDirection = cam.sunDirection;
                view.skyLightScale = cam.skyLightScale;
                view.ambientLight = cam.ambientLight;

                ctx.renderer->recordLodPass(cmd, view, att);

                if (transitionedDepth) {
                    const auto b = transition(plan->depthTarget.resource, kPixelResource, plan->depthState);
                    cmd->ResourceBarrier(1, &b);
                }
            }

            check(cmd->Close(), "Close LOD command list");
            injectedList = cmd;
            slot.fence = nextFenceValue;
            ++ctx.nextFrame;
            ctx.lastExecuted = nextFenceValue;
            recordedOk = true;

            std::lock_guard lock(gate);
            state->uploaded = tileCountNow;
            state->uploadedEpoch = cam.worldEpoch;
            state->lastMode = plan->mode;
            state->vanillaMode = plan->mode == RenderMode::VanillaClassicDx12 || plan->mode == RenderMode::VanillaDeferredHdr;
            ++state->spliceCount;
        } catch (const std::exception& e) {
            std::lock_guard lock(gate);
            if (auto* state = observer) state->fail(e.what());
        } catch (...) {
            std::lock_guard lock(gate);
            if (auto* state = observer) state->fail("Unknown D3D12 render bridge error");
        }

        if (recordedOk && injectedList) {
            std::vector<ID3D12CommandList*> patched;
            patched.reserve(static_cast<std::size_t>(count) + 1);
            const auto split = std::min<std::size_t>(plan->insertBeforeIndex, count);
            patched.insert(patched.end(), lists, lists + split);
            patched.push_back(injectedList);
            patched.insert(patched.end(), lists + split, lists + count);
            origin(queue, static_cast<UINT>(patched.size()), patched.data());
            InternalScope scope;
            if (auto* state = observer; state && state->gpu && state->gpu->fence) {
                if (SUCCEEDED(queue->Signal(state->gpu->fence.Get(), nextFenceValue))) {
                    state->gpu->lastSignalled = nextFenceValue;
                }
            }
        } else {
            origin(queue, count, lists);
        }
    }

    inline static Origin d3d12CreateOrigin{};
    inline static Origin dxgiFactoryOrigin{};
    inline static Origin dxgiFactory1Origin{};
    inline static Origin dxgiFactory2Origin{};

    static HRESULT WINAPI detourD3D12Create(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out) {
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
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiFactoryOrigin.function);
        if (internal || exportDepth != 0) return fn(riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(riid, out);
        if (SUCCEEDED(hr)) onFactory(out);
        return hr;
    }
    static HRESULT WINAPI detourFactory1(REFIID riid, void** out) {
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiFactory1Origin.function);
        if (internal || exportDepth != 0) return fn(riid, out);
        DepthScope scope(exportDepth);
        const auto hr = fn(riid, out);
        if (SUCCEEDED(hr)) onFactory(out);
        return hr;
    }
    static HRESULT WINAPI detourFactory2(UINT flags, REFIID riid, void** out) {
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
    Impl::observer = &state;
    state.installBootstrap();
}

bool D3d12RenderBridge::stop() noexcept {
    auto& state = *impl_;
    std::unique_lock submitLock(Impl::submissionGate);
    {
        std::lock_guard lock(Impl::gate);
        if (Impl::observer == &state) {
            Impl::tracking.store(false, std::memory_order_release);
            state.active = false;
            Impl::observer = nullptr;
        }
        state.pending.clear();
        state.pendingCount = 0;
        state.queueSpace.notify_all();
        if (state.gpu) {
            Impl::InternalScope scope;
            static_cast<void>(state.gpu->drain());
            state.gpu.reset();
        }
    }
    submitLock.unlock();
    for (auto i = state.hooks.size(); i != 0; --i) {
        const auto& h = state.hooks[i - 1];
        if (state.ops.unhook(h.target, h.detour, true)) {
            h.origin->occupied = false;
            state.hooks.erase(state.hooks.begin() + static_cast<std::ptrdiff_t>(i - 1));
        }
    }
    const bool ok = state.hooks.empty();
    if (ok) {
        for (const auto mod : state.modules) FreeLibrary(mod);
        state.modules.clear();
        state.attempted.clear();
        state.resources.clear();
        state.rtvs.clear();
        state.dsvs.clear();
        state.recordings.clear();
        state.listAliases.clear();
        state.swaps.clear();
        state.swapAliases.clear();
        state.mainSwap = nullptr;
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
    std::lock_guard lock(Impl::gate);
    state.active = active && !state.failed;
    Impl::tracking.store(state.active, std::memory_order_release);
}

void D3d12RenderBridge::setWorldEpoch(std::int64_t epoch) noexcept {
    if (impl_->requestedEpoch.exchange(epoch) != epoch) impl_->drawPermitted = false;
}

void D3d12RenderBridge::suspendDrawing() noexcept { impl_->drawPermitted = false; }

void D3d12RenderBridge::publishCamera(const CameraState& camera) {
    auto& state = *impl_;
    if (camera.worldEpoch != state.requestedEpoch) return;
    if (!camera.inLevel || !camera.drawLod) state.drawPermitted = false;
    std::unique_lock lock(Impl::gate, std::try_to_lock);
    if (!lock) return;
    if (camera.worldEpoch == state.requestedEpoch) {
        state.camera = camera;
        state.drawPermitted = camera.inLevel && camera.drawLod;
    }
}

bool D3d12RenderBridge::enqueueTile(std::int64_t epoch, const lod::TileKey& key, lod::TileMesh mesh,
                                    std::stop_token stop) {
    auto& state = *impl_;
    std::unique_lock lock(Impl::gate);
    state.queueSpace.wait(lock, stop, [&] {
        state.syncEpoch();
        return state.failed || epoch != state.worldEpoch || state.pendingCount < kPendingTiles || state.pendingSingle(key);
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

bool D3d12RenderBridge::usingVanillaPipeline() const noexcept {
    return impl_->vanillaMode.load(std::memory_order_relaxed);
}

std::string D3d12RenderBridge::diagnostics() const {
    const auto& state = *impl_;
    std::lock_guard submitLock(Impl::submissionGate);
    std::lock_guard lock(Impl::gate);
    HRESULT removed = S_OK;
    if (state.gpu && state.gpu->device) {
        Impl::InternalScope scope;
        removed = state.gpu->device->GetDeviceRemovedReason();
    }
    return std::format(
        "active={} failed={} mode={} splices={} uploaded={} pending={} swaps={} res={} rtv={} dsv={} hooks={} errs={} devRemoved=0x{:08X}",
        state.active, state.failed, modeName(state.lastMode), state.spliceCount, uploadedTileCount(),
        state.pendingCount, state.swaps.size(), state.resources.size(), state.rtvs.size(),
        state.dsvs.size(), state.hooks.size(), state.errors, static_cast<UINT>(removed));
}

} // namespace horizon::rd::live
