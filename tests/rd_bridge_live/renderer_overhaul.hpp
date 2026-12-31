#pragma once

namespace renderer_overhaul {

using namespace horizon::lod::v2;
using namespace horizon::render::v2;

void begin(GpuHarness& gpu) {
    check(gpu.alloc->Reset(), "Reset WO-LL-6 allocator");
    check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset WO-LL-6 command list");
}

NodeQuadMesh ground() {
    NodeQuadMesh mesh{};
    mesh.key = {73, 0, 1, 0, 0, 2};
    mesh.revision = 1;
    mesh.childMask = 0x03;
    mesh.faceOctants = 0x03;
    mesh.minCell = {0, 0, 0};
    mesh.maxCell = {16, 8, 1};
    mesh.channels[0] = {packQuad(UnpackedQuad{.width=16, .height=8, .face=FaceDir::NegZ})};
    return mesh;
}

void hierarchy(GpuHarness& gpu) {
    constexpr UINT width = 1025, height = 129;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 0.02F;
    auto depth = makeTex(gpu.device.Get(), width, height, DXGI_FORMAT_R32_TYPELESS, 1,
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear);
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> dsv, srv;
    check(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsv)), "Hierarchy fixture DSV heap");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    check(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srv)), "Hierarchy fixture SRV heap");
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = clear.Format;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    auto depthHandle = dsv->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateDepthStencilView(depth.Get(), &dv, depthHandle);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    gpu.device->CreateShaderResourceView(depth.Get(), &sv, srv->GetCPUDescriptorHandleForHeapStart());

    V2GpuRenderer renderer(gpu.device.Get());
    renderer.setWorldEpoch(1);
    auto view = mesh_indirect::camera();
    view.viewport = {0, 0, float(width), float(height), 0, 1};
    view.cameraPosDouble = {16.0, 8.0, 0.0};
    view.view = storeMatrix(XMMatrixIdentity());
    view.proj = storeMatrix(XMMatrixPerspectiveFovLH(1.0F, float(width) / height, 1.F, 2048.F));
    view.lodProjReverseZ = storeMatrix(XMMatrixPerspectiveFovLH(1.0F, float(width) / height, 2048.F, 1.F));
    view.sceneDepthIsReverseZ = false;
    view.scaledSceneDepth = false;
    HostFrameAttachments att{};
    att.sceneDepthSrv = srv->GetCPUDescriptorHandleForHeapStart();
    att.sceneDepthComputeReadable = true;
    V2PassOptions options{};
    options.enableHiZ = options.useHostDepthForHiZ = options.enableLodSelection = true;
    options.debugForceHierarchicalTraversal = options.debugDisableMeshShaders = true;
    options.compositeToHost = false;
    options.subdividePxSq = options.coarsenPxSq = 10000.F;

    begin(gpu);
    auto parent = ground();
    const auto fence = gpu.nextFence + 1;
    require(renderer.upsertNode(gpu.list.Get(), 1, parent, fence), "Upload partial-octant parent");
    for (unsigned oct = 0; oct < 2; ++oct) {
        auto child = parent;
        child.key = childOf(parent.key, static_cast<std::uint8_t>(oct));
        child.childMask = 0;
        require(renderer.upsertNode(gpu.list.Get(), 1, child, fence), "Upload partial-octant child");
    }
    gpu.list->ClearDepthStencilView(depthHandle, D3D12_CLEAR_FLAG_DEPTH, clear.DepthStencil.Depth, 0, 0, nullptr);
    D3D12_RESOURCE_BARRIER toRead{};
    toRead.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toRead.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    gpu.list->ResourceBarrier(1, &toRead);
    att.submissionFence = fence;
    renderer.recordPass(gpu.list.Get(), view, att, options, gpu.queue.Get());
    renderer.collectCompleted(gpu.runAndWait());
    const auto outside = renderer.lastFrameStats();
    require(outside.hiZCulled == 3 && outside.drawnNodes == 0, "Host depth must reject the same tree outside the seam band");

    begin(gpu);
    view.nativeTerrainDistance = 128.F;
    att.submissionFence = gpu.nextFence + 1;
    renderer.recordPass(gpu.list.Get(), view, att, options, gpu.queue.Get());
    renderer.collectCompleted(gpu.runAndWait());
    const auto seam = renderer.lastFrameStats();
    require(seam.hiZCulled == 0 && seam.selectedNodesByLod[1] == 1 && seam.hierarchyLodPruned == 2,
            std::format("Hierarchy should preserve native seam and prune both covered octants (Hi-Z={}, LOD1={}, pruned={})",
                        seam.hiZCulled, seam.selectedNodesByLod[1], seam.hierarchyLodPruned).c_str());
    std::cout << "PASS WO-LL-6 native Hi-Z seam, odd 1025x129 pyramid, prunedLod=" << seam.hierarchyLodPruned << '\n';
}

