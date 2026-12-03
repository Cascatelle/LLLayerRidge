#pragma once

#include "settings_state.hpp"

#include <cstddef>
#include <optional>

namespace horizon::ui {

struct LoadingHudSnapshot {
    LoadingHudPosition position{LoadingHudPosition::Off};
    bool english{}, worldActive{}, bootstrapping{};
    std::size_t activeTiles{}, queuedSnapshots{};
    GenerationProgress generation{};
    std::optional<std::size_t> drawnNodes; // 当前世界已完成的 GPU 回读，不是像素覆盖率。
    bool operator==(const LoadingHudSnapshot&) const = default;
};

[[nodiscard]] bool installLoadingHud();
// 原版控制器可能仍持有绑定；返回 false 时不能热卸载 DLL。
[[nodiscard]] bool uninstallLoadingHud() noexcept;
// 跨线程仅交付值，退出世界时提交空快照。
void publishLoadingHud(const LoadingHudSnapshot& next) noexcept;

} // namespace horizon::ui
