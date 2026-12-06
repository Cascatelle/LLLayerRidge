#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_engine/voxel_stream.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"

#include <DirectXMath.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace horizon::lod;
using namespace horizon::render;

constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kViewerRtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
constexpr std::array kSky{0.23F, 0.42F, 0.65F, 1.0F};
constexpr UINT kBufferCount = 2;

void check(HRESULT result, std::string_view operation) {
    if (FAILED(result)) {
        throw std::runtime_error(std::format("{} failed (0x{:08X})", operation, static_cast<std::uint32_t>(result)));
    }
}

void require(bool condition, std::string_view description) {
    if (!condition) {
        throw std::runtime_error(std::string{description});
    }
}

// xmake and the SDK can run the smoke test on a machine with hardware D3D12 or WARP.
class Commands {
public:
    explicit Commands(bool debug)
        : completion_(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle) {
        require(completion_ != nullptr, "CreateEventW failed");
        if (debug) {
            ComPtr<ID3D12Debug> layer;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(layer.GetAddressOf())))) {
                layer->EnableDebugLayer();
            }
        }
        check(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())), "CreateDXGIFactory1");
        for (UINT index = 0; ; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            const auto result = factory->EnumAdapters1(index, adapter.GetAddressOf());
            if (result == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            check(result, "EnumAdapters1");
            DXGI_ADAPTER_DESC1 desc{};
            check(adapter->GetDesc1(&desc), "GetDesc1");
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 && tryDevice(adapter.Get())) {
                description = desc.Description;
                break;
            }
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp;
            check(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())), "EnumWarpAdapter");
            require(tryDevice(warp.Get()), "WARP does not provide D3D12 Shader Model 6.0");
            description = L"Microsoft WARP";
        }
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())), "CreateCommandQueue");
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator_.GetAddressOf())),
              "CreateCommandAllocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr,
                                        IID_PPV_ARGS(list.GetAddressOf())), "CreateCommandList");
        check(list->Close(), "Close initial command list");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())), "CreateFence");
    }

    void begin() {
        check(allocator_->Reset(), "Reset allocator");
        check(list->Reset(allocator_.Get(), nullptr), "Reset direct list");
    }

    [[nodiscard]] std::uint64_t nextFence() const noexcept { return lastFence_ + 1; }

    void execute() {
        check(list->Close(), "Close direct list");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
    }

    std::uint64_t wait() {
        const auto value = nextFence();
        check(queue->Signal(fence_.Get(), value), "Signal fence");
        lastFence_ = value;
        if (fence_->GetCompletedValue() < value) {
            check(fence_->SetEventOnCompletion(value, completion_.get()), "SetEventOnCompletion");
            require(WaitForSingleObject(completion_.get(), 30000) == WAIT_OBJECT_0,
                    "GPU fence wait failed or timed out");
        }
        check(device->GetDeviceRemovedReason(), "D3D12 device status after submission");
        return lastFence_;
    }

    [[nodiscard]] bool validateDebugMessages() const {
        ComPtr<ID3D12InfoQueue> info;
        if (FAILED(device.As(&info))) {
            return false;
        }
        bool valid = true;
        const auto count = info->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T bytes{};
            check(info->GetMessage(i, nullptr, &bytes), "Get debug message size");
            std::vector<std::byte> storage(bytes);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            check(info->GetMessage(i, message, &bytes), "Get debug message");
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                std::cerr << "D3D12 debug: " << message->pDescription << '\n';
                valid = false;
            }
        }
        require(valid, "D3D12 debug layer reported warnings or errors");
        return true;
    }

    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::wstring description;

private:
    bool tryDevice(IDXGIAdapter* adapter) {
        ComPtr<ID3D12Device> candidate;
        if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(candidate.GetAddressOf())))) {
            return false;
        }
        D3D12_FEATURE_DATA_SHADER_MODEL shader{D3D_SHADER_MODEL_6_0};
        if (FAILED(candidate->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader, sizeof(shader))) ||
            shader.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
            return false;
        }
        device = std::move(candidate);
        return true;
    }

    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12Fence> fence_;
    std::unique_ptr<void, decltype(&CloseHandle)> completion_;
    std::uint64_t lastFence_{};
};

void changeState(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                 D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())), "Create viewer descriptor heap");
    return heap;
}

enum Material : std::uint16_t { Air, Stone, Grass, Dirt, Sand, Water, Snow };

TileMesh demoMesh(const TileKey& key, const ColorLut& colors) {
    LodTile tile;
    tile.key = key;
    tile.materialPalette = {"minecraft:air", "minecraft:stone", "minecraft:grass_block", "minecraft:dirt",
                            "minecraft:sand", "minecraft:water", "minecraft:snow"};
    const auto stride = tileBlockSize(key.lod) / static_cast<std::int64_t>(kTileCols);
    const auto add = [&](int first, int last, Material material) {
        if (first < last) {
            const auto flags = material == Water ? SpanFlags::Water : SpanFlags::Opaque;
            tile.spans.push_back({static_cast<std::int16_t>(first), static_cast<std::int16_t>(last),
                                  material, 0, 15, 0, static_cast<std::uint8_t>(flags), 0});
        }
    };
    for (std::size_t z = 0; z < kTileCols; ++z) {
        for (std::size_t x = 0; x < kTileCols; ++x) {
            const auto worldX = static_cast<double>((key.tileX * static_cast<std::int64_t>(kTileCols) +
                static_cast<std::int64_t>(x)) * stride);
            const auto worldZ = static_cast<double>((key.tileZ * static_cast<std::int64_t>(kTileCols) +
                static_cast<std::int64_t>(z)) * stride);
            const auto slope = std::clamp((worldZ - 88.0) / 125.0, 0.0, 1.0);
            const auto ridge = 38.0 + 22.0 * std::cos(worldX * 0.034 + worldZ * 0.017)
                + 19.0 * std::sin(worldZ * 0.042 - worldX * 0.02);
            const auto ground = static_cast<int>(std::floor(8.0 + 6.0 * std::sin(worldX * 0.055) +
                4.0 * std::cos(worldZ * 0.072) + slope * ridge));
            const auto archX = std::abs(worldX - 8.0);
            const bool arch = archX < 60.0 && worldZ >= 28.0 && worldZ < 60.0;
            const int archTop = 31 + static_cast<int>(4.0 * std::cos(worldX * 0.065) -
                3.0 * std::cos(worldZ * 0.11));
            const bool pillar = arch && archX >= 40.0;
            const auto height = pillar ? archTop : ground;
            const auto cover = height <= 10 ? Sand : height >= 50 ? Snow : Grass;
            add(-16, height - 2, Stone);
            add(height - 2, height - 1, Dirt);
            add(height - 1, height, cover);
            add(height, 8, Water);
            if (arch && !pillar) {
                const auto lip = static_cast<int>(archX * 0.10);
                add(23 - lip, archTop - 2, Stone);
                add(archTop - 2, archTop - 1, Dirt);
                add(archTop - 1, archTop, Grass);
            }
            const auto column = z * kTileCols + x;
            tile.coverage[column] = ColumnCoverage::Occupied;
            tile.columnSpanOffset[column + 1] = static_cast<std::uint32_t>(tile.spans.size());
        }
    }
    return buildTileMesh(tile, colors);
}

void uploadDemoScene(Commands& commands, LodRendererD3D12& renderer) {
    const ColorLut colors;
    for (int z = -1; z <= 2; ++z) {
        for (int x = -1; x <= 1; ++x) {
            const TileKey key{1, 0, 2, x, z};
            renderer.uploadTile(commands.list.Get(), key, demoMesh(key, colors), commands.nextFence());
        }
    }
}

struct Camera {
    std::array<double, 3> position{24.0, 31.0, -92.0};
    float yaw{-0.10F};
    float pitch{-0.13F};
};

Matrix4 storeMatrix(const XMMATRIX& matrix) {
    XMFLOAT4X4 storage;
    XMStoreFloat4x4(&storage, matrix);
    Matrix4 result;
    std::memcpy(result.data(), storage.m, sizeof(storage.m));
    return result;
}

XMMATRIX projection(UINT width, UINT height, bool reverseZ, float farPlane = 2048.0F, bool rightHanded = false) {
    const auto aspect = static_cast<float>(width) / static_cast<float>(height);
    constexpr float nearPlane = 0.1F;
    const float n = reverseZ ? farPlane : nearPlane, f = reverseZ ? nearPlane : farPlane;
    return rightHanded ? XMMatrixPerspectiveFovRH(XMConvertToRadians(64.0F), aspect, n, f)
                       : XMMatrixPerspectiveFovLH(XMConvertToRadians(64.0F), aspect, n, f);
}

FrameViewContext frameView(const Camera& camera, UINT width, UINT height, bool sceneReverseZ = false,
                           float farPlane = 2048.0F, bool rightHanded = false) {
    const auto pitchCos = std::cos(camera.pitch);
    const auto direction = XMVectorSet(std::sin(camera.yaw) * pitchCos, std::sin(camera.pitch),
                                       std::cos(camera.yaw) * pitchCos, 0);
    const auto sceneProj = projection(width, height, sceneReverseZ, farPlane, rightHanded);
    FrameViewContext view;
    const auto up = XMVectorSet(0, 1, 0, 0);
    view.view = storeMatrix(rightHanded ? XMMatrixLookToRH(XMVectorZero(), direction, up)
                                        : XMMatrixLookToLH(XMVectorZero(), direction, up));
    view.rightHanded = rightHanded;
    view.proj = storeMatrix(sceneProj);
    view.invProj = storeMatrix(XMMatrixInverse(nullptr, sceneProj));
    view.lodProjReverseZ = storeMatrix(projection(width, height, true, farPlane, rightHanded));
    view.cameraPosDouble = camera.position;
    view.viewport = {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    view.fogColor = {kSky[0], kSky[1], kSky[2]};
    view.fogStart = 110.0F;
    view.fogEnd = 525.0F;
    view.sceneDepthClearValue = sceneReverseZ ? 0.0F : 1.0F;
    view.sceneDepthIsReverseZ = sceneReverseZ;
    view.enableDepthCompare = false;
    return view;
}

D3D12_RESOURCE_DESC textureDesc(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    return desc;
}

ComPtr<ID3D12Resource> makeResource(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
                                    D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                                    const D3D12_CLEAR_VALUE* clear = nullptr) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> result;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                         IID_PPV_ARGS(result.GetAddressOf())), "Create smoke-test resource");
    return result;
}

