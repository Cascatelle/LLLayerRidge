#include "pause_menu.hpp"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/ViewRequest.h"
#include "mc/client/gui/controls/UIPropertyBag.h"
#include "mc/client/gui/screens/TextEditScreenEventData.h"
#include "mc/client/gui/screens/controllers/PauseScreenController.h"
#include "mc/client/gui/screens/models/PauseScreenModel.h"
#include "mc/deps/core/string/StringHash.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace horizon::ui {
namespace {

constexpr auto always = [] { return true; };
std::mutex lifecycleMutex;
std::recursive_mutex uiMutex;
PauseMenuCallbacks callbacks;
bool initHooked{}, callbacksRegistered{};

constexpr ::ui::ViewRequest refresh() noexcept {
    return static_cast<::ui::ViewRequest>(static_cast<unsigned>(::ui::ViewRequest::ConsumeEvent) |
                                          static_cast<unsigned>(::ui::ViewRequest::Refresh));
}

std::optional<PauseMenuSnapshot> read() noexcept {
    try { return callbacks.read ? callbacks.read() : std::nullopt; }
    catch (...) { return std::nullopt; }
}

struct DebugField {
    const char* action;
    const char* label;
    const char* zh;
    const char* en;
    bool PauseMenuDebugOptions::*member;
    bool inverted{};
};

constexpr std::array fields{
    DebugField{"button.3lr_debug_ready", "#3lr_debug_ready", "实验：新版覆盖就绪规则", "Experimental: new coverage readiness", &PauseMenuDebugOptions::debugLegacyReady, true},
    DebugField{"button.3lr_debug_error", "#3lr_debug_error", "旧版投影误差", "Legacy projected error", &PauseMenuDebugOptions::debugLegacyProjectedError},
    DebugField{"button.3lr_debug_prefetch", "#3lr_debug_prefetch", "禁用缓存预取", "Disable cache prefetch", &PauseMenuDebugOptions::debugDisableCachedPrefetch},
    DebugField{"button.3lr_debug_import", "#3lr_debug_import", "禁用按需存档导入", "Disable demand import", &PauseMenuDebugOptions::debugDisableDemandImport},
};

constexpr char radiusSlider[] = "3lr_settings_radius_slider";
constexpr char radiusInput[] = "3lr_settings_radius_input";
constexpr auto radiusSpan = static_cast<float>(kMaxRadiusChunks - kMinRadiusChunks);

struct HudPosition {
    LoadingHudPosition position;
    const char* zh;
    const char* en;
};

constexpr std::array hudPositions{
    HudPosition{LoadingHudPosition::Off, "关闭", "Off"},
    HudPosition{LoadingHudPosition::UpperLeft, "左上", "Upper left"},
    HudPosition{LoadingHudPosition::UpperCenter, "上方居中", "Upper center"},
    HudPosition{LoadingHudPosition::UpperRight, "右上", "Upper right"},

};

std::optional<unsigned> parseRadius(std::string_view input) noexcept {
    if (input.empty()) return std::nullopt;
    unsigned value{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < kMinRadiusChunks || value > kMaxRadiusChunks)
        return std::nullopt;
    return value;
}

struct ControlForm {
    enum class Notice { Draft, Queued, Partial, Busy, Unchanged };
    enum class GenerationNotice { None, GenerateQueued, StopQueued, Busy, NoWorld, AlreadyRunning, NotRunning };
    enum class Section { Lod, Display, Generation, Diagnostics };
    struct Draft {
        bool enabled{};
        bool hiZ{};
        unsigned radius{kMinRadiusChunks};
        LoadingHudPosition hud{LoadingHudPosition::UpperLeft};
        PauseMenuDebugOptions debug{};
    } initial{}, draft{};
    Notice notice{};
    GenerationNotice generationNotice{};
    std::chrono::steady_clock::time_point generationNoticeUntil{};
    Section section{};
    std::string radiusText;
    bool registered{}, open{}, english{}, queuedAny{}, radiusValid{true};

    const char* tr(const char* zh, const char* en) const { return english ? en : zh; }
    const char* onOff(bool value) const { return value ? tr("开", "On") : tr("关", "Off"); }
    bool available() const { return registered && callbacks.read && (callbacks.submit || callbacks.submitDebug); }
    bool active(Section target) const { return available() && open && section == target; }