void pipelineLibrary(GpuHarness& gpu) {
    D3D12_FEATURE_DATA_SHADER_CACHE support{};
    if (FAILED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &support, sizeof(support))) ||
        !(support.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY)) {
        std::cout << "SKIP WO-LL-6 pipeline library unsupported on this adapter\n";
        return;
    }
    namespace fs = std::filesystem;
    struct CachePath {
        std::array<wchar_t, 32768> prior{};
        fs::path folder = fs::temp_directory_path() / std::format(L"3lr-pso-{}-{}", GetCurrentProcessId(), GetTickCount64());
        CachePath() {
            GetEnvironmentVariableW(L"LLLAYER_PSO_CACHE_DIR", prior.data(), static_cast<DWORD>(prior.size()));
            require(SetEnvironmentVariableW(L"LLLAYER_PSO_CACHE_DIR", folder.c_str()), "Isolate pipeline library fixture");
        }
        ~CachePath() {
            SetEnvironmentVariableW(L"LLLAYER_PSO_CACHE_DIR", prior[0] ? prior.data() : nullptr);
            std::error_code error;
            for (const auto& file : fs::directory_iterator(folder, error)) fs::remove(file.path(), error);
            fs::remove(folder, error);
        }
    } cache;
    const auto run = [&] {
        V2GpuRenderer renderer(gpu.device.Get());
        require(renderer.pipelineCacheStats().compilations == 0, "Constructing renderer must not compile graphics PSOs");
        renderer.setWorldEpoch(1);
        begin(gpu);
        auto mesh = ground();
        auto view = mesh_indirect::camera();
        view.viewport = {0, 0, 16, 16, 0, 1};
        HostFrameAttachments att{};
        att.submissionFence = gpu.nextFence + 1;
        require(renderer.upsertNode(gpu.list.Get(), 1, mesh, att.submissionFence), "Upload pipeline library fixture");
        V2PassOptions opts{};
        opts.enableHiZ = opts.compositeToHost = false;
        opts.debugDisableMeshShaders = true;
        renderer.recordPass(gpu.list.Get(), view, att, opts, gpu.queue.Get());
        renderer.collectCompleted(gpu.runAndWait());
        return renderer.pipelineCacheStats();
    };
    const auto cold = run();
    require(cold.compilations > 0 && cold.hits == 0, "First use should compile and store graphics PSOs");
    require(fs::exists(cache.folder) && !fs::is_empty(cache.folder), "First renderer should persist a cache file");
    const auto replay = run();
    gpu.checkDebugClean();
    require(replay.hits == cold.compilations && replay.compilations == 0,
            std::format("Second renderer should load every requested PSO (cold={}, hits={}, recompiled={})",
                        cold.compilations, replay.hits, replay.compilations).c_str());
    auto file = fs::directory_iterator(cache.folder)->path();
    {
        std::fstream damage(file, std::ios::binary | std::ios::in | std::ios::out);
        damage.seekg(-8, std::ios::end);
        const auto byte = damage.get();
        require(byte != EOF, "Read serialized PSO cache trailer");
        damage.seekp(-8, std::ios::end);
        damage.put(static_cast<char>(byte ^ 0x42));
        require(static_cast<bool>(damage), "Corrupt one byte in the serialized PSO cache");
    }
    const auto repaired = run();
    require(repaired.hits == 0 && repaired.compilations == cold.compilations, "Corrupt cache must be rebuilt");
    require(run().hits == cold.compilations, "Rebuilt pipeline library must load again");
    std::cout << "PASS WO-LL-6 pipeline library cold=" << cold.compilations << " diskHits=" << replay.hits
              << " corruptCacheRebuilt=1\n";
}

