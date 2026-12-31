// Host simulation: run the bridge's registered callbacks on real COM objects.
// No driver draw/submit work is timed, and no process code or vtables are patched.
#pragma once

#include "rd_bridge/live/bridge_test_access.hpp"
#include "rd_bridge/probe/hook_activity.hpp"

namespace recording_stress {
using Microsoft::WRL::ComPtr;
using List = ID3D12GraphicsCommandList;
using Device = ID3D12Device;
using Queue = ID3D12CommandQueue;
inline std::unordered_map<void*, void*> callbacks, hostStubs;
inline std::atomic_bool parkDraw{}, parked{}, releaseDraw{};
inline std::atomic_bool parkExecute{}, executing{}, releaseExecute{};
inline ID3D12Resource* recycledResource{};
inline ID3D12CommandList* parkedList{};

template<class T> struct Method;
template<class R, class I, class... A>
struct Method<R(STDMETHODCALLTYPE I::*)(A...)> {
    using Fn = R(STDMETHODCALLTYPE*)(I*, A...);
    static void STDMETHODCALLTYPE noop(I*, A...) {}
};

template<class I>
void* slot(I* object, unsigned index) { return (*reinterpret_cast<void***>(object))[index]; }

template<auto M, class I>
auto callback(I* object, unsigned index) {
    return reinterpret_cast<typename Method<decltype(M)>::Fn>(callbacks.at(slot(object,index)));
}

template<auto M, class I>
void stub(I* object, unsigned index) {
    hostStubs.emplace(slot(object,index), reinterpret_cast<void*>(&Method<decltype(M)>::noop));
}

inline void STDMETHODCALLTYPE drawHost(List*, UINT, UINT, UINT, INT, UINT) {
    if (parkDraw.load(std::memory_order_relaxed)) {
        parked.store(true); parked.notify_one();
        releaseDraw.wait(false);
    }
}

inline Method<decltype(&Device::CreateCommittedResource)>::Fn nativeCommitted;

inline HRESULT STDMETHODCALLTYPE createHost(Device* self, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                             const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                             const D3D12_CLEAR_VALUE* clear, REFIID iid, void** output) {
    if (!recycledResource) return nativeCommitted(self, heap, flags, desc, state, clear, iid, output);
    return recycledResource->QueryInterface(iid, output);
}

inline void STDMETHODCALLTYPE executeHost(Queue*, UINT count, ID3D12CommandList* const* lists) {
    if (parkExecute && count && lists[0] == parkedList) {
        executing.store(true);
        executing.notify_one();
        releaseExecute.wait(false);
    }
}

inline void verifyHardening(horizon::rd::live::D3d12RenderBridge& bridge, Device* device, Queue* queue,
                            ID3D12Resource* target, const D3D12_RESOURCE_DESC& texture,
                            const D3D12_HEAP_PROPERTIES& heap, List* first, List* second) {
    using namespace horizon::rd::live;
    const auto create = callback<&Device::CreateCommittedResource>(device, 27);
    const auto name = callback<&ID3D12Object::SetName>(target, 6);
    const auto barrier = callback<&List::ResourceBarrier>(first, 26);
    const auto submit = callback<&Queue::ExecuteCommandLists>(queue, 10);
    ComPtr<ID3D12Resource> unrelated;
    check(create(device, &heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                 nullptr, IID_PPV_ARGS(&unrelated)), "create unrelated RTV");
    check(name(target, L"colortex21 main"), "tag Arke timing attachment");
    std::array<HRESULT, 4> results{};
    std::atomic_uint finished{};
    std::vector<std::jthread> workers;
    bool progressed;
    {
        const auto hold = BridgeTestAccess::holdReadGate();
        for (unsigned i = 0; i < results.size(); ++i) workers.emplace_back([&, i] {
            for (int j = 0; j < 128; ++j)
                results[i] = name(unrelated.Get(), L"unrelated host name");
            ++finished;
        });
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (finished != results.size() && std::chrono::steady_clock::now() < end)
            std::this_thread::yield();
        progressed = finished == results.size();
    }
    workers.clear();
    require(progressed && std::ranges::all_of(results, [](HRESULT hr) { return SUCCEEDED(hr); }) &&
            BridgeTestAccess::read(bridge, target).label == AttachmentName::VoxyTiming,
            "Unrelated SetName calls must finish with only shared access and preserve the other attachment label");
    check(name(target, L"retagged host render target"), "clear Arke tag");
    require(BridgeTestAccess::read(bridge, target).label == AttachmentName::Other,
            "An actual attachment rename must still acquire the writer and clear the tag");

    // The fake host forwards barriers only to the metadata callback. Observe
    // one color transition before reusing its exact address as a non-attachment.
    D3D12_RESOURCE_BARRIER transition{};
    transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transition.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    barrier(first, 1, &transition);
    const auto tracked = BridgeTestAccess::read(bridge, target, first);
    require(tracked.transitions == 1 && tracked.label.has_value(), "Tracked attachment transition must reach the planner");
    auto buffer = texture;
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Flags = D3D12_RESOURCE_FLAG_NONE;
    recycledResource = target;
    ComPtr<ID3D12Resource> recycled;
    check(create(device, &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON,
                 nullptr, IID_PPV_ARGS(&recycled)), "simulate resource pointer ABA");
    recycledResource = nullptr;
    require(recycled.Get() == target && !BridgeTestAccess::read(bridge, target).label,
            "Non-attachment creating a recycled address must invalidate the old attachment");
    barrier(second, 1, &transition);
    require(BridgeTestAccess::read(bridge, target, second).transitions == 0,
            "A recycled non-attachment address must not populate barrier metadata");

    bridge.setWorldEpoch(42);
    BridgeTestAccess::stageArkeList(bridge, queue, first);
    parkedList = first;
    parkExecute = true;
    std::jthread host([&] {
        ID3D12CommandList* list = first;
        submit(queue, 1, &list);
    });
    executing.wait(false);
    const auto resizeResult = BridgeTestAccess::resizeWithBusyContext();
    std::atomic_bool workerRecorded{};
    std::jthread recorder([&] {
        BridgeTestAccess::stageArkeList(bridge, queue, second);
        workerRecorded = true;
    });
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!workerRecorded && std::chrono::steady_clock::now() < end) std::this_thread::yield();
    const bool hostUnlocked = workerRecorded.load();
    std::atomic_bool secondForwarded{};
    std::jthread nextHost([&] {
        ID3D12CommandList* list = second;
        submit(queue, 1, &list);
        secondForwarded = true;
    });
    const auto forwarding = BridgeTestAccess::read(bridge);
    const bool notSignalled = forwarding.submits == 1 && forwarding.fenceSignalled == 0 && !secondForwarded;
    releaseExecute.store(true);
    releaseExecute.notify_one();
    host.join();
    recorder.join();
    nextHost.join();
    parkExecute = false;
    require(resizeResult == S_FALSE, "ResizeBuffers must forward even when the GPU context cannot drain");
    require(hostUnlocked && notSignalled && BridgeTestAccess::read(bridge).fenceSignalled == 2,
            "Host forwarding must allow another recording and signal only after both submissions return");

