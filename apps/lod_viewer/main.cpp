#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_render_d3d12/lod_renderer.hpp"

#include <DirectXMath.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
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

XMMATRIX projection(UINT width, UINT height, bool reverseZ) {
    const auto aspect = static_cast<float>(width) / static_cast<float>(height);
    constexpr float nearPlane = 0.1F;
    constexpr float farPlane = 2048.0F;
    return XMMatrixPerspectiveFovLH(XMConvertToRadians(64.0F), aspect,
                                    reverseZ ? farPlane : nearPlane, reverseZ ? nearPlane : farPlane);
}

FrameViewContext frameView(const Camera& camera, UINT width, UINT height, bool sceneReverseZ = false) {
    const auto pitchCos = std::cos(camera.pitch);
    const auto direction = XMVectorSet(std::sin(camera.yaw) * pitchCos, std::sin(camera.pitch),
                                       std::cos(camera.yaw) * pitchCos, 0);
    const auto sceneProj = projection(width, height, sceneReverseZ);
    FrameViewContext view;
    view.view = storeMatrix(XMMatrixLookToLH(XMVectorZero(), direction, XMVectorSet(0, 1, 0, 0)));
    view.proj = storeMatrix(sceneProj);
    view.invProj = storeMatrix(XMMatrixInverse(nullptr, sceneProj));
    view.lodProjReverseZ = storeMatrix(projection(width, height, true));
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

        std::vector<Pixel> pixels(static_cast<std::size_t>(width) * height);
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, readbackBytes};
        check(readback->Map(0, &readRange, &mapped), "Map LOD smoke readback");
        for (UINT y = 0; y < height; ++y) {
            const auto* src = static_cast<const std::byte*>(mapped) + colorFootprint.Offset +
                              static_cast<std::size_t>(y) * colorFootprint.Footprint.RowPitch;
            std::memcpy(pixels.data() + static_cast<std::size_t>(y) * width, src, width * sizeof(Pixel));
        }
        const D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        return pixels;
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
    constexpr auto className = L"HorizonBedrockLodViewer";
    WNDCLASSW wndClass{};
    wndClass.lpfnWndProc = windowProc;
    wndClass.hInstance = instance;
    wndClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wndClass.lpszClassName = className;
    require(RegisterClassW(&wndClass) != 0, "RegisterClassW failed");
    RECT outer{0, 0, static_cast<LONG>(window.width), static_cast<LONG>(window.height)};
    require(AdjustWindowRect(&outer, WS_OVERLAPPEDWINDOW, FALSE) != 0, "AdjustWindowRect failed");
    const auto hwnd = CreateWindowExW(0, className, L"HorizonBedrock LOD Viewer | WASD | Click to look | Esc",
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

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view{argv[1]} == "--headless-smoke") {
            return headlessSmoke();
        }
        if (argc != 1) {
            std::cerr << "Usage: lod_viewer [--headless-smoke]\n";
            return 2;
        }
        return windowedViewer();
    } catch (const std::exception& error) {
        std::cerr << "lod_viewer: " << error.what() << '\n';
        return 1;
    }
}