D3D12_TEXTURE_COPY_LOCATION placed(ID3D12Resource* buffer, D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = buffer;
    location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    location.PlacedFootprint = footprint;
    return location;
}

D3D12_TEXTURE_COPY_LOCATION subresource(ID3D12Resource* texture) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = texture;
    location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    return location;
}

using Pixel = std::array<std::uint8_t, 4>;

std::vector<Pixel> readPixels(ID3D12Resource* readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
                              SIZE_T bytes, UINT width, UINT height) {
    std::vector<Pixel> pixels(static_cast<std::size_t>(width) * height);
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, bytes};
    check(readback->Map(0, &readRange, &mapped), "Map LOD color readback");
    for (UINT y = 0; y < height; ++y) {
        const auto* src = static_cast<const std::byte*>(mapped) + footprint.Offset +
                          static_cast<std::size_t>(y) * footprint.Footprint.RowPitch;
        std::memcpy(pixels.data() + static_cast<std::size_t>(y) * width, src, width * sizeof(Pixel));
    }
    const D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    return pixels;
}

void writePng(const std::filesystem::path& path, UINT width, UINT height, std::span<Pixel> pixels);

int headlessSmoke() {
    Commands commands(true);
    const auto device = commands.device.Get();
    const auto list = commands.list.Get();
    constexpr UINT width = 384;
    constexpr UINT height = 256;
    LodRendererD3D12 renderer(device);
    const auto colorDesc = textureDesc(width, height, kBackBufferFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE optimizedColor{};
    optimizedColor.Format = kBackBufferFormat;
    std::ranges::copy(kSky, optimizedColor.Color);
    const auto color = makeResource(device, colorDesc, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &optimizedColor);
    const auto rtvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(), nullptr, rtv);
    const auto sceneDesc = textureDesc(width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE);
    const auto sceneDepth = makeResource(device, sceneDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto srvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1);
    const auto srv = srvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC viewDesc{};
    viewDesc.Format = DXGI_FORMAT_R32_FLOAT;
    viewDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    viewDesc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(sceneDepth.Get(), &viewDesc, srv);

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorFootprint{}, depthFootprint{};
    device->GetCopyableFootprints(&colorDesc, 0, 1, 0, &colorFootprint, nullptr, nullptr, &buffer.Width);
    const auto readback = makeResource(device, buffer, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto readbackBytes = static_cast<SIZE_T>(buffer.Width);
    device->GetCopyableFootprints(&sceneDesc, 0, 1, 0, &depthFootprint, nullptr, nullptr, &buffer.Width);
    const auto depthUpload = makeResource(device, buffer, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    const auto hostColor = subresource(color.Get());
    const auto hostDepth = subresource(sceneDepth.Get());
    const auto download = placed(readback.Get(), colorFootprint);
    const auto upload = placed(depthUpload.Get(), depthFootprint);

    commands.begin();
    uploadDemoScene(commands, renderer);
    commands.execute();
    renderer.collectCompleted(commands.wait());

    const auto render = [&](bool hasScene, bool reverseZ, float sceneZ, bool backgroundOnly,
                            std::uint64_t generation) {
        auto frame = frameView(Camera{}, width, height, reverseZ);
        frame.enableDepthCompare = hasScene;
        frame.clearDepthOnly = backgroundOnly;
        commands.begin();
        if (hasScene) {
            const auto clip = XMVector4Transform(XMVectorSet(0, 0, sceneZ, 1), projection(width, height, reverseZ));
            const auto depth = XMVectorGetZ(clip) / XMVectorGetW(clip);
            void* mapped = nullptr;
            const D3D12_RANGE none{0, 0};
            check(depthUpload->Map(0, &none, &mapped), "Map scene depth upload");
            for (UINT y = 0; y < height; ++y) {
                auto* row = reinterpret_cast<float*>(static_cast<std::byte*>(mapped) + depthFootprint.Offset +
                                                     static_cast<std::size_t>(y) * depthFootprint.Footprint.RowPitch);
                std::fill_n(row, width / 2, frame.sceneDepthClearValue);
                std::fill_n(row + width / 2, width / 2, depth);
            }
            depthUpload->Unmap(0, nullptr);
            list->CopyTextureRegion(&hostDepth, 0, 0, 0, &upload, nullptr);
            changeState(list, sceneDepth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        list->ClearRenderTargetView(rtv, kSky.data(), 0, nullptr);
        HostFrameAttachments attachments;
        attachments.rtv = rtv;
        attachments.rtvFormat = kBackBufferFormat;
        attachments.resourceGeneration = generation;
        attachments.submissionFence = commands.nextFence();
        if (hasScene) {
            attachments.sceneDepthSrv = srv;
        }
        renderer.recordLodPass(list, frame, attachments);
        if (hasScene) {
            changeState(list, sceneDepth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        changeState(list, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&download, 0, 0, 0, &hostColor, nullptr);
        changeState(list, color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commands.execute();
        renderer.collectCompleted(commands.wait());

        return readPixels(readback.Get(), colorFootprint, readbackBytes, width, height);
    };

    const auto baseline = render(false, false, 0, false, 1);
    const auto occluded = render(true, false, 0.25F, false, 1);
    const auto inFront = render(true, true, 1200.0F, false, 2);
    const auto fallback = render(true, true, 1200.0F, true, 2);
    const Pixel clear{59, 107, 166, 255};
    std::array<std::size_t, 2> drawn{};
    std::size_t clearPixels = 0;
    for (std::size_t i = 0; i < baseline.size(); ++i) {
        const bool left = i % width < width / 2;
        if (baseline[i] == clear) {
            ++clearPixels;
        } else {
            ++drawn[left ? 0 : 1];
        }
        require(occluded[i] == (left ? baseline[i] : clear), "Forward-Z foreground depth failed to occlude LOD");
        require(inFront[i] == baseline[i], "Reverse-Z geometry behind LOD incorrectly occluded it");
        require(fallback[i] == occluded[i], "Clear-depth-only composite did not preserve host coverage");
    }
    require(drawn[0] > 100 && drawn[1] > 100 && clearPixels > 100,
            "Smoke readback must contain rendered terrain and untouched clear pixels");
    const bool validated = commands.validateDebugMessages();
    std::wcout << L"lod_viewer smoke passed on " << commands.description << L", "
               << drawn[0] + drawn[1] << L" terrain pixels, " << clearPixels << L" clear pixels. D3D12 debug layer "
               << (validated ? L"clean." : L"unavailable.") << L'\n';
    return 0;
}

int v2HeadlessSmoke(const std::optional<std::filesystem::path>& pngOut) {
    using namespace horizon::lod::v2;
    using namespace horizon::render::v2;

    Commands commands(true);
    const auto device = commands.device.Get();
    const auto list = commands.list.Get();
    constexpr UINT width = 384;
    constexpr UINT height = 256;

    const ColorLut colors;
    const auto fixture = makeJointV2FixtureScene(colors);
    require(fixture.meshes.size() == 3, "Joint v2 fixture must produce 3 nodes");

    V2GpuRenderer renderer(device, RenderMode::StandaloneViewer, 8ULL * 1024ULL * 1024ULL);
    renderer.setWorldEpoch(1);
    renderer.setStyleTable(fixture.styles);

    const auto colorDesc = textureDesc(width, height, kBackBufferFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE optimizedColor{};
    optimizedColor.Format = kBackBufferFormat;
    std::ranges::copy(kSky, optimizedColor.Color);
    const auto color = makeResource(device, colorDesc, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &optimizedColor);
    const auto rtvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(), nullptr, rtv);

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorFootprint{};
    device->GetCopyableFootprints(&colorDesc, 0, 1, 0, &colorFootprint, nullptr, nullptr, &buffer.Width);
    const auto readback = makeResource(device, buffer, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto readbackBytes = static_cast<SIZE_T>(buffer.Width);
    const auto hostColor = subresource(color.Get());
    const auto download = placed(readback.Get(), colorFootprint);

    // Upload the 3 joint fixture nodes (neg-Y cave, main terrace/water/leaves/glass, east cross-node wall).
    commands.begin();
    const auto uploadFence = commands.nextFence();
    for (const auto& mesh : fixture.meshes) {
        require(renderer.upsertNode(list, 1, mesh, uploadFence), "Failed to upload v2 fixture node");
    }
    commands.execute();
    renderer.collectCompleted(commands.wait());

    // Position camera looking across negative-Y cave entrance, grass/water/leaves/glass, and east wall.
    Camera cam{};
    cam.position = {16.0, 10.0, -24.0};
    cam.yaw = 0.08F;
    cam.pitch = -0.26F;

    auto renderOnce = [&](const Camera& c, bool enableHiZ, QualityOptions quality = {}, unsigned tick = 0) {
        auto frame = frameView(c, width, height, false, 4096.0F);
        frame.outputSrgbEncode = true;
        frame.enableDepthCompare = false;
        V2PassOptions opts{};
        opts.enableHiZ = enableHiZ;
        opts.quality = quality;
        frame.animationTick = tick;
        opts.enableLodSelection = true;
        commands.begin();
        list->ClearRenderTargetView(rtv, kSky.data(), 0, nullptr);
        HostFrameAttachments att{};
        att.rtv = rtv;
        att.rtvFormat = kBackBufferFormat;
        att.submissionFence = commands.nextFence();
        renderer.recordPass(list, frame, att, opts, commands.queue.Get());
        changeState(list, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&download, 0, 0, 0, &hostColor, nullptr);
        changeState(list, color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commands.execute();
        renderer.collectCompleted(commands.wait());
        return readPixels(readback.Get(), colorFootprint, readbackBytes, width, height);
    };

    const auto refPixels = renderOnce(cam, false);
    const auto refStats = renderer.lastFrameStats();
    const auto hizPixels = renderOnce(cam, true);
    const auto hizStats = renderer.lastFrameStats();

    const Pixel clear{59, 107, 166, 255};
    std::size_t drawnPixels = 0, clearPixels = 0, maxDiff = 0;
    for (std::size_t i = 0; i < refPixels.size(); ++i) {
        if (refPixels[i] == clear) ++clearPixels;
        else ++drawnPixels;
        for (int c = 0; c < 3; ++c) {
            const auto d = static_cast<std::size_t>(std::abs(int(refPixels[i][c]) - int(hizPixels[i][c])));
            maxDiff = std::max(maxDiff, d);
        }
    }
    require(refStats.drawnNodes == 3 && hizStats.drawnNodes == 3, "All 3 joint fixture nodes must draw");
    require(refStats.indirectDraws[0] > 0 && refStats.indirectDraws[1] > 0 &&
            refStats.indirectDraws[2] > 0 && refStats.indirectDraws[3] > 0,
            "Joint v2 fixture must emit indirect draws across all 4 channels (Opaque/Cutout/Water/Translucent)");
    require(drawnPixels > 5000 && clearPixels > 1000, "V2 smoke readback must show rich terrain and sky");
    require(maxDiff <= 1, "Hi-Z ON and Hi-Z OFF must match on visible joint fixture");

    const auto unshadowed = renderOnce(cam, false, {.sunShadows = SunShadowQuality::Off});
    const auto highShadows = renderOnce(cam, false, {.sunShadows = SunShadowQuality::High});
    std::size_t lowChanged{}, highChanged{};
    for (std::size_t i = 0; i < unshadowed.size(); ++i) {
        require(unshadowed[i][3] == refPixels[i][3] && unshadowed[i][3] == highShadows[i][3],
                "Sun shadows changed coverage");
        if (unshadowed[i] == clear) require(refPixels[i] == clear && highShadows[i] == clear, "Sun shadows touched sky");
        if (unshadowed[i] != refPixels[i]) ++lowChanged;
        if (unshadowed[i] != highShadows[i]) ++highChanged;
    }
    require(lowChanged > 0 && highChanged > 0 && refPixels != highShadows,
            "Both sun shadow presets must cast distinct visible shadows in the joint scene");
    std::cout << "Sun shadow pixels vs Off: Low=" << lowChanged << ", High=" << highChanged << "\n";
    const auto ultraShadows = renderOnce(cam, false, {.sunShadows = SunShadowQuality::Ultra});
    require(ultraShadows != highShadows && ultraShadows != unshadowed, "Ultra shadow march must change the fixture");
    const QualityOptions ripples{.waterQuality = WaterQuality::Ultra};
    require(renderOnce(cam, false, ripples, 0) != renderOnce(cam, false, ripples, 27),
            "Ultra water normals must animate in the built-in composite");
    const QualityOptions noDetail{.microDetail = false};
    require(refPixels == renderOnce(cam, false, noDetail), "Micro-detail must leave nearby terrain unchanged");
    Camera farCam = cam;
    farCam.position = {16.0, 20.0, -325.0};
    farCam.pitch = -0.05F;
    require(renderOnce(farCam, false) != renderOnce(farCam, false, noDetail),
            "Distant natural terrain must receive world-space micro-detail");
    // Verify teleport + turn + near-plane straddle never drops visible geometry.
    Camera nearCam{};
    nearCam.position = {16.0, 6.0, 1.5}; // Straddling inside node (0,0,0)
    nearCam.yaw = 0.0F;
    nearCam.pitch = -0.15F;
    const auto nearPixels = renderOnce(nearCam, true);
    std::size_t nearDrawn = 0;
    for (const auto& px : nearPixels) if (px != clear) ++nearDrawn;
    require(nearDrawn > 3000 && renderer.lastFrameStats().drawnNodes >= 1,
            "Near-plane straddle / teleport must preserve visible geometry");

    if (pngOut) {
        auto copy = hizPixels;
        writePng(*pngOut, width, height, copy);
    }

    // Oblique striped ground with a complete mip chain distinguishes all three tap patterns.
    auto atlas = std::make_shared<horizon::lod::FaceTextureAtlas>();
    auto& face = atlas->faces.emplace_back();
    unsigned offset = 0;
    for (unsigned width = 16; width; width /= 2) {
        for (unsigned y = 0; y < width; ++y) for (unsigned x = 0; x < width; ++x) {
            const unsigned grey = width == 1 ? 128 : ((x + y) % 2 ? 224 : 32);
            face[offset++] = 0xff000000u | (grey * 0x010101u);
        }
    }
    const auto entries = fixture.styles.entries();
    std::vector<GpuQuadStyle> striped(entries.begin(), entries.end());
    for (auto& style : striped)
        if ((style.channelAndFlags >> 8u) & kStyleFlagNaturalTerrain) style.faceTextures.fill(1);
    renderer.setTextureAtlas(atlas);
    renderer.setStyleTable(striped);
    const auto standard = renderOnce(cam, false);
    const auto fast = renderOnce(cam, false, {.terrainFilter = TerrainFilterMode::Fast});
    const auto aniso = renderOnce(cam, false, {.terrainFilter = TerrainFilterMode::Aniso4x});
    require(aniso != standard && aniso != fast && standard != fast, "Oblique texture filter tiers must be distinct");
    std::cout << "PASS Ultra shadow march, animated water, distance-gated micro-detail and four-tap terrain\n";

    const auto mb = renderer.megaBufferStats();
    const bool validated = commands.validateDebugMessages();
    std::wcout << L"lod_viewer v2-smoke passed on " << commands.description
               << L" | drawnNodes=" << hizStats.drawnNodes
               << L" | indirect=[" << hizStats.indirectDraws[0] << L"," << hizStats.indirectDraws[1]
               << L"," << hizStats.indirectDraws[2] << L"," << hizStats.indirectDraws[3] << L"]"
               << L" | quads=" << mb.residentQuads
               << L" | liveBytes=" << mb.liveUsedBytes
               << L" | drawnPx=" << drawnPixels
               << L" | maxHiZDiff=" << maxDiff
               << L" | gpuMs=" << hizStats.gpuTotalMs
               << L" | debug=" << (validated ? L"clean" : L"unavailable") << L'\n';
    return 0;
}

namespace cache = horizon::lod_storage;
namespace importer = horizon::leveldb_importer;
namespace fs = std::filesystem;

void writePng(const fs::path& path, UINT width, UINT height, std::span<Pixel> pixels) {
    struct ComScope {
        ComScope() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "Initialize WIC COM"); }
        ~ComScope() { CoUninitialize(); }
    } com;
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path());
    }
    ComPtr<IWICImagingFactory> wic;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(wic.GetAddressOf())), "Create WIC imaging factory");
    ComPtr<IWICStream> stream;
    check(wic->CreateStream(stream.GetAddressOf()), "Create PNG output stream");
    check(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE), "Open PNG output");
    ComPtr<IWICBitmapEncoder> encoder;
    check(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf()), "Create PNG encoder");
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "Initialize PNG encoder");
    ComPtr<IWICBitmapFrameEncode> frame;
    check(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr), "Create PNG frame");
    check(frame->Initialize(nullptr), "Initialize PNG frame");
    check(frame->SetSize(width, height), "Set PNG dimensions");
    auto format = GUID_WICPixelFormat32bppBGRA;
    check(frame->SetPixelFormat(&format), "Set PNG pixel format");
    require(IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA), "WIC PNG encoder did not accept BGRA");
    for (auto& pixel : pixels) {
        std::swap(pixel[0], pixel[2]);
    }
    check(frame->WritePixels(height, static_cast<UINT>(width * sizeof(Pixel)), static_cast<UINT>(pixels.size_bytes()),
        reinterpret_cast<BYTE*>(pixels.data())), "Write PNG pixels");
    check(frame->Commit(), "Commit PNG frame");
    check(encoder->Commit(), "Commit PNG file");
}

