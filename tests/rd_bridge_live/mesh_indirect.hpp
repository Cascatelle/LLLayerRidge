#pragma once

namespace mesh_indirect {
using namespace horizon::lod::v2;
using namespace horizon::render::v2;

constexpr UINT kWidth = 256, kHeight = 144;
constexpr auto kTargetState = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr UINT kPageCount = 6'144;
using Images = std::array<std::vector<std::uint8_t>, 4>;

struct ProviderTargets {
    ComPtr<ID3D12DescriptorHeap> heap;
    std::array<ComPtr<ID3D12Resource>, 4> textures;
    ComPtr<ID3D12DescriptorHeap> inputs;
    ComPtr<ID3D12Resource> mask, jitter;
    ArkeTargets targets{};

    explicit ProviderTargets(ID3D12Device* device) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "Arke RTV heap");
        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < textures.size(); ++i) {
            D3D12_CLEAR_VALUE clear{};
            clear.Format = i % 2 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32G32B32A32_UINT;
            textures[i] = makeTex(device, kWidth, kHeight, clear.Format, 1,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kTargetState, &clear);
            device->CreateRenderTargetView(textures[i].Get(), nullptr, handle);
            (i < 2 ? targets.opaque : targets.translucent)[i % 2] = handle;
            handle.ptr += device->GetDescriptorHandleIncrementSize(desc.Type);
        }
    }

    void clear(ID3D12GraphicsCommandList* list) const {
        constexpr float zero[4]{};
        for (auto rtv : targets.opaque) list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        for (auto rtv : targets.translucent) list->ClearRenderTargetView(rtv, zero, 0, nullptr);
    }

    void bindInputs(GpuHarness& gpu) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&inputs)), "Arke SRV heap");
        auto handle = inputs->GetCPUDescriptorHandleForHeapStart();
        auto const rtv = heap->GetCPUDescriptorHandleForHeapStart();
        auto createInput = [&](ComPtr<ID3D12Resource>& texture, DXGI_FORMAT format, UINT w, UINT h, float value) {
            D3D12_CLEAR_VALUE clear{format, {value, 0, 0, 0}};
            texture = makeTex(gpu.device.Get(), w, h, format, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kTargetState, &clear);
            gpu.device->CreateRenderTargetView(texture.Get(), nullptr, rtv);
            gpu.list->ClearRenderTargetView(rtv, clear.Color, 0, nullptr);
            D3D12_RESOURCE_BARRIER ready{};
            ready.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            ready.Transition = {texture.Get(), 0, kTargetState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            gpu.list->ResourceBarrier(1, &ready);
            gpu.device->CreateShaderResourceView(texture.Get(), nullptr, handle);
            auto const srv = handle;
            handle.ptr += gpu.device->GetDescriptorHandleIncrementSize(hd.Type);
            return srv;
        };
        targets.occlusion = createInput(mask, DXGI_FORMAT_R32_FLOAT, kWidth, kHeight, 1.0F);
        targets.jitter = createInput(jitter, DXGI_FORMAT_R32G32_FLOAT, 1, 1, 0.5F / kWidth);
        gpu.device->CreateRenderTargetView(textures[0].Get(), nullptr, rtv);
    }

    Images capture(GpuHarness& gpu) const {
        Images images;
        for (UINT i = 0; i < textures.size(); ++i) {
            images[i] = readbackRgba(gpu, textures[i].Get(), kWidth, kHeight, kTargetState, i % 2 ? 4 : 16);
        }
        return images;
    }
};

struct PipelineCounters {
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    static constexpr auto type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;

    explicit PipelineCounters(ID3D12Device* device) {
        D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1, 1, 0};
        check(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)), "Mesh pipeline query");
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC buf{D3D12_RESOURCE_DIMENSION_BUFFER, 0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1),
                                1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST,
              nullptr, IID_PPV_ARGS(&readback)), "Mesh pipeline readback");
    }

    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 finish(GpuHarness& gpu) const {
        gpu.list->EndQuery(heap.Get(), type, 0);
        gpu.list->ResolveQueryData(heap.Get(), type, 0, 1, readback.Get(), 0);
        gpu.runAndWait();
        void* data{};
        check(readback->Map(0, nullptr, &data), "Mesh pipeline statistics");
        D3D12_QUERY_DATA_PIPELINE_STATISTICS1 result{};
        std::memcpy(&result, data, sizeof(result));
        D3D12_RANGE noWrites{};
        readback->Unmap(0, &noWrites);
        return result;
    }
};

