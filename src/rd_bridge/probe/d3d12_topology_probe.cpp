#include "rd_bridge/probe/hook_activity.hpp"
#include "rd_bridge/probe/hook_filter.hpp"
#include "d3d12_topology_probe.hpp"
#include "d3d12_capture.hpp"

#include <Windows.h>
#include <TlHelp32.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace horizon::rd::probe {
namespace {

using namespace d3d12;
using Microsoft::WRL::ComPtr;
constexpr std::size_t kMaxTrackedResources = 32768;
constexpr std::size_t kMaxTrackedViews = 65536;
constexpr std::size_t kMaxSwapChains = 32;
constexpr std::size_t kMaxImplementations = 4;
constexpr char kNativeResolve[] = "EndRenderPassResolve";
constexpr int kAddressConflict = -1001;
constexpr int kImplementationLimit = -1002;

enum Phase { Idle, RecordingFrame1, RecordingFrame2 };
enum class Timing { Before, After, HotBefore, HotAfter, Factory, Present };

template <class T>
Address address(T* ptr) noexcept {
    return reinterpret_cast<Address>(ptr);
}

void* methodAddress(const void* instance, std::size_t slot) noexcept {
    return instance ? (*static_cast<void* const* const*>(instance))[slot] : nullptr;
}

Qpc now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

std::string utf8(const wchar_t* input, int length) {
    if (input == nullptr || length == 0) return {};
    const auto count = WideCharToMultiByte(CP_UTF8, 0, input, length, nullptr, 0, nullptr, nullptr);
    std::string result(count, '\0');
    if (count != 0) WideCharToMultiByte(CP_UTF8, 0, input, length, result.data(), count, nullptr, nullptr);
    return result;
}

std::vector<Module> moduleSnapshot() {
    struct Snapshot {
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~Snapshot() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    } snapshot;
    for (int attempt = 0; attempt < 3; ++attempt) {
        snapshot.handle = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snapshot.handle != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snapshot.handle == INVALID_HANDLE_VALUE) return {};
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::vector<Module> modules;
    if (Module32FirstW(snapshot.handle, &entry)) {
        do {
            const auto base = address(entry.modBaseAddr);
            modules.push_back({base, base + entry.modBaseSize, utf8(entry.szModule, static_cast<int>(wcslen(entry.szModule)))});
        } while (Module32NextW(snapshot.handle, &entry));
    }
    std::ranges::sort(modules, {}, &Module::base);
    return modules;
}

bool isAttachment(const D3D12_RESOURCE_DESC& desc) noexcept {
    return (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
}

struct TrackedResource {
    std::uint64_t id{};
    Resource info;
};

struct TrackedView {
    std::shared_ptr<TrackedResource> resource;
    DXGI_FORMAT format{};
};

struct TrackedSwapChain {
    IDXGISwapChain3* chain3{};
    SwapChain info;
    std::vector<std::shared_ptr<TrackedResource>> buffers;
    Address creator{};
    Qpc lastPresent{};
    bool gameWindow{};
};

struct PresentSample {
    Address swap{};
    std::optional<UINT> bufferIndex{};
    bool captureEligible{};
};

} // namespace

struct D3d12TopologyProbe::Impl {
    // The same gate serializes metadata, capture state and deferred installation. No origin call holds it.
    inline static std::mutex gate;
    inline static Impl* observer{};
    inline static std::atomic<int> phase{Idle};
    inline static std::atomic<std::uint64_t> presentSeen{};
    inline static std::atomic<std::int32_t> lastPresentHr{};
    inline static std::atomic<std::uint64_t> factorySwapSeen{};
    inline static thread_local unsigned presentDepth{};
    inline static thread_local unsigned factoryDepth{};
    inline static thread_local unsigned bootstrapDepth{};

    struct InstalledHook {
        void* target{};
        void* detour{};
        bool* occupied{};
    };
    struct OriginSlot {
        void* function;
        bool occupied;
    };
    struct HookPlanEntry {
        const char* name{};
        void* target{};
        void (*install)(Impl&, const HookPlanEntry&, bool){};
    };
    using HookPlan = std::vector<HookPlanEntry>;

    inline static OriginSlot d3d12CreateDeviceOrigin{};
    inline static OriginSlot dxgiCreateFactoryOrigin{};
    inline static OriginSlot dxgiCreateFactory1Origin{};
    inline static OriginSlot dxgiCreateFactory2Origin{};

    template <class F>
    struct Signature;

    template <class Result, class Interface, class... Args>
    struct Signature<Result(STDMETHODCALLTYPE Interface::*)(Args...)> {
        template <auto Method, auto Callback, Timing When>
        struct Hook {
            using Function = Result(STDMETHODCALLTYPE*)(Interface*, Args...);
            inline static std::array<OriginSlot, kMaxImplementations> origins{};
            inline static thread_local unsigned callDepth{};

            template <std::size_t Index>
            static Result STDMETHODCALLTYPE detour(Interface* self, Args... args) {
                horizon::rd::probe::HookActivity activity;
                const auto origin = reinterpret_cast<Function>(origins[Index].function);
                if constexpr (When == Timing::HotBefore || When == Timing::HotAfter) {
                    if (phase.load(std::memory_order_acquire) == Idle) return origin(self, args...);
                }
                if (!horizon::rd::probe::observeHook<Method, false>(isAttachment, args...)) return origin(self, args...);
                const auto caller = address(_ReturnAddress());
                if constexpr (When == Timing::Present) {
                    const auto flags = std::get<1>(std::tie(args...));
                    const bool outer = presentDepth++ == 0;
                    PresentSample sample;
                    if (outer && (flags & DXGI_PRESENT_TEST) == 0) {
                        observe([&](Impl& state) { sample = state.beforePresent(self); });
                    }
                    const auto result = origin(self, args...);
                    --presentDepth;
                    if (outer) {
                        presentSeen.fetch_add(1, std::memory_order_relaxed);
                        lastPresentHr.store(static_cast<std::int32_t>(result), std::memory_order_relaxed);
                    }
                    if (sample.swap && SUCCEEDED(result)) {
                        observe([&](Impl& state) { (state.*Callback)(sample, caller, now()); });
                    }
                    return result;
                } else {
                    // A wrapper can call a second hooked implementation of the same method.
                    auto& depth = When == Timing::Factory ? factoryDepth : callDepth;
                    if (depth != 0) return origin(self, args...);
                    struct CallScope {
                        unsigned& depth;
                        explicit CallScope(unsigned& depth) : depth(depth) { ++depth; }
                        ~CallScope() { --depth; }
                    } scope(depth);
                    if constexpr (When == Timing::After || When == Timing::HotAfter || When == Timing::Factory) {
                        const auto result = origin(self, args...);
                        if (SUCCEEDED(result)) {
                            observe([&](Impl& state) { (state.*Callback)(caller, self, args...); });
                        }
                        return result;
                    } else {
                        observe([&](Impl& state) { (state.*Callback)(caller, self, args...); });
                        return origin(self, args...);
                    }
                }
            }