struct OfflineOptions {
    importer::ImportOptions import;
    fs::path openDb;
    fs::path png;
    fs::path resourcePack;
    fs::path worldPacks;
    bool cacheMeshes{};
    bool syncMesh{};
    bool prefetchCached{};
    bool legacyReady{};
    bool traceSelectedKeys{};
    unsigned renderRadiusChunks{};
    std::array<std::optional<double>, 3> camera;
    std::optional<float> yawDegrees, pitchDegrees;
};

std::string argumentAscii(std::wstring_view value) {
    std::string out;
    out.reserve(value.size());
    for (const auto character : value) {
        require(character <= 127, "Expected an ASCII option or number");
        out.push_back(static_cast<char>(character));
    }
    return out;
}

std::string utf8(const fs::path& value) {
    const auto encoded = value.u8string();
    return {encoded.begin(), encoded.end()};
}

template <class T>
T parseNumber(std::wstring_view value, std::wstring_view option) {
    const auto ascii = argumentAscii(value);
    T result{};
    const auto parsed = std::from_chars(ascii.data(), ascii.data() + ascii.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != ascii.data() + ascii.size()) {
        throw std::invalid_argument("Invalid value for " + argumentAscii(option));
    }
    return result;
}

bool samePath(const fs::path& a, const fs::path& b) {
    const auto x = fs::weakly_canonical(fs::absolute(a));
    const auto y = fs::weakly_canonical(fs::absolute(b));
    return CompareStringOrdinal(x.c_str(), -1, y.c_str(), -1, TRUE) == CSTR_EQUAL ||
        (fs::exists(x) && fs::exists(y) && fs::equivalent(x, y));
}

