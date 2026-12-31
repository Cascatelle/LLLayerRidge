#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <format>
#include <span>
#include <vector>

namespace horizon::render::v2::detail {

inline std::uint64_t pipelineHash(std::span<const unsigned char> bytes,
                                  std::uint64_t hash = 14695981039346656037ull) noexcept {
    for (const auto byte : bytes) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

class PipelineCache {
public:
    void open(ID3D12Device* device, IDXGIAdapter3* adapter, std::uint64_t shaderHash) {
        Microsoft::WRL::ComPtr<ID3D12Device1> dev;
        D3D12_FEATURE_DATA_SHADER_CACHE capabilities{};
        if (!adapter || FAILED(device->QueryInterface(IID_PPV_ARGS(&dev))) ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &capabilities, sizeof(capabilities))) ||
            !(capabilities.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY)) return;
        try {
            std::array<wchar_t, 32768> folder{};
            const auto size = GetEnvironmentVariableW(L"LLLAYER_PSO_CACHE_DIR", folder.data(), static_cast<DWORD>(folder.size()));
            if (size >= folder.size()) return;
            std::filesystem::path directory;
            if (size) {
                directory = folder.data();
            } else {
                const auto local = GetEnvironmentVariableW(L"LOCALAPPDATA", folder.data(), static_cast<DWORD>(folder.size()));
                if (!local || local >= folder.size()) return;
                directory = std::filesystem::path(folder.data()) / L"LLLayerRidge" / L"D3D12";
            }
            DXGI_ADAPTER_DESC desc{};
            if (FAILED(adapter->GetDesc(&desc))) return;
            LARGE_INTEGER driver{};
            adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver);
            file_ = directory / std::format(L"pso-{:08x}{:08x}-{:04x}-{:04x}-{:016x}-{:016x}.bin",
                static_cast<std::uint32_t>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart,
                desc.VendorId, desc.DeviceId, static_cast<std::uint64_t>(driver.QuadPart), shaderHash);
            read();
        } catch (...) {
            file_.clear();
            blob_.clear();
            names_.clear();
        }

        device_ = std::move(dev);
        const auto prefix = names_.size() * sizeof(Name);
        const auto loadResult = blob_.empty() ? S_FALSE :
            device_->CreatePipelineLibrary(blob_.data() + prefix, blob_.size() - prefix, IID_PPV_ARGS(&library_));
        if (FAILED(loadResult)) {
            library_.Reset();
            blob_.clear();
            names_.clear();
        }
        if (!library_) device_->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_));
    }

    ~PipelineCache() {
        if (!dirty_ || !library_ || file_.empty()) return;
        try {
            const auto size = library_->GetSerializedSize();
            const auto prefix = names_.size() * sizeof(Name);
            if (!size || size > maxBytes - prefix) return;
            std::vector<unsigned char> data(prefix + size);
            std::memcpy(data.data(), names_.data(), prefix);
            if (FAILED(library_->Serialize(data.data() + prefix, size))) return;

            std::filesystem::create_directories(file_.parent_path());
            std::array<wchar_t, MAX_PATH> tmp{};
            if (!GetTempFileNameW(file_.parent_path().c_str(), L"pso", 0, tmp.data())) return;
            {
                const std::array header{magic, pipelineHash(data), static_cast<std::uint64_t>(names_.size())};
                std::ofstream out(std::filesystem::path(tmp.data()), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
                out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
                out.close();
                if (out && MoveFileExW(tmp.data(), file_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
            }
            DeleteFileW(tmp.data());
        } catch (...) {
        }
    }

    [[nodiscard]] ID3D12PipelineLibrary1* lookup(std::wstring_view name) const noexcept {
        const bool present = std::ranges::any_of(names_, [name](const Name& stored) { return name == stored.data(); });
        return present ? library_.Get() : nullptr;
    }

    void rebuild() noexcept {
        library_.Reset();
        blob_.clear();
        names_.clear();
        if (device_) device_->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_));
    }
    [[nodiscard]] std::uint32_t hits() const noexcept { return hits_; }

    void hit() noexcept { ++hits_; }
    void store(const wchar_t* name, ID3D12PipelineState* pso) {
        Name entry{};
        const std::wstring_view view(name);
        if (!library_ || view.size() >= entry.size() || names_.size() >= maxNames) return;
        std::ranges::copy(view, entry.begin());
        names_.push_back(entry);
        if (SUCCEEDED(library_->StorePipeline(name, pso))) dirty_ = true;
        else names_.pop_back();
    }

private:
    using Name = std::array<wchar_t, 64>;
    static constexpr std::size_t maxNames = 4096;
    void read() {
        std::ifstream in(file_, std::ios::binary | std::ios::ate);
        if (!in) return;
        const auto size = in.tellg();
        std::array<std::uint64_t, 3> header{};
        if (size <= static_cast<std::streamoff>(sizeof(header)) ||
            size > static_cast<std::streamoff>(maxBytes + sizeof(header))) return;
        in.seekg(0);
        if (!in.read(reinterpret_cast<char*>(header.data()), sizeof(header)) || header[0] != magic) return;
        const auto bytes = static_cast<std::size_t>(size) - sizeof(header);
        if (header[2] > maxNames || header[2] * sizeof(Name) >= bytes) return;
        blob_.resize(bytes);
        if (!in.read(reinterpret_cast<char*>(blob_.data()), static_cast<std::streamsize>(blob_.size())) ||
            pipelineHash(blob_) != header[1]) {
            blob_.clear();
            return;
        }
        names_.resize(static_cast<std::size_t>(header[2]));
        std::memcpy(names_.data(), blob_.data(), names_.size() * sizeof(Name));
        if (std::ranges::any_of(names_, [](const Name& entry) { return entry.back() != L'\0'; })) {
            names_.clear();
            blob_.clear();
        }
    }

    static constexpr std::uint64_t magic = 0x32534f504c524c4cull;
    static constexpr std::size_t maxBytes = 64u * 1024u * 1024u;
    std::filesystem::path file_;
    // D3D12 retains a pointer into the replay data for the lifetime of the library.
    std::vector<unsigned char> blob_;
    Microsoft::WRL::ComPtr<ID3D12Device1> device_;
    Microsoft::WRL::ComPtr<ID3D12PipelineLibrary1> library_;
    std::vector<Name> names_;
    std::uint32_t hits_{};
    bool dirty_{};
};

} // namespace horizon::render::v2::detail