            template <std::size_t... Indices>
            static constexpr auto detours(std::index_sequence<Indices...>) noexcept {
                return std::array<Function, kMaxImplementations>{&detour<Indices>...};
            }

            static void install(Impl& state, const HookPlanEntry& entry, bool suspend) {
                const auto empty = std::ranges::find(origins, false, &OriginSlot::occupied);
                if (empty == origins.end()) {
                    state.failedHook(entry.name, "implementation_limit", kImplementationLimit);
                    return;
                }
                constexpr auto functions = detours(std::make_index_sequence<kMaxImplementations>{});
                const auto index = static_cast<std::size_t>(empty - origins.begin());
                state.attach(entry, reinterpret_cast<void*>(functions[index]), *empty, suspend);
            }
        };
    };

    template <auto Method, auto Callback, Timing When>
    void plan(HookPlan& entries, const char* name, const void* object, std::size_t slot) {
        using Hook = Signature<decltype(Method)>::template Hook<Method, Callback, When>;
        auto* target = methodAddress(object, slot);
        if (target && !attempted.contains(target)) pinImplementation(target);
        entries.push_back({name, target, &Hook::install});
    }

    template <class Callback>
    static void observe(Callback&& callback) noexcept {
        std::lock_guard lock(gate);
        if (auto* state = observer) {
            try {
                callback(*state);
            } catch (...) {
                if (state->active) ++state->active->observationErrors;
                else ++state->idleObservationErrors;
            }
        }
    }

    HookOps ops{};
    ErrorHandler onError;
    std::vector<InstalledHook> installed;
    std::unordered_map<void*, std::string_view> attempted;
    std::vector<HMODULE> pinnedModules;
    std::map<std::string, HookStatus> status;
    std::condition_variable wake;
    bool running{};
    bool writing{};
    std::thread worker;
    std::unique_ptr<Capture> requested;
    std::unique_ptr<Capture> active;
    std::unique_ptr<Capture> completed;
    Address mainSwap{};
    std::uint64_t nextResourceId{};
    std::uint64_t metadataEvictions{};
    std::uint64_t idleObservationErrors{};
    std::unordered_map<Address, std::shared_ptr<TrackedResource>> resources;
    std::unordered_map<Address, TrackedView> rtvs;
    std::unordered_map<Address, TrackedView> dsvs;
    std::unordered_map<Address, TrackedSwapChain> swaps;
    std::unordered_map<Address, Address> swapAliases;