FrameViewContext camera() {
    FrameViewContext view{};
    constexpr float fov = XMConvertToRadians(70.0F), aspect = float(kWidth) / kHeight;
    view.view = storeMatrix(XMMatrixLookToRH(XMVectorZero(), XMVectorSet(0, -0.24F, 1, 0), XMVectorSet(0, 1, 0, 0)));
    view.proj = storeMatrix(XMMatrixPerspectiveFovRH(fov, aspect, 0.1F, 4096.0F));
    view.lodProjReverseZ = storeMatrix(XMMatrixPerspectiveFovRH(fov, aspect, 4096.0F, 0.1F));
    view.cameraPosDouble = {16, 16, -24};
    view.viewport = {0, 0, float(kWidth), float(kHeight), 0, 1};
    view.terrainRadius = 2048.0F;
    view.activeRenderMode = RenderMode::ArkeShaderpack;
    view.rightHanded = true;
    return view;
}

// 每页四通道各 31～34 个四边形，覆盖最后一组不满、刚好一组、跨组和不透明边缘桶。
NodeQuadMesh page(UINT i) {
    NodeQuadMesh m{};
    m.revision = 1;
    m.minCell = {0, 0, 0};
    m.maxCell = {32, 1, 32};
    if (!i) {
        m.key = {42, 0, 0, 0, 0, 0};
        m.channels[0].push_back(packQuad(UnpackedQuad{.width = 32, .height = 32, .face = FaceDir::PosY}));
        return m;
    }
    m.key = {42, 0, 1, static_cast<int>(i % 64) - 32, -1, static_cast<int>((i - 1) / 64)};
    m.faceBucketed = true;
    for (UINT ch = 0; ch < m.channels.size(); ++ch) {
        for (UINT n = 0; n < 31 + (i % 4); ++n) {
            m.channels[ch].push_back(packQuad(UnpackedQuad{.x = static_cast<std::uint8_t>(n % 32),
                .z = static_cast<std::uint8_t>(ch * 6 + n / 32), .face = FaceDir::PosY}));
        }
        auto& ranges = m.octantFaceQuadStarts[ch];
        constexpr auto top = static_cast<UINT>(FaceDir::PosY) * 8u;
        std::fill(ranges.begin() + top + 1, ranges.end(), static_cast<UINT>(m.channels[ch].size()));
    }
    return m;
}

std::uint64_t localMiB(GpuHarness& gpu) {
    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create budget factory");
    ComPtr<IDXGIAdapter3> adapter;
    check(factory->EnumAdapterByLuid(gpu.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "Find adapter");
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    check(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info), "Query usage");
    return info.CurrentUsage >> 20;
}

void begin(GpuHarness& gpu, ProviderTargets const& targets) {
    check(gpu.alloc->Reset(), "Reset mesh allocator");
    check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset mesh list");
    targets.clear(gpu.list.Get());
}

void draw(GpuHarness& gpu, V2GpuRenderer& renderer, ProviderTargets const& targets,
          FrameViewContext const& view, bool indexed, bool measure = false) {
    HostFrameAttachments att{};
    att.arke = targets.targets;
    att.sceneDepthSrv = targets.targets.occlusion;
    att.sceneDepthComputeReadable = att.sceneDepthSrv.has_value();
    att.submissionFence = gpu.nextFence + 1;
    V2PassOptions options{};
    options.enableHiZ = false;
    options.maxRadiusBlocks = view.terrainRadius;
    options.debugDisableMeshShaders = indexed;
    std::optional<PipelineCounters> counters;
    if (measure) counters.emplace(gpu.device.Get());
    auto const before = measure ? localMiB(gpu) : 0;
    if (counters) gpu.list->BeginQuery(counters->heap.Get(), counters->type, 0);
    renderer.recordPass(gpu.list.Get(), view, att, options, gpu.queue.Get());
    if (counters) {
        auto const recorded = localMiB(gpu);
        auto const stats = counters->finish(gpu);
        std::clog << "Arke: indexed=" << indexed << " localMiB(before/recorded/executed)=" << before << '/'
                  << recorded << '/' << localMiB(gpu) << " IA=" << stats.IAPrimitives << " VS=" << stats.VSInvocations
                  << " AS=" << stats.ASInvocations << " MS=" << stats.MSInvocations << " triangles=" << stats.MSPrimitives << '\n';
        require(indexed ? (stats.IAPrimitives > 1 && !stats.MSInvocations) : (stats.ASInvocations && stats.MSInvocations),
                "GPU did not run the requested indexed or batched mesh pipeline");
    } else {
        gpu.runAndWait();
    }
    renderer.collectCompleted(att.submissionFence);
    require(renderer.lastFrameStats().submissionFence == att.submissionFence, "Missing current mesh frame readback");
    if (measure) {
        namespace diag = horizon::render::v2::detail;
        auto const sample = diag::completedGeometry.exchange({});
        auto const expected = indexed ? diag::GeometryPath::Indexed : diag::GeometryPath::MeshBatched;
        require(sample.path == expected && sample.fence == att.submissionFence && sample.drawnNodes > 0,
                "Geometry diagnostic must match the completed GPU pipeline");
    }
}

