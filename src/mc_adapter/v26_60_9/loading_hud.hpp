#pragma once

#include "settings_state.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>

namespace horizon::ui {

struct LoadingHudSnapshot {
    LoadingHudPosition position{LoadingHudPosition::Off};
    bool english{}, worldActive{}, bootstrapping{};
    std::size_t activeTiles{}, queuedSnapshots{};
    GenerationProgress generation{};
    std::optional<std::size_t> drawnNodes;
    std::shared_ptr<const std::string> detailText{};
    bool operator==(const LoadingHudSnapshot&) const = default;
};

[[nodiscard]] bool installLoadingHud();

[[nodiscard]] bool uninstallLoadingHud() noexcept;

void publishLoadingHud(const LoadingHudSnapshot& next) noexcept;

}