    arke_state::resetForNewList(first, nullptr);
    BridgeTestAccess::simulateArkeRecordFailure(first, DXGI_ERROR_DEVICE_REMOVED);
    auto lost = BridgeTestAccess::read(bridge, unrelated.Get(), first);
    require(lost.active && !lost.failed && !lost.gpu && !lost.resources && !lost.transitions &&
            !arke_state::find(first) && bridge.takeReuploadEpoch() == 42,
            "Arke device removal must clear stale state and request reupload without permanently failing");
    BridgeTestAccess::stageArkeList(bridge, queue, second);
    ID3D12CommandList* rebuiltList = second;
    submit(queue, 1, &rebuiltList);
    const auto rebuilt = BridgeTestAccess::read(bridge);
    require(rebuilt.active && rebuilt.gpu && !rebuilt.failed && rebuilt.fenceSignalled == 1,
            "Arke must submit against a freshly initialized context after device removal");
    arke_state::resetForNewList(first, nullptr);
    BridgeTestAccess::stageArkeList(bridge, queue, first);
    bridge.setActive(false);
    ID3D12CommandList* deactivatedList = first;
    submit(queue, 1, &deactivatedList);
    const auto inactive = BridgeTestAccess::read(bridge);
    require(!arke_state::find(first) && inactive.gpu && rebuilt.v2Renderer &&
            inactive.v2Renderer == rebuilt.v2Renderer && inactive.fenceSignalled == 2,
            "World deactivation must retire open lists and retain the renderer and its PSOs");
    bridge.setActive(true);
    std::cout << "PASS bridge shared SetName, resource ABA, unlocked Arke submission, TDR recovery and world retirement\n";
}