    void show() {
        if (!available() || open) return;
        if (const auto snapshot = read()) {
            initial = draft = {snapshot->settings.enabled, snapshot->settings.hiZ,
                std::clamp(snapshot->settings.radius, kMinRadiusChunks, kMaxRadiusChunks),
                snapshot->settings.loadingHudPosition, snapshot->debug};
            radiusText = std::to_string(draft.radius);
            radiusValid = true;
            section = callbacks.submit ? Section::Lod : Section::Diagnostics;
            english = snapshot->settings.english;
            notice = Notice::Draft;
            generationNotice = GenerationNotice::None;
            queuedAny = false;
            open = true;
        }
    }

    std::size_t hudIndex() const {
        const auto it = std::find_if(hudPositions.begin(), hudPositions.end(),
            [this](const HudPosition& choice) { return choice.position == draft.hud; });
        return it == hudPositions.end() ? 1u : static_cast<std::size_t>(it - hudPositions.begin());
    }

    void slideRadius(float fraction) {
        if (!active(Section::Lod) || !callbacks.submit || !std::isfinite(fraction)) return;
        // 原版连续滑块使用 [0, 1]；输入框与滑块共享按 1 区块取整的草稿。
        const auto radius = kMinRadiusChunks + static_cast<unsigned>(std::lround(
            std::clamp(fraction, 0.0F, 1.0F) * radiusSpan));
        if (radiusValid && radius == draft.radius) return;
        radiusText = std::to_string(radius);
        draft.radius = radius;
        radiusValid = true;
        notice = Notice::Draft;
    }

    void typeRadius(std::string input) {
        if (!active(Section::Lod) || !callbacks.submit || input == radiusText) return;
        radiusText = std::move(input);
        const auto radius = parseRadius(radiusText);
        radiusValid = radius.has_value();
        if (radius) draft.radius = *radius;
        notice = Notice::Draft;
    }

    void apply() noexcept {
        if (!available() || !open || !radiusValid || notice == Notice::Queued) return;
        const bool enabledChanged = draft.enabled != initial.enabled;
        const bool hiZChanged = draft.hiZ != initial.hiZ;
        const bool radiusChanged = draft.radius != initial.radius;
        const bool hudChanged = draft.hud != initial.hud;
        const bool settingsChanged = enabledChanged || hiZChanged || radiusChanged || hudChanged;
        const bool debugChanged = draft.debug != initial.debug;
        if (!settingsChanged && !debugChanged) {
            notice = queuedAny ? Notice::Queued : Notice::Unchanged;
            return;
        }

        bool settingsAccepted = !settingsChanged;
        bool debugAccepted = !debugChanged;
        if (auto snapshot = read()) {
            // 只把本页改动合入最新快照，不回写打开页面时的隐藏设置。
            if (settingsChanged && callbacks.submit) {
                if (enabledChanged) snapshot->settings.enabled = draft.enabled;
                if (hiZChanged) snapshot->settings.hiZ = draft.hiZ;
                if (radiusChanged) snapshot->settings.radius = draft.radius;
                if (hudChanged) snapshot->settings.loadingHudPosition = draft.hud;
                try { settingsAccepted = callbacks.submit(PauseMenuAction::Apply, snapshot->settings, 0); }
                catch (...) {}
                if (settingsAccepted) {
                    // 仅标记本次已受理字段；保留其他草稿与独立队列重试。
                    initial.enabled = draft.enabled;
                    initial.hiZ = draft.hiZ;
                    initial.radius = draft.radius;
                    initial.hud = draft.hud;
                    queuedAny = true;
                }
            }
            // 两个队列独立受理；重试时只发送尚未受理的部分。
            if (debugChanged && callbacks.submitDebug) {
                for (const auto field : fields) {
                    if (draft.debug.*field.member != initial.debug.*field.member) {
                        snapshot->debug.*field.member = draft.debug.*field.member;
                    }
                }
                try { debugAccepted = callbacks.submitDebug(snapshot->debug); }
                catch (...) {}
                if (debugAccepted) {
                    initial.debug = draft.debug = snapshot->debug;
                    queuedAny = true;
                }
            }
        }
        notice = settingsAccepted && debugAccepted ? Notice::Queued : queuedAny ? Notice::Partial : Notice::Busy;
    }

    void reportGeneration(GenerationNotice next) noexcept {
        generationNotice = next;
        generationNoticeUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    }

