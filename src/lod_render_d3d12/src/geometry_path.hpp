#pragma once

#include <atomic>
#include <cstdint>

namespace horizon::render::v2::detail {

// 单实例客户端的诊断通知。仅在首次绘制或切换路径时发布，避免渲染线程调用日志设施。
enum class GeometryPath : std::uint8_t { None, Indexed, MeshBatched };

struct GeometrySample {
    std::int64_t epoch{};
    std::uint64_t fence{};
    std::uint32_t drawnNodes{};
    GeometryPath path{};
};

inline std::atomic<GeometrySample> completedGeometry{};

constexpr char const* pathName(GeometryPath path) noexcept {
    switch (path) {
    case GeometryPath::MeshBatched: return "MeshShader-Batched";
    case GeometryPath::Indexed: return "DrawIndexed";
    default: return "none";
    }
}

} // namespace horizon::render::v2::detail
