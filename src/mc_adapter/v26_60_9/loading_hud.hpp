#pragma once

#include "settings_state.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>

namespace horizon::ui {

struct LoadingHudSnapshot {
    LoadingHudPosition position{LoadingHudPosition::Off};
    Language language{Language::English};
    bool worldActive{}, bootstrapping{};
    std::size_t activeTiles{}, queuedSnapshots{};
    GenerationProgress generation{};
    std::optional<std::size_t> drawnNodes; // 当前世界已完成的 GPU 回读，不是像素覆盖率。
    std::shared_ptr<const std::string> detailText{}; // 生产方预格式化的分组诊断；空值时保留普通加载提示。
    bool operator==(const LoadingHudSnapshot& other) const noexcept {
        return position == other.position && language == other.language && worldActive == other.worldActive &&
               bootstrapping == other.bootstrapping && activeTiles == other.activeTiles &&
               queuedSnapshots == other.queuedSnapshots && generation == other.generation &&
               drawnNodes == other.drawnNodes &&
               ((detailText == other.detailText) ||
                (detailText && other.detailText && *detailText == *other.detailText));
    }
};

[[nodiscard]] bool installLoadingHud();
// 原版控制器可能仍持有绑定；返回 false 时不能热卸载 DLL。
[[nodiscard]] bool uninstallLoadingHud() noexcept;
// 跨线程仅交付值，退出世界时提交空快照。
void publishLoadingHud(const LoadingHudSnapshot& next) noexcept;

} // namespace horizon::ui