void megaTiles(GpuHarness& gpu) {
    constexpr std::uint64_t mib = 1ull << 20;
    V2GpuRenderer renderer(gpu.device.Get());
    renderer.setWorldEpoch(1);
    renderer.setSimulatedBudgetBytes(8ull << 30, 0);
    auto view = mesh_indirect::camera();
    view.viewport = {0, 0, 8, 8, 0, 1};
    HostFrameAttachments att{};
    V2PassOptions opts{};
    opts.enableHiZ = opts.compositeToHost = opts.enableLodSelection = false;
    opts.debugDisableMeshShaders = true;

    begin(gpu);
    att.submissionFence = gpu.nextFence + 1;
    renderer.recordPass(gpu.list.Get(), view, att, opts, gpu.queue.Get());
    renderer.collectCompleted(gpu.runAndWait());
    const auto before = renderer.megaBufferStats();
    D3D12_FEATURE_DATA_D3D12_OPTIONS capabilities{};
    check(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &capabilities, sizeof(capabilities)), "Tiled capability");
    const bool tiled = !gpu.software && capabilities.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_1;
    require(tiled == before.reservedResource, "Tiled hardware must use reserved memory and WARP must use committed buffers");

    auto liveMesh = ground();
    auto mesh = liveMesh;
    mesh.key.z = 160;
    const auto quad = mesh.channels[0][0];
    mesh.channels[0].assign(9 * mib / sizeof(CompactQuad), quad);
    view.cameraPosDouble = {16.0, 8.0, 0.0};
    view.view = storeMatrix(XMMatrixIdentity());
    view.lodProjReverseZ = storeMatrix(XMMatrixPerspectiveFovLH(1.0F, 1.0F, 2048.F, 1.F));
    opts.maxRadiusBlocks = 1024.F;
    begin(gpu);
    att.submissionFence = gpu.nextFence + 1;
    require(renderer.upsertNode(gpu.list.Get(), 1, liveMesh, att.submissionFence), "Seed a visible live span before growth");
    require(renderer.upsertNode(gpu.list.Get(), 1, mesh, att.submissionFence), "Grow the Mega-Buffer past two heaps");
    renderer.recordPass(gpu.list.Get(), view, att, opts, gpu.queue.Get());
    const auto done = gpu.runAndWait();
    renderer.collectCompleted(done);
    const auto grown = renderer.megaBufferStats();
    const auto copied = grown.replacementCopyBytes - before.replacementCopyBytes;
    require(grown.capacityBytes == 16 * mib && (tiled ? copied == 0 : copied > 0) &&
            renderer.lastFrameStats().drawnNodes == 1,
            "Growth must preserve visible geometry and only the committed path may copy a live span");
    require(renderer.releaseWorldResources(done), "Trim the Mega-Buffer after its submission completes");
    begin(gpu);
    att.submissionFence = gpu.nextFence + 1;
    renderer.recordPass(gpu.list.Get(), view, att, opts, gpu.queue.Get());
    renderer.collectCompleted(gpu.runAndWait());
    const auto shrunk = renderer.megaBufferStats();
    require(shrunk.capacityBytes == 8 * mib && shrunk.reservedResource == tiled &&
            shrunk.replacementCopyBytes == grown.replacementCopyBytes, "World trim must retain backend and release trailing heaps");
    std::cout << "PASS WO-LL-6 Mega-Buffer " << (tiled ? "reserved" : "committed")
              << " 8 -> 16 -> 8 MiB, growthCopyBytes=" << copied << '\n';
    if (!tiled) {
        // Run the exact copyBytes == 0 path on a backend that replaces the resource.
        V2GpuRenderer empty(gpu.device.Get(), RenderMode::StandaloneViewer, 128 * mib);
        empty.setSimulatedBudgetBytes(8ull << 30, 0);
        for (unsigned i = 0; i < 120; ++i) {
            begin(gpu);
            att.submissionFence = gpu.nextFence + 1;
            empty.recordPass(gpu.list.Get(), view, att, opts, gpu.queue.Get());
            empty.collectCompleted(gpu.runAndWait());
        }
        const auto stats = empty.megaBufferStats();
        require(stats.capacityBytes == 64 * mib && stats.replacementCopyBytes == 0,
                "Empty committed trim must replace with a COMMON buffer without issuing a copy");
        std::cout << "PASS WO-LL-6 empty committed shrink 128 -> 64 MiB, replacementCopyBytes=0\n";
    }

}

void run(GpuHarness& gpu) {
    hierarchy(gpu);
    pipelineLibrary(gpu);
    megaTiles(gpu);
    gpu.checkDebugClean();
}

} // namespace renderer_overhaul
