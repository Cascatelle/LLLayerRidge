#include "loading_hud.hpp"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/client/gui/screens/models/ClientInstanceScreenModel.h"
#include "mc/deps/core/string/StringHash.h"

#include <array>
#include <exception>
#include <memory>
#include <mutex>
#include <string>

namespace horizon::ui {
namespace {

struct Placement {
    LoadingHudPosition position;
    const char* visibleBinding;
};

constexpr std::array placements{
    Placement{LoadingHudPosition::UpperLeft, "#3lr_loading_upper_left"},
    Placement{LoadingHudPosition::UpperCenter, "#3lr_loading_upper_center"},
    Placement{LoadingHudPosition::UpperRight, "#3lr_loading_upper_right"},
};
constexpr auto always = [] { return true; };
std::mutex lifecycleMutex;
std::recursive_mutex hudMutex;
LoadingHudSnapshot snapshot;
bool hookInstalled{}, hudEnabled{}, bindingsRegistered{};

bool hasDetail(LoadingHudSnapshot const& state) noexcept {
    return state.detailText && !state.detailText->empty();
}

bool isVisible(LoadingHudSnapshot const& state) noexcept {
    return state.worldActive && state.position != LoadingHudPosition::Off &&
           (hasDetail(state) || state.bootstrapping || state.queuedSnapshots != 0 ||
            state.generation.state == GenerationState::Running);
}

std::string loadingText(const LoadingHudSnapshot& state) {
    if (!isVisible(state)) return {};
    if (hasDetail(state)) return *state.detailText;
    std::string text(localize(state.language, "3LR 加载中", "3LR Loading"));
    text += '\n';
    text += localize(state.language, "当前流送活动页: ", "Active streamed LOD pages: ");
    text += std::to_string(state.activeTiles);
    text += localize(state.language, "  |  排队快照: ", "  |  Queued snapshots: ");
    text += std::to_string(state.queuedSnapshots);
    if (state.drawnNodes) {
        text += localize(state.language, "\n最近 GPU 帧远景节点: ", "\nLOD nodes (last GPU frame): ");
        text += std::to_string(*state.drawnNodes);
    }
    if (state.generation.state == GenerationState::Running && state.generation.total != 0) {
        text += localize(state.language, "\n3LR 缓存已提交或复用的列: ",
                         "\nColumns committed or reused (3LR cache): ");
        text += std::to_string(state.generation.completed);
        text += '/';
        text += std::to_string(state.generation.total);
        if (state.generation.waitingForSimulation)
            text += localize(state.language, "\n等待游戏恢复模拟", "\nWaiting for the game to resume simulation");
    }
    return text;
}

LL_TYPE_INSTANCE_HOOK(ThreeLRHudInit, ll::memory::HookPriority::Normal, HudScreenController,
                      &HudScreenController::$ctor, void*, std::shared_ptr<ClientInstanceScreenModel> model) {
    auto* result = origin(model);
    if (!result || !model) return result;
    std::lock_guard lock(hudMutex);
    if (!hudEnabled) return result;
    try {
        // 只向原版 HUD 控制器添加绑定，不创建场景、不写入宿主控件布局。
        const auto ready = std::make_shared<bool>(false);
        bindingsRegistered = true;
        bindString(StringHash("#3lr_loading_text"), [ready] {
            try {
                std::lock_guard guard(hudMutex);
                if (!hudEnabled || !*ready) return std::string{};
                static std::optional<LoadingHudSnapshot> previous;
                static std::string cached;
                if (!previous || *previous != snapshot) {
                    cached = loadingText(snapshot);
                    previous = snapshot;
                }
                return cached;
            } catch (std::exception const&) { return std::string{}; }
        }, always);
        for (const auto placement : placements) {
            bindBool(StringHash(placement.visibleBinding), [ready, pos = placement.position] {
                std::lock_guard guard(hudMutex);
                return hudEnabled && *ready && snapshot.position == pos && isVisible(snapshot);
            }, always);
        }
        *ready = true;
    } catch (std::exception const&) {
        // 原版 HUD 继续运行；部分注册的绑定不会显示。
    }
    return result;
}

} // namespace

bool installLoadingHud() {
    std::lock_guard lifecycle(lifecycleMutex);
    {
        std::lock_guard lock(hudMutex);
        hudEnabled = true;
    }
    if (!hookInstalled) hookInstalled = ThreeLRHudInit::hook() == 0;
    if (!hookInstalled) {
        std::lock_guard lock(hudMutex);
        hudEnabled = false;
        snapshot = {};
    }
    return hookInstalled;
}

bool uninstallLoadingHud() noexcept {
    std::lock_guard lifecycle(lifecycleMutex);
    bool nativeBindingsExist;
    {
        std::lock_guard lock(hudMutex);
        hudEnabled = false;
        snapshot = {};
        // 原版控制器释放时仍可能执行 DLL 闭包的析构函数。
        nativeBindingsExist = bindingsRegistered;
    }
    if (hookInstalled) hookInstalled = !ThreeLRHudInit::unhook();
    return !nativeBindingsExist && !hookInstalled;
}

void publishLoadingHud(const LoadingHudSnapshot& next) noexcept {
    std::lock_guard lock(hudMutex);
    if (hudEnabled) {
        snapshot = next;
        snapshot.generation.activeMilliseconds = 0; // ETA is displayed only on the pause menu.
    }
}

} // namespace horizon::ui