    void pinImplementation(void* target) {
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(target), &module)) return;
        if (std::ranges::find(pinnedModules, module) != pinnedModules.end()) {
            FreeLibrary(module);
            return;
        }
        try {
            pinnedModules.push_back(module);
        } catch (...) {
            FreeLibrary(module);
            throw;
        }
    }

    void failedHook(const char* name, const char* reason, int error) {
        auto& hook = status.at(name);
        hook.status = reason;
        hook.error = error;
    }

    void attach(const HookPlanEntry& entry, void* detour, OriginSlot& origin, bool suspend) {
        auto& hook = status.at(entry.name);
        // Reserve the tracking entry before the inline hook can expose the detour.
        installed.push_back({entry.target, detour, &origin.occupied});
        const auto result = ops.hook(entry.target, detour, &origin.function, suspend);
        if (result != 0) {
            installed.pop_back();
            failedHook(entry.name, "hook_failed", result);
            return;
        }
        origin.occupied = true;
        ++hook.installed;
        hook.error.reset();
        hook.status = "installed";
    }

    void install(const HookPlan& entries, bool suspend) {
        for (const auto& entry : entries) {
            status.try_emplace(entry.name);
            if (!entry.target) continue;
            const auto [site, first] = attempted.try_emplace(entry.target, entry.name);
            if (first) entry.install(*this, entry, suspend);
            else if (site->second != entry.name) failedHook(entry.name, "address_conflict", kAddressConflict);
        }
    }

    void report(std::string_view message) const noexcept {
        try {
            if (onError) onError(message);
        } catch (...) {
            // Keep the writer alive when the host logger fails.
        }
    }

    void run() {
        for (;;) {
            std::unique_ptr<Capture> job;
            {
                std::unique_lock lock(gate);
                wake.wait(lock, [&] { return completed || !running; });
                if (!completed) break;
                job = std::move(completed);
                writing = true;
            }
            try {
                writeCapture(*job);
            } catch (const std::exception& error) {
                report(error.what());
            } catch (...) {
                report("GPU capture write failed");
            }
            job.reset();
            std::lock_guard lock(gate);
            writing = false;
        }
    }

    template <class Map, class Value>
    void remember(Map& map, Address key, Value value, std::size_t capacity) {
        if (map.size() == capacity && !map.contains(key)) {
            map.erase(map.begin());
            ++metadataEvictions;
        }
        map.insert_or_assign(key, std::move(value));
    }

    std::shared_ptr<TrackedResource> track(ID3D12Resource* resource, Resource info) {
        info.ptr = address(resource);
        auto record = std::make_shared<TrackedResource>(TrackedResource{++nextResourceId, std::move(info)});
        remember(resources, record->info.ptr, record, kMaxTrackedResources);
        return record;
    }

    static std::shared_ptr<TrackedResource> findResource(const Impl& state, ID3D12Resource* resource) {
        const auto it = state.resources.find(address(resource));
        return it == state.resources.end() ? nullptr : it->second;
    }

    std::shared_ptr<TrackedResource> getResource(ID3D12Resource* resource) {
        if (resource == nullptr) return {};
        if (auto record = findResource(*this, resource)) return record;
        const auto desc = resource->GetDesc();
        return track(resource, {.desc = desc, .attachment = isAttachment(desc)});
    }

    ResourceRef touch(const std::shared_ptr<TrackedResource>& resource, Address fallback = 0) {
        if (!resource) return {fallback, 0};
        const ResourceRef ref{resource->info.ptr, resource->id};
        if (active && !active->resources.contains(ref.id)) {
            if (active->resources.size() == kMaxCaptureResources) ++active->truncatedRecords;
            else active->resources.emplace(ref.id, resource->info);
        }
        return ref;
    }

    void updateCaptured(const TrackedResource& resource) {
        if (active) {
            const auto it = active->resources.find(resource.id);
            if (it != active->resources.end()) it->second = resource.info;
        }
    }

    View getView(D3D12_CPU_DESCRIPTOR_HANDLE handle, bool depth) {
        const auto& views = depth ? dsvs : rtvs;
        const auto it = views.find(handle.ptr);
        if (it == views.end()) return {.handle = handle.ptr};
        return {handle.ptr, touch(it->second.resource), it->second.format, true};
    }

    void storeView(ID3D12Resource* resource, DXGI_FORMAT format, Address handle, bool depth) {
        auto record = getResource(resource);
        if (record) {
            record->info.attachment = true;
            updateCaptured(*record);
        }
        remember(depth ? dsvs : rtvs, handle, TrackedView{std::move(record), format}, kMaxTrackedViews);
    }

    void createdResource(Address caller, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initial,
                         const D3D12_CLEAR_VALUE* clear, void** result) {
        if (!desc || !result || !*result) return;
        ComPtr<ID3D12Resource> resource;
        if (FAILED(static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
        const auto actualDesc = resource->GetDesc();
        track(resource.Get(), {.desc = actualDesc, .creator = caller, .initialState = initial,
            .optimizedClear = clear ? std::optional(*clear) : std::nullopt, .attachment = isAttachment(actualDesc)});
        if (isAttachment(actualDesc)) {
            HookPlan entries;
            resourceHooks(entries, resource.Get());
            install(entries, true);
        }
    }

    void committed(Address caller, ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                   const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear,
                   REFIID, void** result) {
        createdResource(caller, desc, initial, clear, result);
    }

    void placed(Address caller, ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC* desc,
                D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear, REFIID, void** result) {
        createdResource(caller, desc, initial, clear, result);
    }

    void rtv(Address, ID3D12Device*, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
             D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        storeView(resource, desc ? desc->Format : (resource ? resource->GetDesc().Format : DXGI_FORMAT_UNKNOWN),
                  handle.ptr, false);
    }

    void dsv(Address, ID3D12Device*, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
             D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        storeView(resource, desc ? desc->Format : (resource ? resource->GetDesc().Format : DXGI_FORMAT_UNKNOWN),
                  handle.ptr, true);
    }

    void descriptorCopies(ID3D12Device* device, UINT dstCount, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                          const UINT* dstSizes, UINT srcCount, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                          const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
        auto& views = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? rtvs : dsvs;
        const auto known = descriptorSteps.find(device);
        const auto stride = known == descriptorSteps.end() ? device->GetDescriptorHandleIncrementSize(type) : known->second[type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV];
        UINT srcRange{}, dstRange{}, s{}, d{};
        std::size_t copied{};
        while (srcRange < srcCount && dstRange < dstCount && copied < kMaxTrackedViews) {
            if (s == (srcSizes ? srcSizes[srcRange] : 1)) {
                ++srcRange;
                s = 0;
                continue;
            }
            if (d == (dstSizes ? dstSizes[dstRange] : 1)) {
                ++dstRange;
                d = 0;
                continue;
            }
            const auto source = views.find(src[srcRange].ptr + static_cast<Address>(s++) * stride);
            const auto dest = dst[dstRange].ptr + static_cast<Address>(d++) * stride;
            if (source == views.end()) views.erase(dest);
            else remember(views, dest, source->second, kMaxTrackedViews);
            ++copied;
        }
        if (copied == kMaxTrackedViews) ++metadataEvictions;
    }

    void copyDescriptors(Address, ID3D12Device* device, UINT dstCount, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                         const UINT* dstSizes, UINT srcCount, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                         const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        descriptorCopies(device, dstCount, dst, dstSizes, srcCount, src, srcSizes, type);
    }

    void copyDescriptorsSimple(Address, ID3D12Device* device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                               D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        descriptorCopies(device, 1, &dst, &count, 1, &src, &count, type);
    }

    void setName(Address, ID3D12Object* object, LPCWSTR name) {
        ComPtr<ID3D12Resource> resource;
        if (FAILED(object->QueryInterface(IID_PPV_ARGS(&resource)))) return;
        const auto record = getResource(resource.Get());
        record->info.name = name ? utf8(name, static_cast<int>(wcsnlen(name, 256))) : std::string{};
        updateCaptured(*record);
    }

    Site site(Address caller) const noexcept { return {now(), active->moduleAt(caller)}; }

    void close(Address caller, ID3D12GraphicsCommandList* self) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at); record && !record->submitted) {
            record->list->closeQpc = at.qpc;
        }
    }

    void reset(Address caller, ID3D12GraphicsCommandList* self, ID3D12CommandAllocator*, ID3D12PipelineState*) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) {
            auto list = std::make_shared<List>();
            list->ptr = address(self);
            list->recordModule = at.module;
            list->resetQpc = at.qpc;
            *record = Recording{.list = std::move(list)};
        }
    }

    void bind(Address caller, ID3D12GraphicsCommandList* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
              BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
        if (!active) return;
        auto* record = active->recording(address(self), site(caller));
        if (!record || record->submitted) return;
        auto& bindings = record->bindings;
        bindings = {};
        bindings.count = std::min(count, static_cast<UINT>(bindings.rtvs.size()));
        UINT stride{};
        if (contiguous && bindings.count > 1) {
            auto known = listStrides.find(self);
            if (known != listStrides.end()) stride = known->second;
            else {
                ComPtr<ID3D12Device> device;
                if (SUCCEEDED(self->GetDevice(IID_PPV_ARGS(&device)))) {
                    stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                    if (listStrides.size() < 4096) listStrides[self] = stride;
                }
            }
            if (!stride) ++active->unknownRangeBindings;
        }
        for (UINT i = 0; handles && i < bindings.count; ++i) {
            if (!contiguous) bindings.rtvs[i] = getView(handles[i], false);
            else if (i == 0 || stride != 0) bindings.rtvs[i] = getView({handles[0].ptr + static_cast<Address>(i) * stride}, false);
        }
        if (depth) bindings.dsv = getView(*depth, true);
    }

    void addClear(Recording& record, Clear clear) {
        Bindings bindings;
        if (clear.isDepthStencil) bindings.dsv = clear.view;
        else {
            bindings.count = 1;
            bindings.rtvs[0] = clear.view;
        }
        auto* pass = active->pass(record, Kind::ClearOnly, clear.site, bindings);
        if (pass && active->detail(pass->clears.size())) pass->clears.push_back(std::move(clear));
    }

    void clearDepth(Address caller, ID3D12GraphicsCommandList* self, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                    D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT, const D3D12_RECT*) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) {
            addClear(*record, {at, getView(handle, true), true, static_cast<UINT>(flags), depth, stencil});
        }
    }

    void clearColor(Address caller, ID3D12GraphicsCommandList* self, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                    const FLOAT* color, UINT, const D3D12_RECT*) {
        if (!active || !color) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) {
            addClear(*record, {.site = at, .view = getView(handle, false), .color = {color[0], color[1], color[2], color[3]}});
        }
    }

    void draw(Address caller, ID3D12GraphicsCommandList* self, UINT count, UINT instances, UINT, UINT) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) active->draw(*record, at, false, count, instances);
    }

    void drawIndexed(Address caller, ID3D12GraphicsCommandList* self, UINT count, UINT instances, UINT, INT, UINT) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) active->draw(*record, at, true, count, instances);
    }

    void dispatch(Address caller, ID3D12GraphicsCommandList* self, UINT, UINT, UINT) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) {
            if (auto* pass = active->pass(*record, Kind::Compute, at, {})) {
                ++pass->dispatchCount;
                pass->countNativeCall(at.module, false, true);
            }
        }
    }

    void addCopy(Pass& pass, Site at, const char* op, ID3D12Resource* dst, ID3D12Resource* src,
                 DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN) {
        if (!active->detail(pass.copies.size())) return;
        pass.copies.push_back({at, op, touch(getResource(dst)), touch(getResource(src)), format});
    }

    void copy(Address caller, ID3D12GraphicsCommandList* self, const char* op, ID3D12Resource* dst,
              ID3D12Resource* src, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN) {
        if (!active) return;
        const auto at = site(caller);
        if (auto* record = active->recording(address(self), at)) {
            if (auto* pass = active->pass(*record, Kind::Copy, at, {})) addCopy(*pass, at, op, dst, src, format);
        }
    }

    void copyResource(Address caller, ID3D12GraphicsCommandList* self, ID3D12Resource* dst, ID3D12Resource* src) {
        copy(caller, self, "CopyResource", dst, src);
    }

    void copyTexture(Address caller, ID3D12GraphicsCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT, UINT, UINT,
                     const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX*) {
        copy(caller, self, "CopyTextureRegion", dst ? dst->pResource : nullptr, src ? src->pResource : nullptr);
    }

    void resolve(Address caller, ID3D12GraphicsCommandList* self, ID3D12Resource* dst, UINT, ID3D12Resource* src, UINT,
                 DXGI_FORMAT format) {
        copy(caller, self, "ResolveSubresource", dst, src, format);
    }

    void barriers(Address caller, ID3D12GraphicsCommandList* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
        if (!active || !barriers || count == 0) return;
        const auto at = site(caller);
        auto* record = active->recording(address(self), at);
        if (!record || record->list->closeQpc != 0 || record->submitted) return;
        auto& passes = record->list->passes;
        auto* pass = passes.empty() || record->breakPass ? nullptr : &passes.back();
        for (UINT i = 0; i < count; ++i) {
            const auto& input = barriers[i];
            Barrier barrier{.site = at, .type = input.Type, .flags = input.Flags};
            ID3D12Resource* resource{};
            ID3D12Resource* alias{};
            switch (input.Type) {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
                resource = input.Transition.pResource;
                barrier.before = input.Transition.StateBefore;
                barrier.after = input.Transition.StateAfter;
                barrier.subresource = input.Transition.Subresource;
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
                resource = input.Aliasing.pResourceAfter;
                alias = input.Aliasing.pResourceBefore;
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_UAV:
                resource = input.UAV.pResource;
                break;
            default: continue;
            }
            auto info = findResource(*this, resource);
            const auto aliasInfo = findResource(*this, alias);
            constexpr auto attachmentStates = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE |
                D3D12_RESOURCE_STATE_DEPTH_READ;
            const bool relevant = (info && info->info.attachment) || (aliasInfo && aliasInfo->info.attachment) ||
                ((barrier.before | barrier.after) & attachmentStates) != 0;
            if (!relevant && pass && pass->barriers.size() >= 8) {
                ++active->omittedNonAttachmentBarriers;
                continue;
            }
            if (!pass) pass = active->pass(*record, Kind::Copy, at, {});
            if (!pass || !active->detail(pass->barriers.size())) continue;
            if (!info) info = getResource(resource);
            barrier.resource = touch(info, address(resource));
            barrier.aliasBefore = touch(aliasInfo, address(alias));
            barrier.indexedDrawsBefore = pass->drawIndexedCount;
            barrier.instancedDrawsBefore = pass->drawInstancedCount;
            barrier.dispatchesBefore = pass->dispatchCount;
            pass->barriers.push_back(barrier);
            pass->lastQpc = at.qpc;
        }
    }

    void beginPass(Address caller, ID3D12GraphicsCommandList4* self, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt,
                   const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags) {
        if (!active) return;
        const auto at = site(caller);
        auto* record = active->recording(address(self), at);
        if (!record || record->submitted) return;
        record->breakPass = true;
        record->native = false;
        Bindings bindings;
        bindings.count = rt ? std::min(count, static_cast<UINT>(bindings.rtvs.size())) : 0;
        for (UINT i = 0; i < bindings.count; ++i) bindings.rtvs[i] = getView(rt[i].cpuDescriptor, false);
        if (ds) bindings.dsv = getView(ds->cpuDescriptor, true);
        auto* pass = active->pass(*record, Kind::RenderPass, at, bindings);
        if (!pass) return;
        record->native = true;
        pass->nativeFlags = flags;

        const auto readAccess = [&](const D3D12_RENDER_PASS_BEGINNING_ACCESS& begin,
                                    const D3D12_RENDER_PASS_ENDING_ACCESS& end, Clear clear) {
            if (begin.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR && active->detail(pass->clears.size())) {
                const auto& value = begin.Clear.ClearValue;
                if (clear.isDepthStencil) {
                    clear.depth = value.DepthStencil.Depth;
                    clear.stencil = value.DepthStencil.Stencil;
                } else {
                    std::copy_n(value.Color, clear.color.size(), clear.color.begin());
                }
                pass->clears.push_back(std::move(clear));
            }
            if (end.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
                addCopy(*pass, at, kNativeResolve, end.Resolve.pDstResource, end.Resolve.pSrcResource, end.Resolve.Format);
            }
            return Access{begin.Type, end.Type};
        };
        for (UINT i = 0; i < bindings.count; ++i) {
            pass->nativeRtvs[i] = readAccess(rt[i].BeginningAccess, rt[i].EndingAccess, {at, bindings.rtvs[i]});
        }
        if (ds) {
            pass->nativeDepthStencil = std::array{
                readAccess(ds->DepthBeginningAccess, ds->DepthEndingAccess, {at, *bindings.dsv, true, D3D12_CLEAR_FLAG_DEPTH}),
                readAccess(ds->StencilBeginningAccess, ds->StencilEndingAccess, {at, *bindings.dsv, true, D3D12_CLEAR_FLAG_STENCIL})};
        }
    }

    void endPass(Address caller, ID3D12GraphicsCommandList4* self) {
        if (!active) return;
        const auto at = site(caller);
        auto* record = active->recording(address(self), at);
        if (!record || !record->native || record->submitted) return;
        auto& pass = record->list->passes.back();
        pass.nativeEndQpc = pass.lastQpc = at.qpc;
        for (auto& copy : pass.copies) {
            if (copy.op == kNativeResolve) copy.site = at;
        }
        record->native = false;
        record->breakPass = true;
    }

    void execute(Address caller, ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        if (!active) return;
        auto& frame = active->frames[phase.load(std::memory_order_relaxed) == RecordingFrame1 ? 0 : 1];
        if (frame.submissions.size() == kMaxSubmissions) {
            ++active->truncatedRecords;
            return;
        }
        Submission submission{.site = site(caller), .threadId = GetCurrentThreadId(), .queue = address(queue),
            .queueType = queue->GetDesc().Type, .listCount = count};
        const auto retained = std::min<std::size_t>(count, kMaxSubmittedLists - active->submittedListCount);
        submission.lists.reserve(retained);
        for (std::size_t i = 0; i < retained; ++i) {
            const auto ptr = address(lists[i]);
            const auto it = active->recordings.find(ptr);
            std::shared_ptr<const List> list;
            if (it != active->recordings.end()) {
                // Submitted lists are immutable until Reset, even when we missed Close.
                it->second.submitted = true;
                list = it->second.list;
            }
            submission.lists.push_back({ptr, std::move(list)});
        }
        active->submittedListCount += retained;
        active->truncatedRecords += count - retained;
        frame.submissions.push_back(std::move(submission));
    }

    std::unordered_map<ID3D12Device*, std::array<UINT, 2>> descriptorSteps;
    std::unordered_map<ID3D12GraphicsCommandList*, UINT> listStrides;

    void deviceHooks(HookPlan& entries, ID3D12Device* device) {
        if (device) descriptorSteps[device] = {device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
                                               device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV)};
        plan<&ID3D12Device::CreateCommandQueue, &Impl::createdQueue, Timing::After>(entries, "CreateCommandQueue", device, 8);
        plan<&ID3D12Device::CreateCommandList, &Impl::createdList, Timing::After>(entries, "CreateCommandList", device, 12);
        plan<&ID3D12Device::CreateRenderTargetView, &Impl::rtv, Timing::Before>(entries, "CreateRenderTargetView", device, 20);
        plan<&ID3D12Device::CreateDepthStencilView, &Impl::dsv, Timing::Before>(entries, "CreateDepthStencilView", device, 21);
        plan<&ID3D12Device::CopyDescriptors, &Impl::copyDescriptors, Timing::Before>(entries, "CopyDescriptors", device, 23);
        plan<&ID3D12Device::CopyDescriptorsSimple, &Impl::copyDescriptorsSimple, Timing::Before>(entries, "CopyDescriptorsSimple", device, 24);
        plan<&ID3D12Device::CreateCommittedResource, &Impl::committed, Timing::After>(entries, "CreateCommittedResource", device, 27);
        plan<&ID3D12Device::CreatePlacedResource, &Impl::placed, Timing::After>(entries, "CreatePlacedResource", device, 29);
    }

    void queueHooks(HookPlan& entries, ID3D12CommandQueue* queue) {
        plan<&ID3D12CommandQueue::ExecuteCommandLists, &Impl::execute, Timing::HotBefore>(entries, "ExecuteCommandLists", queue, 10);
    }

    void listHooks(HookPlan& entries, ID3D12GraphicsCommandList* list) {
        using List = ID3D12GraphicsCommandList;
        plan<&List::Close, &Impl::close, Timing::HotAfter>(entries, "Close", list, 9);
        plan<&List::Reset, &Impl::reset, Timing::HotAfter>(entries, "Reset", list, 10);
        plan<&List::DrawInstanced, &Impl::draw, Timing::HotBefore>(entries, "DrawInstanced", list, 12);
        plan<&List::DrawIndexedInstanced, &Impl::drawIndexed, Timing::HotBefore>(entries, "DrawIndexedInstanced", list, 13);
        plan<&List::Dispatch, &Impl::dispatch, Timing::HotBefore>(entries, "Dispatch", list, 14);
        plan<&List::CopyTextureRegion, &Impl::copyTexture, Timing::HotBefore>(entries, "CopyTextureRegion", list, 16);
        plan<&List::CopyResource, &Impl::copyResource, Timing::HotBefore>(entries, "CopyResource", list, 17);
        plan<&List::ResolveSubresource, &Impl::resolve, Timing::HotBefore>(entries, "ResolveSubresource", list, 19);
        plan<&List::ResourceBarrier, &Impl::barriers, Timing::HotBefore>(entries, "ResourceBarrier", list, 26);
        plan<&List::OMSetRenderTargets, &Impl::bind, Timing::HotBefore>(entries, "OMSetRenderTargets", list, 46);
        plan<&List::ClearDepthStencilView, &Impl::clearDepth, Timing::HotBefore>(entries, "ClearDepthStencilView", list, 47);
        plan<&List::ClearRenderTargetView, &Impl::clearColor, Timing::HotBefore>(entries, "ClearRenderTargetView", list, 48);
        ComPtr<ID3D12GraphicsCommandList4> list4;
        if (list) list->QueryInterface(IID_PPV_ARGS(&list4));
        plan<&ID3D12GraphicsCommandList4::BeginRenderPass, &Impl::beginPass, Timing::HotBefore>(entries, "BeginRenderPass", list4.Get(), 68);
        plan<&ID3D12GraphicsCommandList4::EndRenderPass, &Impl::endPass, Timing::HotBefore>(entries, "EndRenderPass", list4.Get(), 69);
    }

    void resourceHooks(HookPlan& entries, ID3D12Resource* resource) {
        plan<&ID3D12Object::SetName, &Impl::setName, Timing::After>(entries, "SetName", resource, 6);
    }

    void createdQueue(Address, ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void** result) {
        if (!result || !*result) return;
        ComPtr<ID3D12CommandQueue> queue;
        if (SUCCEEDED(static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&queue)))) {
            HookPlan entries;
            queueHooks(entries, queue.Get());
            install(entries, true);
        }
    }

    void createdList(Address caller, ID3D12Device* device, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                     ID3D12PipelineState*, REFIID, void** result) {
        if (!result || !*result) return;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (SUCCEEDED(static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&list)))) {
            HookPlan entries;
            if (listStrides.size() < 4096 || listStrides.contains(list.Get()))
                listStrides[list.Get()] = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            listHooks(entries, list.Get());
            install(entries, true);
            if (active) {
                // The returned list is already open. This captures its first recording.
                const auto at = site(caller);
                if (auto* record = active->recording(address(list.Get()), at)) {
                    auto opened = std::make_shared<List>();
                    opened->ptr = address(list.Get());
                    opened->recordModule = at.module;
                    opened->createQpc = at.qpc;
                    *record = Recording{.list = std::move(opened)};
                }
            }
        }
    }

    void refreshSwap(TrackedSwapChain& swap, IDXGISwapChain* chain) {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(chain->GetDesc(&desc))) {
            swap.info.width = desc.BufferDesc.Width;
            swap.info.height = desc.BufferDesc.Height;
            swap.info.format = desc.BufferDesc.Format;
            swap.buffers.resize(std::min<UINT>(desc.BufferCount, DXGI_MAX_SWAP_CHAIN_BUFFERS));
            DWORD process{};
            if (desc.OutputWindow) GetWindowThreadProcessId(desc.OutputWindow, &process);
            swap.gameWindow = process == GetCurrentProcessId();
        }
        ComPtr<IDXGISwapChain1> chain1;
        DXGI_SWAP_CHAIN_DESC1 desc1{};
        if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain1))) && SUCCEEDED(chain1->GetDesc1(&desc1))) {
            swap.info.width = desc1.Width;
            swap.info.height = desc1.Height;
            swap.info.format = desc1.Format;
            swap.buffers.resize(std::min<UINT>(desc1.BufferCount, DXGI_MAX_SWAP_CHAIN_BUFFERS));
        }
    }

    void registerSwap(Address caller, IUnknown* device, IDXGISwapChain* chain) {
        factorySwapSeen.fetch_add(1, std::memory_order_relaxed);
        ComPtr<ID3D12CommandQueue> queue;
        if (!chain || !device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) ||
            queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;

        ComPtr<IDXGISwapChain> base;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&base)))) return;
        const auto ptr = address(base.Get());
        if (!swaps.contains(ptr) && swaps.size() == kMaxSwapChains) {
            ++metadataEvictions;
            return;
        }
        // Successful top-level creation replaces metadata for a reused COM address.
        std::erase_if(swapAliases, [ptr](const auto& alias) { return alias.second == ptr; });
        auto& swap = swaps.insert_or_assign(ptr, TrackedSwapChain{}).first->second;
        swap.info.ptr = ptr;
        swap.info.queue = address(queue.Get());
        swap.creator = caller;
        refreshSwap(swap, base.Get());
        ComPtr<IDXGISwapChain1> swap1;
        base.As(&swap1);
        ComPtr<IDXGISwapChain3> swap3;
        base.As(&swap3);
        swap.chain3 = swap3.Get();
        swapAliases[address(chain)] = ptr;
        swapAliases[ptr] = ptr;
        if (swap1) swapAliases[address(swap1.Get())] = ptr;
        if (swap3) swapAliases[address(swap3.Get())] = ptr;

        HookPlan entries;
        const auto baseHooks = [&](IDXGISwapChain* iface) {
            plan<&IDXGISwapChain::Present, &Impl::present, Timing::Present>(entries, "Present", iface, 8);
            plan<&IDXGISwapChain::GetBuffer, &Impl::getBuffer, Timing::After>(entries, "GetBuffer", iface, 9);
            plan<&IDXGISwapChain::ResizeBuffers, &Impl::resize, Timing::After>(entries, "ResizeBuffers", iface, 13);
        };
        baseHooks(base.Get());
        if (chain != base.Get()) baseHooks(chain);
        if (swap1 && swap1.Get() != base.Get() && swap1.Get() != chain) baseHooks(swap1.Get());
        if (swap3 && swap3.Get() != base.Get() && swap3.Get() != chain && swap3.Get() != swap1.Get()) baseHooks(swap3.Get());
        plan<&IDXGISwapChain1::Present1, &Impl::present1, Timing::Present>(entries, "Present1", swap1.Get(), 22);
        if (swap3 && swap3.Get() != swap1.Get()) {
            plan<&IDXGISwapChain1::Present1, &Impl::present1, Timing::Present>(entries, "Present1", swap3.Get(), 22);
        }
        plan<&IDXGISwapChain3::ResizeBuffers1, &Impl::resize1, Timing::After>(entries, "ResizeBuffers1", swap3.Get(), 39);
        ComPtr<ID3D12Device> realDevice;
        queue->GetDevice(IID_PPV_ARGS(&realDevice));
        deviceHooks(entries, realDevice.Get());
        queueHooks(entries, queue.Get());
        install(entries, true);
    }

    void createSwap(Address caller, IDXGIFactory*, IUnknown* device, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** result) {
        if (result) registerSwap(caller, device, *result);
    }

    void createSwapHwnd(Address caller, IDXGIFactory2*, IUnknown* device, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1** result) {
        if (result) registerSwap(caller, device, *result);
    }

    void createSwapCore(Address caller, IDXGIFactory2*, IUnknown* device, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                        IDXGIOutput*, IDXGISwapChain1** result) {
        if (result) registerSwap(caller, device, *result);
    }

    void createSwapComposition(Address caller, IDXGIFactory2*, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1*,
                               IDXGIOutput*, IDXGISwapChain1** result) {
        if (result) registerSwap(caller, device, *result);
    }

    TrackedSwapChain* findSwap(const void* ptr) {
        const auto alias = swapAliases.find(address(ptr));
        if (alias == swapAliases.end()) return nullptr;
        const auto swap = swaps.find(alias->second);
        return swap == swaps.end() ? nullptr : &swap->second;
    }

    void getBuffer(Address, IDXGISwapChain* chain, UINT index, REFIID, void** result) {
        auto* swap = findSwap(chain);
        if (!swap || index >= swap->buffers.size() || !result || !*result) return;
        if (swap->buffers[index] && swap->buffers[index]->info.ptr == address(*result)) return;
        ComPtr<ID3D12Resource> resource;
        if (FAILED(static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
        if (swap->buffers[index] && swap->buffers[index]->info.ptr == address(resource.Get())) return;
        const auto desc = resource->GetDesc();
        auto record = track(resource.Get(), {.desc = desc, .creator = swap->creator, .swapChain = swap->info.ptr,
            .bufferIndex = index, .attachment = true});
        swap->buffers[index] = std::move(record);
        if (swap->info.width == 0) swap->info.width = static_cast<UINT>(desc.Width);
        if (swap->info.height == 0) swap->info.height = desc.Height;
        HookPlan entries;
        resourceHooks(entries, resource.Get());
        install(entries, true);
    }

    void resizeSwap(IDXGISwapChain* chain) {
        auto* swap = findSwap(chain);
        if (!swap) return;
        for (const auto& buffer : swap->buffers) {
            if (buffer) {
                const auto it = resources.find(buffer->info.ptr);
                if (it != resources.end() && it->second == buffer) resources.erase(it);
            }
        }
        swap->buffers.clear();
        refreshSwap(*swap, chain);
    }

    void resize(Address, IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT) {
        resizeSwap(chain);
    }

    void resize1(Address, IDXGISwapChain3* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*) {
        resizeSwap(chain);
    }

    PresentSample beforePresent(IDXGISwapChain* chain) {
        const auto* swap = findSwap(chain);
        if (!swap) return {};
        PresentSample sample{.swap = swap->info.ptr,
            .captureEligible = requested != nullptr || (active && swap->info.ptr == mainSwap)};
        if (sample.captureEligible && swap->chain3) {
            if (swap->chain3 == chain) sample.bufferIndex = swap->chain3->GetCurrentBackBufferIndex();
            else {
                // A wrapper can return a separate COM tear-off. Pin it for this call.
                ComPtr<IDXGISwapChain3> current;
                if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&current)))) sample.bufferIndex = current->GetCurrentBackBufferIndex();
            }
        }
        return sample;
    }

    Address selectSwap(Qpc qpc) const {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        Address best{};
        std::tuple<bool, std::uint64_t, Qpc> score{};
        for (const auto& [ptr, swap] : swaps) {
            if (!swap.lastPresent || qpc - swap.lastPresent > frequency.QuadPart / 2) continue;
            const auto candidate = std::tuple{swap.gameWindow,
                static_cast<std::uint64_t>(swap.info.width) * swap.info.height, swap.lastPresent};
            if (candidate > score) {
                score = candidate;
                best = ptr;
            }
        }
        return best;
    }

    void snapshotSwaps() {
        active->swapChains.clear();
        for (const auto& [ptr, swap] : swaps) {
            auto info = swap.info;
            info.buffers.reserve(swap.buffers.size());
            for (const auto& buffer : swap.buffers) info.buffers.push_back(touch(buffer));
            active->swapChains.push_back(std::move(info));
        }
        std::ranges::sort(active->swapChains, {}, &SwapChain::ptr);
    }

    void boundary(PresentSample sample, Address caller, Qpc qpc, const char* method) {
        swaps.at(sample.swap).lastPresent = qpc;
        const auto current = phase.load(std::memory_order_relaxed);
        if (current == Idle) {
            if (!sample.captureEligible || !requested || selectSwap(qpc) != sample.swap) return;
            auto modules = moduleSnapshot();
            active = std::move(requested);
            active->modules = std::move(modules);
            active->observationErrors = std::exchange(idleObservationErrors, 0);
            active->observationErrors += active->modules.empty();
            mainSwap = sample.swap;
            phase.store(RecordingFrame1, std::memory_order_release);
        } else if (sample.swap != mainSwap) {
            return;
        }

        const Present at{{qpc, active->moduleAt(caller)}, sample.swap, sample.bufferIndex, method};
        if (current == Idle) {
            active->frames[0].start = at;
            snapshotSwaps();
        } else if (current == RecordingFrame1) {
            active->frames[0].end = active->frames[1].start = at;
            phase.store(RecordingFrame2, std::memory_order_release);
        } else {
            active->frames[1].end = at;
            // Gather metadata before detaching the whole capture. Even allocation failures leave a usable capture.
            try {
                snapshotSwaps();
                active->hooks = status;
            } catch (...) {
                ++active->observationErrors;
            }
            active->metadataEvictions = metadataEvictions;
            completed = std::move(active);
            phase.store(Idle, std::memory_order_release);
            wake.notify_one();
        }
    }

    void present(PresentSample sample, Address caller, Qpc qpc) { boundary(sample, caller, qpc, "Present"); }
    void present1(PresentSample sample, Address caller, Qpc qpc) { boundary(sample, caller, qpc, "Present1"); }

    static HRESULT WINAPI detourD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** deviceOut) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(d3d12CreateDeviceOrigin.function);
        if (bootstrapDepth != 0) return fn(adapter, level, riid, deviceOut);
        struct Scope { ~Scope() { --bootstrapDepth; } } scope;
        ++bootstrapDepth;
        const auto hr = fn(adapter, level, riid, deviceOut);
        if (SUCCEEDED(hr) && deviceOut && *deviceOut) {
            ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(static_cast<IUnknown*>(*deviceOut)->QueryInterface(IID_PPV_ARGS(&dev)))) {
                observe([&](Impl& state) {
                    HookPlan entries;
                    state.deviceHooks(entries, dev.Get());
                    state.install(entries, true);
                });
            }
        }
        return hr;
    }

    static void onFactoryReturned(void** factoryOut) {
        if (!factoryOut || !*factoryOut) return;
        ComPtr<IDXGIFactory> base;
        if (FAILED(static_cast<IUnknown*>(*factoryOut)->QueryInterface(IID_PPV_ARGS(&base)))) return;
        ComPtr<IDXGIFactory2> f2;
        base.As(&f2);
        observe([&](Impl& state) {
            HookPlan entries;
            state.plan<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>(entries, "CreateSwapChain", base.Get(), 10);
            if (f2) {
                if (f2.Get() != base.Get()) {
                    state.plan<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>(entries, "CreateSwapChain", f2.Get(), 10);
                }
                state.plan<&IDXGIFactory2::CreateSwapChainForHwnd, &Impl::createSwapHwnd, Timing::Factory>(entries, "CreateSwapChainForHwnd", f2.Get(), 15);
                state.plan<&IDXGIFactory2::CreateSwapChainForCoreWindow, &Impl::createSwapCore, Timing::Factory>(entries, "CreateSwapChainForCoreWindow", f2.Get(), 16);
                state.plan<&IDXGIFactory2::CreateSwapChainForComposition, &Impl::createSwapComposition, Timing::Factory>(entries, "CreateSwapChainForComposition", f2.Get(), 24);
            }
            state.install(entries, true);
        });
    }

    static HRESULT WINAPI detourCreateDXGIFactory(REFIID riid, void** factoryOut) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiCreateFactoryOrigin.function);
        if (bootstrapDepth != 0) return fn(riid, factoryOut);
        struct Scope { ~Scope() { --bootstrapDepth; } } scope;
        ++bootstrapDepth;
        const auto hr = fn(riid, factoryOut);
        if (SUCCEEDED(hr)) onFactoryReturned(factoryOut);
        return hr;
    }

    static HRESULT WINAPI detourCreateDXGIFactory1(REFIID riid, void** factoryOut) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiCreateFactory1Origin.function);
        if (bootstrapDepth != 0) return fn(riid, factoryOut);
        struct Scope { ~Scope() { --bootstrapDepth; } } scope;
        ++bootstrapDepth;
        const auto hr = fn(riid, factoryOut);
        if (SUCCEEDED(hr)) onFactoryReturned(factoryOut);
        return hr;
    }

    static HRESULT WINAPI detourCreateDXGIFactory2(UINT flags, REFIID riid, void** factoryOut) {
        horizon::rd::probe::HookActivity activity;
        using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        const auto fn = reinterpret_cast<Fn>(dxgiCreateFactory2Origin.function);
        if (bootstrapDepth != 0) return fn(flags, riid, factoryOut);
        struct Scope { ~Scope() { --bootstrapDepth; } } scope;
        ++bootstrapDepth;
        const auto hr = fn(flags, riid, factoryOut);
        if (SUCCEEDED(hr)) onFactoryReturned(factoryOut);
        return hr;
    }

    HookPlan discover() {
        HookPlan entries;
        auto addExport = [&](const char* name, const wchar_t* dllName, const char* procName,
                             void (*installer)(Impl&, const HookPlanEntry&, bool)) {
            HMODULE mod = GetModuleHandleW(dllName);
            if (!mod) mod = LoadLibraryW(dllName);
            void* target = mod ? reinterpret_cast<void*>(GetProcAddress(mod, procName)) : nullptr;
            if (target && !attempted.contains(target)) pinImplementation(target);
            entries.push_back({name, target, installer});
        };
        addExport("D3D12CreateDevice", L"d3d12.dll", "D3D12CreateDevice",
            [](Impl& st, const HookPlanEntry& e, bool susp) {
                if (!d3d12CreateDeviceOrigin.occupied) st.attach(e, reinterpret_cast<void*>(&detourD3D12CreateDevice), d3d12CreateDeviceOrigin, susp);
            });
        addExport("CreateDXGIFactory", L"dxgi.dll", "CreateDXGIFactory",
            [](Impl& st, const HookPlanEntry& e, bool susp) {
                if (!dxgiCreateFactoryOrigin.occupied) st.attach(e, reinterpret_cast<void*>(&detourCreateDXGIFactory), dxgiCreateFactoryOrigin, susp);
            });
        addExport("CreateDXGIFactory1", L"dxgi.dll", "CreateDXGIFactory1",
            [](Impl& st, const HookPlanEntry& e, bool susp) {
                if (!dxgiCreateFactory1Origin.occupied) st.attach(e, reinterpret_cast<void*>(&detourCreateDXGIFactory1), dxgiCreateFactory1Origin, susp);
            });
        addExport("CreateDXGIFactory2", L"dxgi.dll", "CreateDXGIFactory2",
            [](Impl& st, const HookPlanEntry& e, bool susp) {
                if (!dxgiCreateFactory2Origin.occupied) st.attach(e, reinterpret_cast<void*>(&detourCreateDXGIFactory2), dxgiCreateFactory2Origin, susp);
            });

        auto planFactory = [&](const ComPtr<IDXGIFactory2>& factory) {
            if (!factory) return;
            ComPtr<IDXGIFactory> baseFactory;
            factory.As(&baseFactory);
            plan<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>(entries, "CreateSwapChain", baseFactory.Get(), 10);
            if (factory.Get() != baseFactory.Get()) {
                plan<&IDXGIFactory::CreateSwapChain, &Impl::createSwap, Timing::Factory>(entries, "CreateSwapChain", factory.Get(), 10);
            }
            plan<&IDXGIFactory2::CreateSwapChainForHwnd, &Impl::createSwapHwnd, Timing::Factory>(entries, "CreateSwapChainForHwnd", factory.Get(), 15);
            plan<&IDXGIFactory2::CreateSwapChainForCoreWindow, &Impl::createSwapCore, Timing::Factory>(entries, "CreateSwapChainForCoreWindow", factory.Get(), 16);
            plan<&IDXGIFactory2::CreateSwapChainForComposition, &Impl::createSwapComposition, Timing::Factory>(entries, "CreateSwapChainForComposition", factory.Get(), 24);
        };
        ComPtr<IDXGIFactory2> factory1;
        CreateDXGIFactory1(IID_PPV_ARGS(&factory1));
        planFactory(factory1);
        ComPtr<IDXGIFactory2> factory2;
        CreateDXGIFactory2(0, IID_PPV_ARGS(&factory2));
        planFactory(factory2);

        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Resource> resource;
        const auto deviceResult = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (SUCCEEDED(deviceResult)) {
            const D3D12_COMMAND_QUEUE_DESC queueDesc{};
            device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue));
            if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))) {
                device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
            }
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&resource));
        }
        deviceHooks(entries, device.Get());
        queueHooks(entries, queue.Get());
        listHooks(entries, list.Get());
        resourceHooks(entries, resource.Get());
        // Populate the status map even if no real swap chain has arrived.
        for (const auto* name : {"Present", "Present1", "GetBuffer", "ResizeBuffers", "ResizeBuffers1"}) status.try_emplace(name);
        if (FAILED(deviceResult)) {
            status.try_emplace("SetName");
            failedHook("SetName", "headless_device_unavailable", static_cast<int>(deviceResult));
        }
        // All temporary COM objects are released before the caller installs the plan.
        return entries;
    }
};