OfflineOptions parseOffline(int argc, wchar_t** argv) {
    OfflineOptions result;
    bool importOnly = false, explicitLod = false;
    std::optional<std::int16_t> sectionMin, sectionMax;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view option = argv[i];
        if (option == L"--prefetch-cached") {
            result.prefetchCached = true;
            continue;
        }
        if (option == L"--legacy-ready" || option == L"--trace-selected-keys") {
            if (option == L"--legacy-ready") result.legacyReady = true;
            else result.traceSelectedKeys = true;
            continue;
        }
        if (option == L"--sync-mesh") {
            result.syncMesh = true;
            continue;
        }
        if (option == L"--cache-meshes") {
            result.cacheMeshes = true;
            continue;
        }
        require(i + 1 < argc && !std::wstring_view{argv[i + 1]}.starts_with(L"--"),
            "Each offline option requires a value");
        const std::wstring_view value = argv[++i];
        if (option == L"--import-world") result.import.worldDir = value;
        else if (option == L"--out-db") result.import.outDb = value;
        else if (option == L"--open-db") result.openDb = value;
        else if (option == L"--render-png") result.png = value;
        else if (option == L"--render-radius-chunks") {
            result.renderRadiusChunks = parseNumber<unsigned>(value, option);
            require(result.renderRadiusChunks >= 16 && result.renderRadiusChunks <= 4096,
                    "Render radius must be between 16 and 4096 chunks");
        }
        else if (option == L"--world-packs") result.worldPacks = value;
        else if (option == L"--resource-pack") result.resourcePack = value;
        else if (option == L"--dim") result.import.dimension = parseNumber<std::int32_t>(value, option);
        else if (option == L"--cam-yaw" || option == L"--cam-pitch") {
            const auto angle = parseNumber<float>(value, option);
            require(std::isfinite(angle), "Camera angle must be finite");
            if (option == L"--cam-yaw") result.yawDegrees = angle;
            else {
                require(std::abs(angle) < 90, "Camera pitch must be between -90 and 90 degrees");
                result.pitchDegrees = angle;
            }
        } else if (option == L"--cam-x" || option == L"--cam-y" || option == L"--cam-z") {
            const auto axis = static_cast<std::size_t>(option.back() - L'x');
            const auto coordinate = parseNumber<double>(value, option);
            require(std::isfinite(coordinate) && std::abs(coordinate) <= 1e12, "Camera coordinate is out of range");
            result.camera[axis] = coordinate;
        } else {
            importOnly = true;
            if (option == L"--center-chunk-x") result.import.centerChunkX = parseNumber<std::int32_t>(value, option);
            else if (option == L"--center-chunk-z") result.import.centerChunkZ = parseNumber<std::int32_t>(value, option);
            else if (option == L"--section-min") sectionMin = parseNumber<std::int16_t>(value, option);
            else if (option == L"--section-max") sectionMax = parseNumber<std::int16_t>(value, option);
            else if (option == L"--max-radius-chunks") {
                result.import.maxRadiusChunks = parseNumber<std::uint32_t>(value, option);
            } else if (option == L"--max-lod") {
                const auto level = parseNumber<unsigned>(value, option);
                require(level <= horizon::lod::v2::kMaxNodeLod, "Requested import LOD exceeds the supported range");
                explicitLod = true;
                result.import.maxLod = static_cast<std::uint8_t>(level);
            } else {
                throw std::invalid_argument("Unknown option " + argumentAscii(option));
            }
        }
    }
    require(sectionMin.has_value() == sectionMax.has_value(), "Specify both section bounds");
    if (sectionMin) {
        require(*sectionMin >= -128 && *sectionMax <= 127 && *sectionMin <= *sectionMax,
                "Section bounds must be ordered within -128..127");
        result.import.sectionRange = horizon::lod::SectionRange{*sectionMin, *sectionMax};
    }
    const bool importing = !result.import.worldDir.empty();
    if (explicitLod && result.import.outDb.extension() == ".mdb")
        require(result.import.maxLod == horizon::lod::v2::kMaxNodeLod, "v2 caches build the full LOD 0-9 hierarchy");
    require(importing != !result.openDb.empty(), "Specify exactly one of --import-world and --open-db");
    require(importing == !result.import.outDb.empty(), "--out-db is required with --import-world");
    require(importing || !importOnly, "Radius, center chunk and max LOD are import options");
    const bool manual = result.yawDegrees || result.pitchDegrees ||
        std::ranges::any_of(result.camera, [](const auto& axis) { return axis.has_value(); });
    require(!manual || !result.png.empty(), "Camera coordinates require --render-png");
    require(result.worldPacks.empty() || !result.resourcePack.empty(), "--world-packs requires --resource-pack");
    const auto& db = importing ? result.import.outDb : result.openDb;
    const bool v2 = db.extension() == ".mdb";
    require(!result.renderRadiusChunks || (v2 && !result.png.empty()), "--render-radius-chunks requires v2 PNG rendering");
    require(!(result.cacheMeshes || result.prefetchCached) || (v2 && !result.png.empty()),
            "--cache-meshes and --prefetch-cached require v2 PNG rendering");
    require(!result.syncMesh || (v2 && !result.png.empty() && !result.cacheMeshes),
            "--sync-mesh requires v2 PNG rendering without --cache-meshes");
    if (!result.png.empty()) {
        require(!samePath(db, result.png) && !samePath(db.wstring() + L"-wal", result.png) &&
            !samePath(db.wstring() + L"-shm", result.png) && !samePath(db.wstring() + L"-journal", result.png) &&
            !samePath(db.wstring() + L"-lock", result.png) && !samePath(db.wstring() + L".lock", result.png),
            "PNG path collides with the cache or its sidecar files");
        if (v2) {
            const auto actualDb = fs::weakly_canonical(fs::absolute(db));
            require(!samePath(actualDb.wstring() + L"-lock", result.png),
                    "PNG path collides with the v2 cache lock");
            auto meshDir = actualDb;
            meshDir += L".meshes";
            for (auto path = fs::weakly_canonical(fs::absolute(result.png)); !path.empty(); path = path.parent_path()) {
                require(!samePath(path, meshDir), "PNG path collides with the derived mesh cache directory");
                if (path == path.root_path()) break;
            }
            for (const auto* name : {L"data.mdb", L"lock.mdb"}) {
                const auto sidecar = meshDir / name;
                require(!samePath(sidecar, result.png), "PNG path collides with the derived mesh cache files");
                if (result.cacheMeshes) {
                    require(!samePath(sidecar, db) && !fs::is_symlink(fs::symlink_status(sidecar)) &&
                                (!fs::exists(sidecar) || (fs::is_regular_file(sidecar) && fs::hard_link_count(sidecar) == 1)),
                            "Unsafe derived mesh cache file");
                    if (importing) importer::validateWorldOutputPath(result.import.worldDir, sidecar);
                }
            }
            if (result.cacheMeshes) {
                require(!fs::is_symlink(fs::symlink_status(meshDir)) && (!fs::exists(meshDir) || fs::is_directory(meshDir)),
                        "Derived mesh cache path must be a directory");
                if (importing) importer::validateWorldOutputPath(result.import.worldDir, meshDir);
            }
        }
        if (importing) {
            importer::validateWorldOutputPath(result.import.worldDir, result.png);
        }
    }
    return result;
}

void printDatabaseStats(const cache::DatabaseStats& stats) {
    std::cout << "tiles=" << stats.tileCount;
    for (std::size_t level = 0; level < stats.tilesPerLod.size(); ++level) {
        if (stats.tilesPerLod[level] != 0) {
            std::cout << " lod" << level << '=' << stats.tilesPerLod[level];
        }
    }
    std::cout << " compressed_bytes=" << stats.compressedBytes << " uncompressed_bytes=" << stats.uncompressedBytes
              << '\n';
}

void printImportStats(const importer::ImportStats& stats) {
    const auto& read = stats.levelDb;
    std::cout << "world_hash=" << stats.worldHash << " sstables=" << read.sstables << " wal_files=" << read.walFiles
              << " raw=" << read.rawBlocks << " snappy=" << read.snappyBlocks << " zlib=" << read.zlibBlocks
              << " zlibRaw=" << read.zlibRawBlocks << " subchunk_records=" << read.records
              << " filtered_records=" << read.filtered << " tombstones=" << read.tombstones
              << " incomplete_wal_tails=" << read.incompleteWalTails << '\n'
              << "decoded_subchunks=" << stats.decodedSubChunks << " skipped_subchunks=" << stats.skippedSubChunks
              << " failed_subchunks=" << stats.failedSubChunks << " negative_y_subchunks=" << stats.negativeYSubChunks
              << " water_layer_subchunks=" << stats.waterLayerSubChunks
              << " lighting=" << (stats.offlineLight ? "offline-estimate" : "live") << " elapsed_ms=" << stats.elapsedMs
              << '\n';
    printDatabaseStats(stats.generated);
}

