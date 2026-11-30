#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace horizon::rd::probe {

struct HookOps {
    int (*hook)(void* target, void* detour, void** origin, bool suspendThreads);
    bool (*unhook)(void* target, void* detour, bool suspendThreads);
    bool (*detachWhenIdle)(void* context, void (*detach)(void*)){};
};

class D3d12TopologyProbe {
public:
    using ErrorHandler = std::function<void(std::string_view)>;

    D3d12TopologyProbe();
    ~D3d12TopologyProbe();
    D3d12TopologyProbe(const D3d12TopologyProbe&) = delete;
    D3d12TopologyProbe& operator=(const D3d12TopologyProbe&) = delete;

    // Call before the application's D3D12 initialization. Lifecycle calls are serialized by the owner.
    void start(HookOps ops, ErrorHandler onError);
    [[nodiscard]] bool stop() noexcept;
    [[nodiscard]] bool readyForCapture() const;
    [[nodiscard]] bool requestCapture(std::string_view captureId, const std::filesystem::path& directory);
    [[nodiscard]] std::string diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::rd::probe