// 同一宿主列表连续录满帧环，在提交前不得依赖 CPU 回读，也不能复用在途的描述符或常量。
void testQueuedPasses(GpuHarness& gpu, V2GpuRenderer& renderer, ProviderTargets const& targets, Images const& reference) {
    HostFrameAttachments att{};
    att.arke = targets.targets;
    att.sceneDepthSrv = targets.targets.occlusion;
    att.sceneDepthComputeReadable = true;
    V2PassOptions options{};
    options.enableHiZ = false;
    auto const view = camera();
    options.maxRadiusBlocks = view.terrainRadius;
    bool const extended = GetEnvironmentVariableW(L"LLLAYER_MESH_INDIRECT", nullptr, 0) &&
                          !GetEnvironmentVariableW(L"LLLAYER_MESH_GBV", nullptr, 0);
    UINT const batches = extended ? 128 : 2;
    for (UINT batch = 0; batch < batches; ++batch) {
        check(gpu.alloc->Reset(), "Reset in-flight allocator");
        check(gpu.list->Reset(gpu.alloc.Get(), nullptr), "Reset in-flight list");
        att.submissionFence = gpu.nextFence + 1;
        for (UINT i = 0; i < kFrameRingCount; ++i) {
            targets.clear(gpu.list.Get());
            renderer.recordPass(gpu.list.Get(), view, att, options);
        }
        renderer.collectCompleted(gpu.runAndWait());
    }
    require(targets.capture(gpu) == reference, "In-flight Arke targets differ from DrawIndexed");
    std::clog << "PASS queued Arke mesh: passes=" << batches * kFrameRingCount << " perList=" << kFrameRingCount
              << " targets=4 mismatchBytes=0 localMiB=" << localMiB(gpu) << '\n';
}

void testArke(GpuHarness& gpu) {
    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::ArkeShaderpack);
    renderer.setWorldEpoch(1);
    ProviderTargets targets(gpu.device.Get());
    auto view = camera();
    begin(gpu, targets);
    for (UINT i = 0; i < kPageCount; ++i) {
        require(renderer.upsertNode(gpu.list.Get(), 1, page(i), gpu.nextFence + 1), "Upload mesh test page");
    }
    targets.bindInputs(gpu);
    draw(gpu, renderer, targets, view, true, true);
    auto const reference = renderer.lastFrameStats();
    require(reference.drawnNodes > 100 && std::ranges::all_of(reference.indirectDraws, [](auto n) { return n > 0; }),
            "Expected visible indirect draws on all four channels");
    auto const expected = targets.capture(gpu);
    for (auto const& image : expected) {
        require(std::ranges::any_of(image, [](auto b) { return b != 0; }), "Empty reference Arke target");
    }
    // 首对查询核对硬件路径，后续逐帧验证回读和图像，跨过两个帧环。
    for (UINT i = 0; i <= 2 * kFrameRingCount; ++i) {
        begin(gpu, targets);
        bool const invisible = i == kFrameRingCount;
        auto pose = view;
        if (invisible) pose.cameraPosDouble[0] += 65536.0;
        draw(gpu, renderer, targets, pose, i == 1, i == 0);
        auto const actual = renderer.lastFrameStats();
        if (invisible) {
            require(actual.drawnNodes == 0, "Empty frustum must produce no mesh spans");
            for (auto const& image : targets.capture(gpu)) {
                require(std::ranges::all_of(image, [](auto b) { return b == 0; }), "Stale dispatch in empty frustum");
            }
        } else {
            require(reference.drawnQuads == actual.drawnQuads && reference.indirectDraws == actual.indirectDraws,
                    "Arke mesh draw spans changed");
            if (i == 0 || i == 2 * kFrameRingCount) require(targets.capture(gpu) == expected, "Arke mesh target mismatch");
        }
    }
    std::clog << "PASS Arke mesh: resident=" << kPageCount << " visible=" << reference.drawnNodes
              << " targets=4 mismatchBytes=0 empty=ok frames=" << (2 * kFrameRingCount + 2) << '\n';
    testQueuedPasses(gpu, renderer, targets, expected);
}