    void submitGeneration(PauseMenuAction action) noexcept {
        if (!active(Section::Generation) || !callbacks.submit) return;
        const auto snapshot = read();
        if (!snapshot) return reportGeneration(GenerationNotice::Busy);
        if (!snapshot->generationEpoch) return reportGeneration(GenerationNotice::NoWorld);
        const bool running = snapshot->progress.state == GenerationState::Running;
        const bool stop = action == PauseMenuAction::Stop;
        if (stop && !running) return reportGeneration(GenerationNotice::NotRunning);
        if (!stop && running) return reportGeneration(GenerationNotice::AlreadyRunning);
        // Generate 使用已应用的设置，不提交草稿。
        bool accepted = false;
        try { accepted = callbacks.submit(action, snapshot->settings, snapshot->generationEpoch); }
        catch (...) {}
        reportGeneration(!accepted ? GenerationNotice::Busy :
            stop ? GenerationNotice::StopQueued : GenerationNotice::GenerateQueued);
    }

    std::string generationRadius() const {
        if (!active(Section::Generation)) return {};
        const auto snapshot = read();
        if (!snapshot) return {};
        return std::string(tr("已应用半径（区块）：", "Applied radius (chunks): ")) +
               std::to_string(snapshot->settings.radius);
    }

    std::string generationStatus() const {
        if (!active(Section::Generation)) return {};
        const auto snapshot = read();
        if (!snapshot) return tr("预生成：状态暂不可读", "Pre-gen: status unavailable");
        const auto& progress = snapshot->progress;
        const auto state = snapshot->generationEpoch ? progress.state : GenerationState::NoWorld;
        const char* status;
        switch (state) {
        case GenerationState::Running:
            status = progress.waitingForSimulation ? tr("等待游戏恢复模拟", "Waiting for game simulation") : tr("进行中", "Running");
            break;
        case GenerationState::Complete: status = tr("已完成", "Complete"); break;
        case GenerationState::Cancelled: status = tr("已停止", "Stopped"); break;
        case GenerationState::NoWorld: status = tr("没有活动远景会话", "No active LOD session"); break;
        case GenerationState::Unavailable: status = tr("需要单人世界", "Singleplayer required"); break;
        case GenerationState::Failed: status = tr("失败", "Failed"); break;
        default: status = tr("空闲", "Idle"); break;
        }
        std::string text = std::string(tr("预生成：", "Pre-gen: ")) + status;
        if (progress.total && (state == GenerationState::Running || state == GenerationState::Complete ||
                              state == GenerationState::Cancelled || state == GenerationState::Failed)) {
            text += tr("  |  3LR 缓存已提交或复用：", "  |  3LR cache committed or reused: ");
            text += std::to_string(progress.completed) + '/' + std::to_string(progress.total);
        }
        return text;
    }

    const char* generationFeedback() const {
        if (std::chrono::steady_clock::now() < generationNoticeUntil) {
            switch (generationNotice) {
            case GenerationNotice::GenerateQueued: return tr("生成请求已排队", "Generate request queued");
            case GenerationNotice::StopQueued: return tr("停止请求已排队", "Stop request queued");
            case GenerationNotice::Busy: return tr("请求未排队，请重试", "Request not queued; try again");
            case GenerationNotice::NoWorld: return tr("没有活动远景会话", "No active LOD session");
            case GenerationNotice::AlreadyRunning: return tr("正在预生成", "Generation already running");
            case GenerationNotice::NotRunning: return tr("没有正在运行的预生成", "No generation running");
            default: break;
            }
        }
        return tr("半径在远景页修改并应用", "Set and apply the radius in the LOD tab");
    }