constexpr std::int32_t kRenderRadius = 8;

std::int32_t renderTileCoordinate(double blockCoordinate, double blockSize) {
    const auto tile = std::floor(blockCoordinate / blockSize);
    return static_cast<std::int32_t>(std::clamp(tile, static_cast<double>(INT32_MIN), static_cast<double>(INT32_MAX)));
}

std::vector<LodTile> selectTerrain(const cache::TileDatabase& db, const OfflineOptions& opts,
                                   std::optional<std::uint64_t> world) {
    const auto dimension = opts.import.dimension;
    const auto candidates = db.terrainBounds(dimension);
    require(!candidates.empty(), "Tile cache has no terrain in the selected dimension");
    if (!world) {
        world = std::ranges::max_element(candidates, {}, &cache::TileBounds::tileCount)->worldHash;
    }
    const auto widthInTiles = [](const cache::TileBounds& b) {
        return 1 + std::max(static_cast<std::int64_t>(b.maxX) - b.minX, static_cast<std::int64_t>(b.maxZ) - b.minZ);
    };
    const cache::TileBounds* bounds = nullptr;
    for (const auto& candidate : candidates) {
        if (candidate.worldHash == world) {
            bounds = &candidate;
            if (widthInTiles(candidate) <= 2 * kRenderRadius + 1) {
                break;
            }
        }
    }
    require(bounds != nullptr, "Imported world has no terrain in the selected dimension");
    const auto blockSize = static_cast<double>(tileBlockSize(bounds->lod));
    const auto preferred = [&](std::size_t axis, std::int32_t low, std::int32_t high) {
        return opts.camera[axis] ? renderTileCoordinate(*opts.camera[axis], blockSize) :
            static_cast<std::int32_t>(low + (static_cast<std::int64_t>(high) - low) / 2);
    };
    const auto center = db.nearestTerrainTile(*world, dimension, bounds->lod,
        preferred(0, bounds->minX, bounds->maxX), preferred(2, bounds->minZ, bounds->maxZ));
    require(center.has_value(), "No terrain tile found near the camera");
    const auto lower = [](std::int32_t value) {
        return static_cast<std::int32_t>(std::max<std::int64_t>(INT32_MIN,
            static_cast<std::int64_t>(value) - kRenderRadius));
    };
    const auto upper = [](std::int32_t value) {
        return static_cast<std::int32_t>(std::min<std::int64_t>(INT32_MAX,
            static_cast<std::int64_t>(value) + kRenderRadius));
    };
    return db.queryRect(*world, dimension, bounds->lod, lower(center->tileX), lower(center->tileZ),
        upper(center->tileX), upper(center->tileZ));
}

struct TerrainShot {
    Camera camera;
    float farPlane{};
};

TerrainShot terrainShot(std::span<const LodTile> tiles, const OfflineOptions& opts) {
    auto minX = std::numeric_limits<double>::infinity();
    auto minZ = minX;
    auto maxX = -minX;
    auto maxZ = maxX;
    auto maxY = maxX;
    double topSum = 0;
    std::size_t columns = 0;
    for (const auto& tile : tiles) {
        const auto stride = static_cast<double>(std::int64_t{1} << tile.key.lod);
        for (std::size_t i = 0; i < kTileColumnCount; ++i) {
            const auto spans = tile.columnSpans(i);
            if (spans.empty()) {
                continue;
            }
            const auto x = (static_cast<double>(tile.key.tileX) * kTileCols + static_cast<double>(i % kTileCols)) * stride;
            const auto z = (static_cast<double>(tile.key.tileZ) * kTileCols + static_cast<double>(i / kTileCols)) * stride;
            const auto y = static_cast<double>(std::ranges::max(spans, {}, &HeightSpan::y1).y1);
            minX = std::min(minX, x);
            minZ = std::min(minZ, z);
            maxX = std::max(maxX, x + stride);
            maxZ = std::max(maxZ, z + stride);
            maxY = std::max(maxY, y);
            topSum += y;
            ++columns;
        }
    }
    require(columns != 0, "Selected tiles do not contain terrain geometry");
    const auto extent = std::max({maxX - minX, maxZ - minZ, 16.0});
    auto targetX = (minX + maxX) * 0.5;
    const auto targetY = topSum / static_cast<double>(columns);
    auto targetZ = (minZ + maxZ) * 0.5;
    TerrainShot result;
    auto& camera = result.camera;
    camera.position = {targetX + extent * 0.32, maxY + extent * 0.72, targetZ - extent * 0.62};
    for (std::size_t i = 0; i < camera.position.size(); ++i) {
        camera.position[i] = opts.camera[i].value_or(camera.position[i]);
    }
    if (opts.camera[0] || opts.camera[2]) {
        targetX = std::clamp(camera.position[0], minX, maxX);
        targetZ = std::clamp(camera.position[2], minZ, maxZ);
    }
    const auto dx = targetX - camera.position[0];
    const auto dy = targetY - camera.position[1];
    const auto dz = targetZ - camera.position[2];
    const auto distanceXZ = std::hypot(dx, dz);
    camera.yaw = distanceXZ > 0 ? static_cast<float>(std::atan2(dx, dz)) : 0.0F;
    constexpr auto pitchLimit = std::numbers::pi_v<float> / 2 - 0.001F;
    camera.pitch = std::clamp(static_cast<float>(std::atan2(dy, distanceXZ)), -pitchLimit, pitchLimit);
    if (opts.yawDegrees) camera.yaw = -XMConvertToRadians(*opts.yawDegrees);
    if (opts.pitchDegrees) camera.pitch = -XMConvertToRadians(*opts.pitchDegrees);
    result.farPlane = static_cast<float>(std::max(128.0, std::hypot(distanceXZ, dy) + extent * 2.5));
    return result;
}