D3d12TopologyProbe::D3d12TopologyProbe() : impl_(std::make_unique<Impl>()) {}
D3d12TopologyProbe::~D3d12TopologyProbe() { static_cast<void>(stop()); }

void D3d12TopologyProbe::start(HookOps ops, ErrorHandler onError) {
    if (!ops.hook || !ops.unhook) throw std::invalid_argument("D3D12 topology probe requires inline hook operations");
    auto& state = *impl_;
    if (state.running) return;
    auto plan = state.discover();
    std::lock_guard lock(Impl::gate);
    if (Impl::observer || !state.installed.empty()) throw std::logic_error("A D3D12 topology probe is already installed");
    state.ops = ops;
    state.onError = std::move(onError);
    state.worker = std::thread([&state] { state.run(); });
    state.running = true;
    Impl::observer = &state;
    state.install(plan, true);
}

bool D3d12TopologyProbe::stop() noexcept {
    auto& state = *impl_;
    {
        std::lock_guard lock(Impl::gate);
        if (Impl::observer == &state) {
            Impl::phase.store(Idle, std::memory_order_release);
            Impl::observer = nullptr;
        }
        state.running = false;
    }
    state.wake.notify_one();
    if (state.worker.joinable()) state.worker.join();
    // Never pause threads from inside the observer lock.
    const auto detach = [](void* context) {
        auto& st = *static_cast<Impl*>(context);
        for (auto i = st.installed.size(); i != 0; --i) {
            const auto& hook = st.installed[i - 1];
            if (st.ops.unhook(hook.target, hook.detour, st.ops.detachWhenIdle == nullptr)) {
                // An in-flight detour may still have to read its forwarding address.
                *hook.occupied = false;
                st.installed.erase(st.installed.begin() + static_cast<std::ptrdiff_t>(i - 1));
            }
        }
    };
    if (!state.installed.empty()) {
        if (state.ops.detachWhenIdle) {
            if (!state.ops.detachWhenIdle(&state,detach)) return false;
        } else {
            if (horizon::rd::probe::HookActivity::active.load()) return false;
            detach(&state);
        }
    }
    state.requested.reset();
    state.active.reset();
    if (!state.installed.empty()) {
        state.report("GPU probe could not remove every inline hook");
        return false;
    }
    for (const auto module : state.pinnedModules) FreeLibrary(module);
    state.pinnedModules.clear();
    state.attempted.clear();
    state.status.clear();
    state.descriptorSteps.clear();
    state.listStrides.clear();
    state.resources.clear();
    state.rtvs.clear();
    state.dsvs.clear();
    state.swaps.clear();
    state.swapAliases.clear();
    state.nextResourceId = state.metadataEvictions = state.idleObservationErrors = 0;
    return true;
}