// 一个桶跨过 65535 组；另一个可见页的单段也跨过 65535 个网格组。
// 单个大区间只有最后的四边形可见，错过尾组或重复使用第一行就会漏画。
void testLargeGrid(GpuHarness& gpu) {
    constexpr UINT spanCount = 65'537;
    constexpr UINT quadCount = 65'536 * 32 + 1;
    V2GpuRenderer renderer(gpu.device.Get(), RenderMode::ArkeShaderpack, 32u << 20);
    renderer.setWorldEpoch(1);
    ProviderTargets targets(gpu.device.Get());
    auto view = camera();
    auto mesh = page(0);
    auto const visible = mesh.channels[0][0];
    auto const hidden = packQuad(UnpackedQuad{.face = FaceDir::NegY});
    mesh.channels[0][0] = hidden;
    begin(gpu, targets);
    // 不同世界键表示不同驻留槽，使用相同空间坐标以确保全部落在一个桶里。
    for (UINT i = 0; i < spanCount; ++i) {
        mesh.key.worldHash = i + 1;
        if (i + 1 == spanCount) mesh.channels[0][0] = visible;
        require(renderer.upsertNode(gpu.list.Get(), 1, mesh, gpu.nextFence + 1), "Upload AS grid");
    }
    draw(gpu, renderer, targets, view, false);
    require(renderer.lastFrameStats().indirectDraws[0] == spanCount, "AS grid count truncated");
    auto const expected = targets.capture(gpu);
    require(std::ranges::any_of(expected[1], [](auto b) { return b != 0; }), "AS grid lost visible geometry");
    renderer.clearNodes(gpu.nextFence);
    renderer.collectCompleted(gpu.nextFence);
    begin(gpu, targets);
    mesh.channels[0].assign(quadCount, hidden);
    mesh.channels[0].back() = visible;
    require(renderer.upsertNode(gpu.list.Get(), 1, mesh, gpu.nextFence + 1), "Upload MS grid");
    draw(gpu, renderer, targets, view, false);
    require(renderer.lastFrameStats().drawnQuads[0] == quadCount, "MS grid count truncated");
    require(targets.capture(gpu) == expected, "Last MS grid row or partial group was lost");
    std::clog << "PASS padded 2D dispatch: spans=" << spanCount << " quads=" << quadCount << '\n';
}

bool run(GpuHarness& gpu) {
    if (gpu.software && !GetEnvironmentVariableW(L"LLLAYER_TEST_WARP_MESH", nullptr, 0)) {
        std::clog << "SKIP Arke mesh indirect on WARP; software fallback is tested with DrawIndexed\n";
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 features{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 stats{};
    if (FAILED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &features, sizeof(features))) ||
        features.MeshShaderTier < D3D12_MESH_SHADER_TIER_1 ||
        FAILED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &stats, sizeof(stats))) ||
        !stats.MeshShaderPipelineStatsSupported) {
        std::clog << "SKIP Arke mesh indirect: tier=" << features.MeshShaderTier
                  << " stats=" << stats.MeshShaderPipelineStatsSupported << '\n';
        return false;
    }
    testArke(gpu);
    if (GetEnvironmentVariableW(L"LLLAYER_MESH_INDIRECT", nullptr, 0)) testLargeGrid(gpu);
    return true;
}
} // namespace mesh_indirect