void renderTerrain(const cache::TileDatabase& db, const OfflineOptions& opts, std::optional<std::uint64_t> world, const ColorLut& colors) {
    const auto tiles = selectTerrain(db, opts, world);
    const auto shot = terrainShot(tiles, opts);
    constexpr UINT width = 1280;
    constexpr UINT height = 720;
    Commands commands(true);
    const auto device = commands.device.Get();
    const auto list = commands.list.Get();
    LodRendererD3D12 renderer(device);
    const auto colorDesc = textureDesc(width, height, kViewerRtvFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kViewerRtvFormat;
    std::ranges::copy(kSky, clear.Color);
    const auto color = makeResource(device, colorDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        &clear);
    const auto rtvHeap = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(), nullptr, rtv);
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    device->GetCopyableFootprints(&colorDesc, 0, 1, 0, &footprint, nullptr, nullptr, &buffer.Width);
    const auto readback = makeResource(device, buffer, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto src = subresource(color.Get());
    const auto dst = placed(readback.Get(), footprint);
    std::size_t uploaded = 0, vertices = 0, opaqueTriangles = 0, waterTriangles = 0;
    std::unordered_map<TileKey,const LodTile*> neighborhood;
    for (const auto& tile : tiles) neighborhood.emplace(tile.key,&tile);
    commands.begin();
    for (const auto& tile : tiles) {
        if (tile.spans.empty()) {
            continue;
        }
        TileNeighbors neighbors{};
        for (unsigned d = 0; d < neighbors.size(); ++d) {
            if (const auto key = horizontalNeighbor(tile.key,d)) {
                if (const auto it = neighborhood.find(*key); it != neighborhood.end()) neighbors[d] = it->second;
            }
        }
        const auto mesh = buildTileMesh(tile, colors, neighbors, true);
        if (mesh.opaqueIndices.empty() && mesh.waterIndices.empty()) continue;
        vertices += mesh.opaqueVertices.size() + mesh.waterVertices.size();
        opaqueTriangles += mesh.opaqueIndices.size() / 3;
        waterTriangles += mesh.waterIndices.size() / 3;
        renderer.uploadTile(list, tile.key, mesh, commands.nextFence());
        ++uploaded;
    }
    commands.execute();
    renderer.collectCompleted(commands.wait());

    auto frame = frameView(shot.camera, width, height, false, shot.farPlane, opts.yawDegrees || opts.pitchDegrees);
    frame.fogStart = shot.farPlane * 0.43F;
    frame.fogEnd = shot.farPlane * 0.93F;
    commands.begin();
    list->ClearRenderTargetView(rtv, kSky.data(), 0, nullptr);
    HostFrameAttachments attachments;
    attachments.rtv = rtv;
    attachments.rtvFormat = kViewerRtvFormat;
    attachments.resourceGeneration = 1;
    attachments.submissionFence = commands.nextFence();
    renderer.recordLodPass(list, frame, attachments);
    changeState(list, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    commands.execute();
    renderer.collectCompleted(commands.wait());
    auto pixels = readPixels(readback.Get(), footprint, static_cast<SIZE_T>(buffer.Width), width, height);
    const auto srgbByte = [](float linear) { return std::lround((1.055F * std::pow(linear, 1.0F / 2.4F) - 0.055F) * 255); };
    const std::array skyBytes{srgbByte(kSky[0]), srgbByte(kSky[1]), srgbByte(kSky[2])};
    const auto terrain = std::ranges::count_if(pixels, [&](const Pixel& pixel) {
        return std::abs(pixel[0] - skyBytes[0]) > 1 || std::abs(pixel[1] - skyBytes[1]) > 1 ||
               std::abs(pixel[2] - skyBytes[2]) > 1;
    });
    require(terrain > 0, "Camera did not see any terrain");
    const auto debugClean = commands.validateDebugMessages();
    writePng(opts.png, width, height, pixels);
    std::cout << "adapter=" << utf8(commands.description) << " size=" << width << 'x' << height
              << " terrain_pixels=" << terrain << " clear_pixels=" << pixels.size() - static_cast<std::size_t>(terrain)
              << " lod=" << static_cast<unsigned>(tiles.front().key.lod) << " uploaded_tiles=" << uploaded
              << " vertices=" << vertices << " opaque_triangles=" << opaqueTriangles << " water_triangles="
              << waterTriangles << " camera=(" << shot.camera.position[0] << ',' << shot.camera.position[1] << ','
              << shot.camera.position[2] << ") d3d12_debug=" << (debugClean ? "clean" : "unavailable") << '\n'
              << "png=" << utf8(opts.png) << '\n';
}

void renderVoxelCache(const OfflineOptions& opts, const fs::path& dbPath,
                      const std::shared_ptr<cache::NodeStore>& store,
                      horizon::lod::v2::NodeKey leaf, const ColorLut& colors) {
    namespace engine = horizon::lod_engine;
    namespace voxel = horizon::lod::v2;
    namespace gpu = horizon::render::v2;
    constexpr UINT width=960,height=540;
    Commands commands(true);
    const auto device=commands.device.Get();
    const auto list=commands.list.Get();
    gpu::V2GpuRenderer renderer(device,RenderMode::StandaloneViewer);
    renderer.setWorldEpoch(1);
    renderer.setTextureAtlas(colors.atlas());
    voxel::QuadStyleTable styles;
    const auto desc=textureDesc(width,height,kBackBufferFormat,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE clear{};
    clear.Format=kBackBufferFormat;
    std::ranges::copy(kSky,clear.Color);
    auto surface=makeResource(device,desc,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RENDER_TARGET,&clear);
    auto heap=makeHeap(device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1);
    const auto rtv=heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(surface.Get(),nullptr,rtv);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=buffer.SampleDesc.Count=1;
    buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    device->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,&buffer.Width);
    auto readback=makeResource(device,buffer,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);

    const auto origin=voxel::blockOrigin(leaf);
    Camera camera;
    camera.position={opts.camera[0].value_or(origin[0]+16.0),opts.camera[1].value_or(origin[1]+100.0),
                     opts.camera[2].value_or(origin[2]-90.0)};
    camera.yaw = -XMConvertToRadians(opts.yawDegrees.value_or(0));
    camera.pitch = opts.pitchDegrees ? -XMConvertToRadians(*opts.pitchDegrees) : -0.55F;
    engine::WorldSessionConfig config;
    config.worldHash=leaf.worldHash; config.dimension=leaf.dimension; config.worldEpoch=1;
    config.dbPath=dbPath;
    config.cacheCoarseMeshes=opts.cacheMeshes;
    config.prefetchCachedChildren=opts.prefetchCached;
    config.lodRadiusChunks=opts.renderRadiusChunks ? opts.renderRadiusChunks :
        std::clamp(opts.import.maxRadiusChunks ? opts.import.maxRadiusChunks : 4096u,16u,4096u);
    using Clock = std::chrono::steady_clock;
    const auto loadStart=Clock::now();
    const auto elapsedMs=[&]{return std::chrono::duration<double,std::milli>(Clock::now()-loadStart).count();};
    double firstUploadMs=-1.0, firstDrawMs=-1.0, firstFineDrawMs=-1.0;
    bool recordedUpload{}, residencyChanged{};
    struct PageState {
        bool draws, resolved;
        std::uint8_t faceSplitMask{};
    };
    std::unordered_map<voxel::NodeKey, PageState, voxel::NodeKeyHash> uploadedPages;
    const auto pageState = [&](const voxel::NodeQuadMesh& mesh) {
        PageState result{mesh.hasGeometry(), mesh.knownEmpty || mesh.enclosedSolid};
        if (mesh.key.lod < 3) return result;
        // 调用方已将样式号映射到共享表。按实际顶点包围盒保守记录交叠，分割面两侧都计入。
        for (const auto& channel : mesh.channels) for (const auto quad : channel) {
            const auto id = voxel::unpackQuad(quad).styleId;
            const auto style = mesh.residentStyleIds.empty() ? id : mesh.residentStyleIds[id];
            const auto vertices = voxel::expandQuadVerticesCpu(quad, styles.entries()[style], 1.0F);
            auto lo = vertices.front().localPos, hi = lo;
            for (const auto& v : vertices) for (unsigned axis = 0; axis < 3; ++axis) {
                lo[axis] = std::min(lo[axis], v.localPos[axis]);
                hi[axis] = std::max(hi[axis], v.localPos[axis]);
            }
            for (unsigned oct = 0; oct < 8; ++oct) {
                bool touches = true;
                for (unsigned axis = 0; axis < 3; ++axis)
                    touches &= (oct & (1u << axis)) ? hi[axis] >= 16 : lo[axis] <= 16;
                if (touches) result.faceSplitMask |= static_cast<std::uint8_t>(1u << oct);
            }
        }
        return result;
    };
    config.meshOutput=[&](auto epoch,auto key,const voxel::NodeQuadMesh* mesh,
                          std::span<const voxel::GpuQuadStyle> pageStyles,const ColorLut&) {
        if (!mesh) {
            renderer.removeNode(epoch,key,commands.nextFence());
            uploadedPages.erase(key);
            residencyChanged=true;
            return true;
        }
        // 页内样式编号独立，上传前转换到共享样式表。
        auto output=*mesh;
        voxel::remapQuadStyles(output,pageStyles,styles);
        recordedUpload=true;
        if (!renderer.upsertNode(list,epoch,output,commands.nextFence())) return false;
        uploadedPages.insert_or_assign(key, pageState(output));
        residencyChanged=true;
        return true;
    };
    if (opts.syncMesh) {
        config.meshOutput = {};
        config.nodeOutput = [&](auto epoch, auto key, const voxel::VoxelNode* node,
                                const voxel::NodeNeighbors& halo, const ColorLut&) {
            if (!node) {
                renderer.removeNode(epoch, key, commands.nextFence());
                uploadedPages.erase(key);
                residencyChanged = true;
                return true;
            }
            voxel::QuadStyleTable localStyles;
            auto mesh = voxel::buildNodeQuadMesh(*node, halo, colors, localStyles);
            voxel::remapQuadStyles(mesh, localStyles.entries(), styles);
            recordedUpload = true;
            if (!renderer.upsertNode(list, epoch, mesh, commands.nextFence())) return false;
            uploadedPages.insert_or_assign(key, pageState(mesh));
            residencyChanged = true;
            return true;
        };
    }
    std::vector<voxel::NodeKey> requests;
    config.nodeRequests=[&](auto){return std::exchange(requests,{});};
    const std::unique_ptr<void,decltype(&CloseHandle)> meshReady(CreateEventW(nullptr,FALSE,FALSE,nullptr),CloseHandle);
    require(meshReady != nullptr, "Create mesh worker event failed");
    engine::VoxelStream stream(store,config);
    engine::Camera view{.epoch=1,.dimension=leaf.dimension,.x=camera.position[0],.y=camera.position[1],.z=camera.position[2]};
    view.minY=std::min(view.minY,static_cast<int>(origin[1]));
    view.maxY=std::max(view.maxY,static_cast<int>(origin[1])+32);
    auto frame=frameView(camera,width,height,false,config.lodRadiusChunks*16.0F+512.0F,opts.yawDegrees || opts.pitchDegrees);
    frame.outputSrgbEncode=true;
    frame.fogEnd=config.lodRadiusChunks*16.0F;
    frame.fogStart=frame.fogEnd*0.6F;
    gpu::V2PassOptions options;
    options.maxRadiusBlocks=config.lodRadiusChunks*16.0F;
    options.debugLegacyReady=opts.legacyReady;
    unsigned frames{};
    std::size_t quietFrames{};
    std::set<voxel::NodeKey> requestedSinceChange;
    std::unordered_map<voxel::NodeKey, gpu::PageMissRequest, voxel::NodeKeyHash> observedMisses;
    std::size_t uploadedStyles{};
    bool more=true;
    // 实地形对照要等细页扫完，不能把 30 秒时尚未加载完的画面当最终结果。
    const auto deadline=loadStart+std::chrono::seconds(120);
    stream.startMeshWorkers(colors,[event=meshReady.get()]{SetEvent(event);});
    commands.begin();
    bool settled = false;
    while (frames<4096 && Clock::now()<deadline) {
        if (!more && requests.empty() && !stream.meshResultsReady() && stream.hasPendingWork()) {
            // 等工作线程产出；超时后也重试 GPU 背压，不消耗绘制帧额度。
            const auto delay=std::chrono::ceil<std::chrono::milliseconds>(deadline-Clock::now());
            if (delay.count()<=0) break;
            const auto wait=WaitForSingleObject(meshReady.get(),static_cast<DWORD>(std::min<std::int64_t>(16,delay.count())));
            require(wait==WAIT_OBJECT_0 || wait==WAIT_TIMEOUT,"Mesh worker wait failed");
        }
        more=stream.publish(view,colors);
        if (!residencyChanged && frames!=0) {
            if (recordedUpload) {
                commands.execute();
                renderer.collectCompleted(commands.wait());
                commands.begin();
                recordedUpload=false;
            }
            if (stream.hasPendingWork()) continue;
        }
        if (residencyChanged) {
            quietFrames = 0;
            requestedSinceChange.clear();
        }
        if (firstUploadMs<0 && renderer.megaBufferStats().uploadedBytesTotal!=0) {
            // 首次上传单独过 fence，避免把绘制耗时记成上传耗时。
            commands.execute();
            renderer.collectCompleted(commands.wait());
            firstUploadMs=elapsedMs();
            commands.begin();
        }
        if (const auto size=styles.entries().size(); size!=uploadedStyles) {
            renderer.setStyleTable(styles);
            uploadedStyles=size;
        }
        list->ClearRenderTargetView(rtv,kSky.data(),0,nullptr);
        HostFrameAttachments attachments;
        attachments.rtv=rtv; attachments.rtvFormat=kBackBufferFormat; attachments.submissionFence=commands.nextFence();
        renderer.recordPass(list,frame,attachments,options,commands.queue.Get());
        commands.execute();
        renderer.collectCompleted(commands.wait());
        for (const auto& miss : renderer.takePageRequests()) {
            if (miss.worldEpoch != 1 || !miss.nodeKey.lod) continue;
            observedMisses.insert_or_assign(miss.nodeKey, miss);
            for (unsigned i=0;i<8;++i)
                if (miss.missingChildMask & (1u<<i)) {
                    const auto key = voxel::childOf(miss.nodeKey, static_cast<std::uint8_t>(i));
                    if (requestedSinceChange.insert(key).second) requests.push_back(key);
                }
        }
        const auto frameStats = renderer.lastFrameStats();
        if (firstDrawMs<0 && frameStats.drawnNodes) firstDrawMs=elapsedMs();
        if (firstFineDrawMs<0 && (frameStats.selectedNodesByLod[0] || frameStats.selectedNodesByLod[1]))
            firstFineDrawMs=elapsedMs();
        ++frames;
        recordedUpload=residencyChanged=false;
        commands.begin();
        // 一帧没有缺页不代表轮转窗口已扫完所有槽。
        if (!stream.hasPendingWork() && requests.empty()) {
            if (++quietFrames >= renderer.pageRequestSweepFrames()) {
                settled = true;
                break;
            }
        } else {
            quietFrames = 0;
        }
    }
    // 同一最终帧记录 CPU 选层和实际 GPU 计数；保留原遮挡设置。
    renderer.requestCutTrace();
    list->ClearRenderTargetView(rtv,kSky.data(),0,nullptr);
    HostFrameAttachments finalAttachments;
    finalAttachments.rtv=rtv; finalAttachments.rtvFormat=kBackBufferFormat;
    finalAttachments.submissionFence=commands.nextFence();
    renderer.recordPass(list,frame,finalAttachments,options,commands.queue.Get());
    const auto readbackStart=Clock::now();
    const auto src=subresource(surface.Get()), dst=placed(readback.Get(),footprint);
    changeState(list,surface.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    commands.execute();
    renderer.collectCompleted(commands.wait());
    auto pixels=readPixels(readback.Get(),footprint,static_cast<SIZE_T>(buffer.Width),width,height);
    const auto finalReadbackMs=elapsedMs();
    const auto readbackMs=std::chrono::duration<double,std::milli>(Clock::now()-readbackStart).count();
    const auto stats=renderer.lastFrameStats();
    const auto changed=std::ranges::count_if(pixels,[](const Pixel& pixel){return pixel!=Pixel{59,107,166,255};});
    const auto debug=commands.validateDebugMessages();
    writePng(opts.png,width,height,pixels);
    std::cout<<"v2 firstUploadMs="<<firstUploadMs<<" firstDrawMs="<<firstDrawMs<<" firstFineDrawMs="<<firstFineDrawMs
             <<" finalReadbackMs="<<finalReadbackMs<<" readbackMs="<<readbackMs
             <<" frames="<<frames<<" resident="<<stream.active()<<" drawn="<<stats.drawnNodes
             <<" pixels="<<changed<<" settled="<<settled
             <<" camera=("<<camera.position[0]<<','<<camera.position[1]<<','<<camera.position[2]<<") debug="<<debug
             <<" selectedLods=";
    for (std::size_t lod = 0; lod < stats.selectedNodesByLod.size(); ++lod) {
        if (stats.selectedNodesByLod[lod]) std::cout << lod << ':' << stats.selectedNodesByLod[lod] << ',';
    }
    std::cout << '\n';
    std::cout << "pre_hiz_cut=" << renderer.cutTrace().size() << " gpu_selected=" << stats.drawnNodes << '\n';
    for (const auto& entry : renderer.cutTrace()) {
        if (opts.traceSelectedKeys) {
            const auto& key = entry.key;
            std::cout << "cut_key=" << unsigned(key.lod) << ':' << key.x << ',' << key.y << ',' << key.z << '\n';
        }
        if (entry.key.lod < 3) continue;
        std::cout << "coarse_key=" << unsigned(entry.key.lod) << ':' << entry.key.x << ',' << entry.key.y << ',' << entry.key.z
                  << " error=" << entry.errorPxSq << " threshold=" << entry.thresholdPxSq
                  << " required=" << unsigned(entry.childMask) << " ready=" << unsigned(entry.readyMask) << '\n';
        for (std::uint8_t oct = 0; oct < 8; ++oct) {
            if (!((entry.childMask & ~entry.readyMask) & (1u << oct))) continue;
            const auto key = voxel::childOf(entry.key, oct);
            const auto page = uploadedPages.find(key);
            const auto parent = uploadedPages.find(entry.key);
            std::cout << "parent_face_overlap=" << (parent != uploadedPages.end() && (parent->second.faceSplitMask & (1u << oct)) != 0)
                      << " blocked_child=" << unsigned(key.lod) << ':' << key.x << ',' << key.y << ',' << key.z
                      << " disk=" << store->contains(key) << " uploaded=" << (page != uploadedPages.end())
                      << " draws=" << (page != uploadedPages.end() && page->second.draws);
            if (const auto node = store->get(key)) {
                std::array<unsigned, 4> cells{};
                unsigned partial = 0;
                for (unsigned i = 0; i < voxel::kVoxelCount; ++i) {
                    const auto& cell = node->palette.at(node->paletteIndex(i));
                    ++cells[static_cast<unsigned>(cell.coverage())];
                    partial += cell.partial;
                }
                std::cout << " unsampled=" << cells[0] << " air=" << cells[1]
                          << " occupied=" << cells[2] << " partial=" << partial;
            }
            std::cout << '\n';
        }
    }
    std::array<std::size_t, 4> observedChildren{};
    for (const auto& [parent, miss] : observedMisses) {
        if (!uploadedPages.contains(parent)) continue;
        for (std::uint8_t oct = 0; oct < 8; ++oct) {
            if (!(miss.missingChildMask & (1u << oct))) continue;
            const auto child = voxel::childOf(parent, oct);
            const auto page = uploadedPages.find(child);
            if (page == uploadedPages.end()) {
                ++observedChildren[store->contains(child) ? 1 : 0];
            } else {
                ++observedChildren[page->second.draws || page->second.resolved ? 3 : 2];
                if (child.lod == 0 && !page->second.draws && !page->second.resolved && observedChildren[2] <= 12) {
                    std::array<unsigned, 4> cells{};
                    if (const auto node = store->get(child)) {
                        for (unsigned i = 0; i < voxel::kVoxelCount; ++i) {
                            const auto& cell = node->palette.at(node->paletteIndex(i));
                            ++cells[static_cast<unsigned>(cell.coverage())];
                        }
                    }
                    std::cout << "zero_face_leaf=" << child.x << ',' << child.y << ',' << child.z
                              << " unsampled=" << cells[0] << " air=" << cells[1] << " occupied=" << cells[2] << '\n';
                }
            }
        }
    }
    std::cout << "observed_feedback_children absent=" << observedChildren[0]
              << " cached_not_uploaded=" << observedChildren[1]
              << " uploaded_without_faces_or_proof=" << observedChildren[2]
              << " uploaded_drawable_or_resolved=" << observedChildren[3] << '\n';
}

int offlineViewer(const OfflineOptions& opts) {
    std::optional<std::uint64_t> world;
    ColorLut colors;
    auto source = opts.import;
    if (!opts.resourcePack.empty()) {
        const auto& packs = opts.worldPacks.empty() ? source.worldDir : opts.worldPacks;
        std::vector<fs::path> resources, behaviors;
        if (!packs.empty()) {
            resources = activeWorldResourcePacks(packs);
            behaviors = activeWorldBehaviorPacks(packs);
        }
        const auto materials = colors.loadResourcePack(opts.resourcePack,resources,behaviors);
        require(materials != 0, "Resource pack has no usable block textures");
        std::cout << "textured_materials=" << materials << " face_textures=" << colors.atlas()->faces.size() << '\n';
        source.resources = &colors;
    }
    const auto file=opts.openDb.empty() ? source.outDb : opts.openDb;
    if (file.extension()==".mdb") {
        if (!source.worldDir.empty()) {
            auto result=importer::importVoxelWorld(source);
            std::cout<<"decoded="<<result.decodedSubChunks<<" nodes="<<result.generated.tileCount<<" elapsedMs="<<result.elapsedMs<<'\n';
            world=result.worldHash;
        } else require(fs::is_regular_file(file),"Missing v2 cache");
        const auto dbPath=fs::canonical(file);
        auto store=cache::NodeStore::openShared(dbPath);
        const auto leaf=store->firstLeaf(source.dimension,world);
        require(leaf.has_value(),"No cached terrain for the selected dimension");
        if (!opts.png.empty()) renderVoxelCache(opts,dbPath,store,*leaf,colors);
        else std::cout<<"v2 cache nodes="<<store->count()<<'\n';
        return 0;
    }
    if (!source.worldDir.empty()) {
        const auto stats = importer::importBedrockWorld(source);
        printImportStats(stats);
        require(stats.generated.tileCount != 0, "No supported subchunks in the requested selection");
        world = stats.worldHash;
    }
    if (!opts.openDb.empty() || !opts.png.empty()) {
        const cache::TileDatabase db(world ? opts.import.outDb : opts.openDb, cache::DatabaseMode::ReadOnly);
        if (!world) {
            printDatabaseStats(db.stats(opts.import.dimension));
        }
        if (!opts.png.empty()) {
            renderTerrain(db, opts, world, colors);
        }
    }
    return 0;
}

struct Window {
    HWND handle{};
    UINT width{1280};
    UINT height{720};
    bool looking{};

    POINT center() const {
        POINT point{static_cast<LONG>(width / 2), static_cast<LONG>(height / 2)};
        ClientToScreen(handle, &point);
        return point;
    }

    void look(bool enable) {
        if (enable == looking) {
            return;
        }
        looking = enable;
        if (looking) {
            SetCapture(handle);
            const auto point = center();
            SetCursorPos(point.x, point.y);
            ShowCursor(FALSE);
        } else {
            if (GetCapture() == handle) {
                ReleaseCapture();
            }
            ShowCursor(TRUE);
        }
    }

    ~Window() {
        if (handle) {
            DestroyWindow(handle);
        }
    }
};

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* window = static_cast<Window*>(create->lpCreateParams);
        window->handle = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window));
    }
    auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!window) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    switch (message) {
    case WM_SIZE:
        window->width = LOWORD(lParam);
        window->height = HIWORD(lParam);
        return 0;
    case WM_LBUTTONDOWN: window->look(true); return 0;
    case WM_KILLFOCUS:
    case WM_CAPTURECHANGED: window->look(false); return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (window->looking) {
                window->look(false);
            } else {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        break;
    case WM_DESTROY:
        window->look(false);
        window->handle = nullptr;
        PostQuitMessage(0);
        return 0;
    default: break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void moveCamera(Camera& camera, const Window& window, double elapsed) {
    if (GetForegroundWindow() != window.handle) {
        return;
    }
    if (window.looking) {
        POINT cursor{};
        const auto center = window.center();
        if (GetCursorPos(&cursor)) {
            constexpr float sensitivity = 0.0025F;
            camera.yaw = std::remainder(camera.yaw + static_cast<float>(cursor.x - center.x) * sensitivity, XM_2PI);
            camera.pitch = std::clamp(camera.pitch - static_cast<float>(cursor.y - center.y) * sensitivity, -1.55F, 1.55F);
            SetCursorPos(center.x, center.y);
        }
    }
    const auto key = [](int code) { return (GetAsyncKeyState(code) & 0x8000) != 0 ? 1.0 : 0.0; };
    const auto forward = key('W') - key('S');
    const auto strafe = key('D') - key('A');
    const auto speed = (key(VK_SHIFT) != 0.0 ? 54.0 : 20.0) * elapsed;
    const auto sinYaw = static_cast<double>(std::sin(camera.yaw));
    const auto cosYaw = static_cast<double>(std::cos(camera.yaw));
    const auto cosPitch = static_cast<double>(std::cos(camera.pitch));
    camera.position[0] += (sinYaw * cosPitch * forward + cosYaw * strafe) * speed;
    camera.position[1] += static_cast<double>(std::sin(camera.pitch)) * forward * speed;
    camera.position[2] += (cosYaw * cosPitch * forward - sinYaw * strafe) * speed;
}

int windowedViewer() {
    SetProcessDPIAware();
    Window window;
    const auto instance = GetModuleHandleW(nullptr);
    constexpr auto className = L"LLLayerRidgeLodViewer";
    WNDCLASSW wndClass{};
    wndClass.lpfnWndProc = windowProc;
    wndClass.hInstance = instance;
    wndClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wndClass.lpszClassName = className;
    require(RegisterClassW(&wndClass) != 0, "RegisterClassW failed");
    RECT outer{0, 0, static_cast<LONG>(window.width), static_cast<LONG>(window.height)};
    require(AdjustWindowRect(&outer, WS_OVERLAPPEDWINDOW, FALSE) != 0, "AdjustWindowRect failed");
    const auto hwnd = CreateWindowExW(0, className, L"LLLayerRidge (3LR) | LOD Viewer | WASD | Click to look | Esc",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, outer.right - outer.left, outer.bottom - outer.top,
        nullptr, nullptr, instance, &window);
    require(hwnd != nullptr, "CreateWindowExW failed");

    Commands commands(false);
    LodRendererD3D12 renderer(commands.device.Get());
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = window.width;
    desc.Height = window.height;
    desc.Format = kBackBufferFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBufferCount;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> created;
    check(commands.factory->CreateSwapChainForHwnd(commands.queue.Get(), hwnd, &desc, nullptr, nullptr,
                                                   created.GetAddressOf()), "CreateSwapChainForHwnd");
    check(commands.factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
    ComPtr<IDXGISwapChain3> swap;
    check(created.As(&swap), "Query IDXGISwapChain3");
    created.Reset();
    const auto rtvHeap = makeHeap(commands.device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBufferCount);
    const auto rtvAt = [&](UINT index) {
        auto handle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) *
            commands.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return handle;
    };
    std::array<ComPtr<ID3D12Resource>, kBufferCount> buffers;
    const auto wireBuffers = [&] {
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = kViewerRtvFormat;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        for (UINT i = 0; i < kBufferCount; ++i) {
            check(swap->GetBuffer(i, IID_PPV_ARGS(buffers[i].GetAddressOf())), "Get swap chain buffer");
            commands.device->CreateRenderTargetView(buffers[i].Get(), &view, rtvAt(i));
        }
    };
    wireBuffers();
    commands.begin();
    uploadDemoScene(commands, renderer);
    commands.execute();
    renderer.collectCompleted(commands.wait());
    ShowWindow(hwnd, SW_SHOW);

    Camera camera;
    std::uint64_t generation = 1;
    auto previous = std::chrono::steady_clock::now();
    while (window.handle) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                return 0;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (!window.handle) {
            break;
        }
        if (window.width == 0 || window.height == 0) {
            WaitMessage();
            continue;
        }
        if (desc.Width != window.width || desc.Height != window.height) {
            for (auto& buffer : buffers) {
                buffer.Reset();
            }
            desc.Width = window.width;
            desc.Height = window.height;
            check(swap->ResizeBuffers(kBufferCount, desc.Width, desc.Height, kBackBufferFormat, 0), "ResizeBuffers");
            wireBuffers();
            ++generation;
        }
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::min(0.05, std::chrono::duration<double>(now - previous).count());
        previous = now;
        moveCamera(camera, window, elapsed);
        commands.begin();
        const auto index = swap->GetCurrentBackBufferIndex();
        const auto buffer = buffers[index].Get();
        const auto rtv = rtvAt(index);
        changeState(commands.list.Get(), buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commands.list->ClearRenderTargetView(rtv, kSky.data(), 0, nullptr);
        HostFrameAttachments attachments;
        attachments.rtv = rtv;
        attachments.rtvFormat = kViewerRtvFormat;
        attachments.resourceGeneration = generation;
        attachments.submissionFence = commands.nextFence();
        renderer.recordLodPass(commands.list.Get(), frameView(camera, desc.Width, desc.Height), attachments);
        changeState(commands.list.Get(), buffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        commands.execute();
        const auto presented = swap->Present(1, 0);
        renderer.collectCompleted(commands.wait());
        check(presented, "Present viewer swap chain");
        if (presented == DXGI_STATUS_OCCLUDED) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        }
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring_view{argv[1]} == L"--headless-smoke") {
            return headlessSmoke();
        }
        if (argc == 2 && std::wstring_view{argv[1]} == L"--v2-smoke") {
            return v2HeadlessSmoke(std::nullopt);
        }
        if (argc == 4 && std::wstring_view{argv[1]} == L"--v2-smoke" &&
            std::wstring_view{argv[2]} == L"--render-png") {
            return v2HeadlessSmoke(std::filesystem::path{argv[3]});
        }
        if (argc == 2 && std::wstring_view{argv[1]} == L"--help") {
            std::cout << "lod_viewer [--headless-smoke | --v2-smoke]\n"
                "lod_viewer --import-world <directory> --out-db <v2.mdb|legacy.sqlite> [--dim 0] [--max-radius-chunks 64]\n"
                "           [--center-chunk-x X --center-chunk-z Z] [--max-lod 4] [--render-png <png>]\n"
                "           [--section-min Y --section-max Y] supplies the save's known vertical section range.\n"
                "lod_viewer --open-db <v2.mdb|legacy.sqlite> [--dim 0] [--render-png <png>]\n"
                "PNG modes also accept --resource-pack <vanilla> [--world-packs <save>] and --cam-x X --cam-y Y --cam-z Z.\n"
                "V2 PNG mode: --render-radius-chunks <16..4096>; --sync-mesh compares synchronous delivery.\n"
                "--prefetch-cached enables live-style cached child prefetch; --cache-meshes enables an adjacent <db>.meshes directory.\n"
                "A radius of 0 imports the whole dimension.\n";
            return 0;
        }
        if (argc != 1) {
            return offlineViewer(parseOffline(argc, argv));
        }
        return windowedViewer();
    } catch (const std::exception& error) {
        std::cerr << "lod_viewer: " << error.what() << '\n';
        return 1;
    }
}