bool D3d12TopologyProbe::readyForCapture() const {
    const auto& state = *impl_;
    std::unique_lock lock(Impl::gate, std::try_to_lock);
    return lock && state.running && !state.requested && !state.active && !state.completed && !state.writing;
}

bool D3d12TopologyProbe::requestCapture(std::string_view captureId, const std::filesystem::path& directory) {
    auto& state = *impl_;
    std::unique_lock lock(Impl::gate, std::try_to_lock);
    if (!lock || !state.running || state.requested || state.active || state.completed || state.writing) return false;
    auto job = std::make_unique<Capture>();
    job->id = captureId;
    job->directory = directory;
    state.requested = std::move(job);
    return true;
}

std::string D3d12TopologyProbe::diagnostics() const {
    const auto& state = *impl_;
    std::lock_guard lock(Impl::gate);
    std::string out = "phase=" + std::to_string(Impl::phase.load(std::memory_order_relaxed)) +
        " factorySwaps=" + std::to_string(Impl::factorySwapSeen.load(std::memory_order_relaxed)) +
        " swaps=" + std::to_string(state.swaps.size()) +
        " presents=" + std::to_string(Impl::presentSeen.load(std::memory_order_relaxed)) +
        " lastHr=" + std::to_string(Impl::lastPresentHr.load(std::memory_order_relaxed)) +
        " res=" + std::to_string(state.resources.size()) +
        " rtv=" + std::to_string(state.rtvs.size()) +
        " dsv=" + std::to_string(state.dsvs.size()) +
        " errs=" + std::to_string(state.idleObservationErrors) +
        " hooks=[";
    bool first = true;
    for (const auto& [name, st] : state.status) {
        if (!first) out += ", ";
        first = false;
        out += name + ":" + st.status + "(" + std::to_string(st.installed);
        if (st.error) out += "/e=" + std::to_string(*st.error);
        out += ")";
    }
    out += "]";
    return out;
}

} // namespace horizon::rd::probe