inline void run(unsigned workers, unsigned iterations, bool hardening = false) {
    using namespace horizon::rd::live;
    callbacks.clear();
    hostStubs.clear();
    parkDraw = parked = releaseDraw = false;
    parkExecute = executing = releaseExecute = false;
    recycledResource = nullptr;
    D3d12RenderBridge bridge;
    bridge.start({
        [](void* target, void* detour, void** origin, bool) {
            callbacks.emplace(target, detour);
            auto stub = hostStubs.find(target);
            *origin = stub == hostStubs.end() ? target : stub->second;
            return 0;
        },
        [](void* target, void*, bool) { return callbacks.erase(target) == 1; }
    }, {}, {});
    bridge.setActive(true);
    ComPtr<Device> device;
    // Resolve the host method addresses before the bridge observes device creation.
    ComPtr<IDXGIAdapter> adapter;
    if (forceWarp()) {
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Stress DXGI factory");
        adapter = warpAdapter(factory.Get());
    }
    check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "stress device");
    ComPtr<ID3D12CommandAllocator> allocator;
    check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "stress allocator");
    ComPtr<List> seed;
    check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&seed)), "stress seed");
    check(seed->Close(),"close stress seed");
    D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<Queue> seedQueue;
    check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&seedQueue)), "stress queue");
    hostStubs[slot(seed.Get(),13)] = reinterpret_cast<void*>(&drawHost);
    stub<&List::ResourceBarrier>(seed.Get(),26);
    stub<&List::OMSetRenderTargets>(seed.Get(),46);
    stub<&Device::CopyDescriptors>(device.Get(),23);
    hostStubs[slot(seedQueue.Get(),10)] = reinterpret_cast<void*>(&executeHost);
    nativeCommitted = reinterpret_cast<decltype(nativeCommitted)>(slot(device.Get(), 27));
    hostStubs[slot(device.Get(),27)] = reinterpret_cast<void*>(&createHost);
    auto create = reinterpret_cast<decltype(&D3D12CreateDevice)>(callbacks.at(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"d3d12.dll"),"D3D12CreateDevice"))));
    ComPtr<Device> observed;
    check(create(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&observed)), "observe device");
    ComPtr<Queue> queue;
    check(callback<&Device::CreateCommandQueue>(observed.Get(),8)(observed.Get(),&desc,IID_PPV_ARGS(&queue)),"observe queue");
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = tex.Height = 16;
    tex.DepthOrArraySize = tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> target;
    check(callback<&Device::CreateCommittedResource>(observed.Get(),27)(observed.Get(), &heap, D3D12_HEAP_FLAG_NONE,
        &tex, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)), "observe shared target");
    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtv;
    check(observed->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtv)), "stress RTV heap");
    const auto handles = rtv->GetCPUDescriptorHandleForHeapStart();
    callback<&Device::CreateRenderTargetView>(observed.Get(),20)(observed.Get(), target.Get(), nullptr, handles);
    std::vector<ComPtr<List>> lists(workers);
    for (auto& list : lists) {
        check(callback<&Device::CreateCommandList>(observed.Get(),12)(observed.Get(),0,D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(),nullptr,IID_PPV_ARGS(&list)), "observe list");
        // Give each real object a separate recording lifetime on the shared allocator.
        check(list->Close(),"close stress list");
    }
    const auto draw = callback<&List::DrawIndexedInstanced>(seed.Get(),13);
    const auto barrier = callback<&List::ResourceBarrier>(seed.Get(),26);
    const auto bind = callback<&List::OMSetRenderTargets>(seed.Get(),46);
    const auto copy = callback<&Device::CopyDescriptors>(observed.Get(),23);
    const auto submit = callback<&Queue::ExecuteCommandLists>(queue.Get(),10);
    std::vector<std::jthread> threads;
    std::atomic_bool go{};
    for (auto& list : lists) threads.emplace_back([&, cl = list.Get()] {
        D3D12_RESOURCE_BARRIER transition{};
        transition.Transition = {target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        go.wait(false);
        for (unsigned i = 0; i < iterations; ++i) {
            if (!(i % 64)) bind(cl,1,&handles,FALSE,nullptr);
            draw(cl,6,1,0,0,0);
            barrier(cl,1,&transition);
            copy(observed.Get(),1,&handles,nullptr,1,&handles,nullptr,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    });
    const auto start = std::chrono::steady_clock::now();
    go.store(true); go.notify_all();
    ID3D12CommandList* closed = seed.Get();
    for (unsigned i = 0; i < iterations / 16; ++i) submit(queue.Get(),1,&closed);
    threads.clear();
    const auto ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    if (hardening) {
        // Use a fresh recorded list: the threaded fixture may already contain
        // older transitions on its workers.
        ComPtr<List> clean;
        check(callback<&Device::CreateCommandList>(observed.Get(), 12)(observed.Get(), 0,
            D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&clean)), "clean ABA list");
        check(clean->Close(), "close clean ABA list");
        verifyHardening(bridge, observed.Get(), queue.Get(), target.Get(), tex, heap, seed.Get(), clean.Get());
    }
    parkDraw = true;
    std::jthread blocked([&]{ draw(lists.front().Get(),6,1,0,0,0); });
    parked.wait(false);
    const bool stoppedWhileActive = bridge.stop();
    releaseDraw.store(true); releaseDraw.notify_one(); blocked.join();
    require(!stoppedWhileActive && bridge.stop() && callbacks.empty(), "Stop must wait for the active host call");
    std::cout << "P2 hooks " << workers << " " << ms << '\n';
}
} // namespace recording_stress