    std::string status() const {
        if (!radiusValid) {
            return std::string(tr("请输入整数：", "Enter a whole number: ")) + std::to_string(kMinRadiusChunks) +
                   "–" + std::to_string(kMaxRadiusChunks);
        }
        switch (notice) {
        case Notice::Queued: return tr("请求已提交", "Request queued");
        case Notice::Partial: return tr("部分请求已提交，请重试", "Part queued; press Apply to retry");
        case Notice::Busy: return tr("未提交，请重试", "Not queued; try again");
        case Notice::Unchanged: return tr("没有更改", "No changes");
        default: return tr("应用前不会修改设置", "Changes are not applied until you press Apply");
        }
    }
};

LL_TYPE_INSTANCE_HOOK(ThreeLRPauseInit, ll::memory::HookPriority::Normal, PauseScreenController,
                      &PauseScreenController::$ctor, void*, std::shared_ptr<PauseScreenModel> model,
                      bool overlaySocialDrawerOnce) {
    auto* result = origin(model, overlaySocialDrawerOnce);
    if (!result || !model) return result;
    std::lock_guard lock(uiMutex);
    if (!callbacks.read || (!callbacks.submit && !callbacks.submitDebug)) return result;

    // 仅向已有暂停控制器注册界面数据和按钮，不创建或推入原生场景。
    try {
        const auto state = std::make_shared<ControlForm>();
        const auto button = [this](const char* id, auto callback) {
            registerButtonPressedHandler(_getNameId(id), [callback](UIPropertyBag*) {
                std::lock_guard lock(uiMutex);
                return callback();
            });
        };
        const auto label = [this](const char* id, auto text) {
            bindString(StringHash(id), [text] {
                std::lock_guard lock(uiMutex);
                return std::string(text());
            }, always);
        };
        // 即使中途注册失败，原生控制器也可能已持有 DLL 闭包。
        callbacksRegistered = true;
        bindBool(StringHash("#3lr_debug_available"), [state] {
            std::lock_guard lock(uiMutex);
            return state->available() && !state->open;
        }, always);
        bindBool(StringHash("#3lr_debug_open"), [state] {
            std::lock_guard lock(uiMutex);
            return state->available() && state->open;
        }, always);
        using Section = ControlForm::Section;
        const auto category = [this, state, &button](Section target, const char* action, const char* visible, bool diagnostics) {
            bindBool(StringHash(visible), [state, target, diagnostics] {
                std::lock_guard lock(uiMutex);
                return state->active(target) && (diagnostics ? callbacks.submitDebug != nullptr : callbacks.submit != nullptr);
            }, always);
            button(action, [state, target, diagnostics] {
                if (state->available() && state->open && (diagnostics ? callbacks.submitDebug != nullptr : callbacks.submit != nullptr))
                    state->section = target;
                return refresh();
            });
        };
        bindBool(StringHash("#3lr_settings_tabs"), [] {
            std::lock_guard lock(uiMutex);
            return callbacks.submit != nullptr;
        }, always);
        bindBool(StringHash("#3lr_debug_tab"), [] {
            std::lock_guard lock(uiMutex);
            return callbacks.submitDebug != nullptr;
        }, always);
        category(Section::Lod, "button.3lr_tab_lod", "#3lr_settings_controls", false);
        category(Section::Display, "button.3lr_tab_display", "#3lr_display_controls", false);
        category(Section::Generation, "button.3lr_tab_generation", "#3lr_generation_controls", false);
        category(Section::Diagnostics, "button.3lr_tab_diagnostics", "#3lr_debug_controls", true);
        label("#3lr_debug_title", [state] { return state->tr("3LR 远景设置", "3LR LOD Settings"); });
        label("#3lr_settings_enabled", [state] {
            return std::string(state->tr("启用远景", "Enable LOD")) + ": " + state->onOff(state->draft.enabled);
        });
        label("#3lr_tab_lod", [state] { return state->tr("远景", "LOD"); });
        label("#3lr_tab_display", [state] { return state->tr("显示", "Display"); });
        label("#3lr_tab_generation", [state] { return state->tr("预生成", "Pre-gen"); });
        label("#3lr_tab_diagnostics", [state] { return state->tr("诊断", "Diagnostics"); });
        label("#3lr_settings_hiz", [state] {
            return std::string(state->tr("Hi-Z 遮挡剔除", "Hi-Z occlusion")) + ": " + state->onOff(state->draft.hiZ);
        });
        label("#3lr_display_hud", [state] {
            return state->tr("加载状态位置", "Loading status position");
        });
        label("#3lr_display_hud_position", [state] {
            const auto position = hudPositions[state->hudIndex()];
            return state->tr(position.zh, position.en);
        });
        label("#3lr_settings_radius", [state] {
            return std::string(state->tr("半径（区块） ", "Radius (chunks) ")) + std::to_string(kMinRadiusChunks) +
                   "–" + std::to_string(kMaxRadiusChunks);
        });
        label("#3lr_settings_radius_text", [state] { return state->radiusText; });
        bindFloat(StringHash("#3lr_settings_radius_fraction"), [state] {
            std::lock_guard lock(uiMutex);
            return static_cast<float>(state->draft.radius - kMinRadiusChunks) / radiusSpan;
        }, always);
        label("#3lr_generation_radius", [state] { return state->generationRadius(); });
        label("#3lr_generation_status", [state] { return state->generationStatus(); });
        label("#3lr_generation_feedback", [state] { return state->generationFeedback(); });
        label("#3lr_generation_start", [state] { return state->tr("生成", "Generate"); });
        label("#3lr_generation_stop", [state] { return state->tr("停止", "Stop"); });
        button("button.3lr_generation_start", [state] { state->submitGeneration(PauseMenuAction::Generate); return refresh(); });
        button("button.3lr_generation_stop", [state] { state->submitGeneration(PauseMenuAction::Stop); return refresh(); });
        label("#3lr_debug_status", [state] { return state->status(); });
        label("#3lr_debug_apply", [state] { return state->tr("应用", "Apply"); });
        label("#3lr_debug_close", [state] { return state->tr("返回", "Back"); });
        const auto lodToggle = [&button, state](const char* action, bool ControlForm::Draft::*member) {
            button(action, [state, member] {
                if (state->active(Section::Lod) && callbacks.submit) {
                    auto& value = state->draft.*member;
                    value = !value;
                    state->notice = ControlForm::Notice::Draft;
                }
                return refresh();
            });
        };
        lodToggle("button.3lr_settings_enabled", &ControlForm::Draft::enabled);
        lodToggle("button.3lr_settings_hiz", &ControlForm::Draft::hiZ);
        const auto hudStep = [state](std::size_t step) {
            if (state->active(Section::Display) && callbacks.submit) {
                state->draft.hud = hudPositions[(state->hudIndex() + step) % hudPositions.size()].position;
                state->notice = ControlForm::Notice::Draft;
            }
            return refresh();
        };
        button("button.3lr_hud_prev", [hudStep] { return hudStep(hudPositions.size() - 1); });
        button("button.3lr_hud_next", [hudStep] { return hudStep(1); });
        registerSliderChangedEventHandler(_getNameId(radiusSlider), [state](int, float fraction) {
            std::lock_guard lock(uiMutex);
            state->slideRadius(fraction);
            return refresh();
        });
        const auto textEdit = [state](TextEditScreenEventData& event, int) {
            std::lock_guard lock(uiMutex);
            if (!state->active(Section::Lod) || !callbacks.submit) return ::ui::ViewRequest::ConsumeEvent;
            const auto* properties = event.properties;
            if (!properties) return ::ui::ViewRequest::ConsumeEvent;
            // common.text_edit_box_label 将原版可编辑文本放在 #item_name 属性。
            const auto& value = properties->mJsonValue.get()["#item_name"];
            if (value.isString()) state->typeRadius(value.asString(""));
            return refresh();
        };
        registerTextEditChangedEventHandler(_getNameId(radiusInput), textEdit);
        registerTextEditFinishedEventHandler(_getNameId(radiusInput), textEdit);
        for (const auto field : fields) {
            label(field.label, [state, field] {
                return std::string(state->tr(field.zh, field.en)) + ": " +
                       state->onOff((state->draft.debug.*field.member) != field.inverted);
            });
            button(field.action, [state, field] {
                if (state->active(Section::Diagnostics) && callbacks.submitDebug) {
                    auto& value = state->draft.debug.*field.member;
                    value = !value;
                    state->notice = ControlForm::Notice::Draft;
                }
                return refresh();
            });
        }
        button("button.3lr_debug_open", [state] { state->show(); return refresh(); });
        button("button.3lr_debug_apply", [state] { state->apply(); return refresh(); });
        button("button.3lr_debug_close", [state] { state->open = false; return refresh(); });
        button("button.3lr_debug_blocked", [] { return ::ui::ViewRequest::ConsumeEvent; });
        state->registered = true;
    } catch (...) {
        // 原版暂停菜单仍可使用；本页绑定保持隐藏。
    }
    return result;
}

} // namespace

bool installPauseMenu(PauseMenuCallbacks next) {
    if (!next.read || (!next.submit && !next.submitDebug)) return false;
    std::lock_guard lifecycle(lifecycleMutex);
    std::lock_guard lock(uiMutex);
    if (!initHooked) initHooked = ThreeLRPauseInit::hook() == 0;
    if (!initHooked) return false;
    callbacks = next;
    return true;
}

bool uninstallPauseMenu() noexcept {
    std::lock_guard lifecycle(lifecycleMutex);
    bool nativeCallbacksExist;
    {
        std::lock_guard lock(uiMutex);
        callbacks = {};
        // 暂停控制器持有 DLL 闭包，注册后不允许热卸载。
        nativeCallbacksExist = callbacksRegistered;
    }
    if (initHooked) initHooked = !ThreeLRPauseInit::unhook();
    return !nativeCallbacksExist && !initHooked;
}

} // namespace horizon::ui
