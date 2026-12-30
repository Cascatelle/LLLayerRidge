// Host simulation: run the bridge's registered callbacks on real COM objects.
// No driver draw/submit work is timed, and no process code or vtables are patched.
#pragma once

namespace recording_stress {
using Microsoft::WRL::ComPtr;
using List = ID3D12GraphicsCommandList;
using Device = ID3D12Device;
using Queue = ID3D12CommandQueue;
inline std::unordered_map<void*, void*> callbacks, hostStubs;
inline std::atomic_bool parkDraw{}, parked{}, releaseDraw{};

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

inline void run(unsigned workers, unsigned iterations) {
    using namespace horizon::rd::live;
    callbacks.clear();
    hostStubs.clear();
    parkDraw = parked = releaseDraw = false;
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
    stub<&Queue::ExecuteCommandLists>(seedQueue.Get(),10);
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
    parkDraw = true;
    std::jthread blocked([&]{ draw(lists.front().Get(),6,1,0,0,0); });
    parked.wait(false);
    const bool stoppedWhileActive = bridge.stop();
    releaseDraw.store(true); releaseDraw.notify_one(); blocked.join();
    require(!stoppedWhileActive && bridge.stop() && callbacks.empty(), "Stop must wait for the active host call");
    std::cout << "P2 hooks " << workers << " " << ms << '\n';
}
} // namespace recording_stress
