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
};

constexpr std::array fields{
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
    struct Draft : PanelSettings {
        PauseMenuDebugOptions debug{};
    } initial{}, draft{};
    QualityPreset preset{QualityPreset::Balanced};
    Notice notice{};
    GenerationNotice generationNotice{};
    std::chrono::steady_clock::time_point generationNoticeUntil{};
    Section section{};
    std::string radiusText;
    bool registered{}, open{}, queuedAny{}, radiusValid{true};

    const char* tr(const char* zh, const char* en) const { return draft.english ? en : zh; }
    const char* onOff(bool value) const { return value ? tr("开", "On") : tr("关", "Off"); }
    bool available() const { return registered && callbacks.read && (callbacks.submit || callbacks.submitDebug); }
    bool active(Section target) const { return available() && open && section == target; }

    void show() {
        if (!available() || open) return;
        if (const auto snapshot = read()) {
            initial = draft = {snapshot->settings, snapshot->debug};
            preset = qualityPreset(draft);
            radiusText = std::to_string(draft.radius);
            radiusValid = true;
            section = callbacks.submit ? Section::Lod : Section::Diagnostics;
            notice = Notice::Draft;
            generationNotice = GenerationNotice::None;
            queuedAny = false;
            open = true;
        }
    }

    std::size_t hudIndex() const {
        const auto it = std::find_if(hudPositions.begin(), hudPositions.end(),
            [this](const HudPosition& choice) { return choice.position == draft.loadingHudPosition; });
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
        preset = QualityPreset::Custom;
        radiusValid = true;
        notice = Notice::Draft;
    }

    void typeRadius(std::string input) {
        if (!active(Section::Lod) || !callbacks.submit || input == radiusText) return;
        radiusText = std::move(input);
        const auto radius = parseRadius(radiusText);
        radiusValid = radius.has_value();
        if (radius && *radius != draft.radius) {
            draft.radius = *radius;
            preset = QualityPreset::Custom;
        }
        notice = Notice::Draft;
    }

    void apply() noexcept {
        if (!available() || !open || !radiusValid || notice == Notice::Queued) return;
        const bool settingsChanged = static_cast<const PanelSettings&>(draft) != initial;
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
                try { settingsAccepted = callbacks.submit(PauseMenuAction::Apply, initial, draft, 0); }
                catch (...) {}
                if (settingsAccepted) {
                    static_cast<PanelSettings&>(initial) = draft;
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
        try { accepted = callbacks.submit(action, snapshot->settings, snapshot->settings, snapshot->generationEpoch); }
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
        label("#3lr_tab_display", [state] { return state->tr("画质", "Quality"); });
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
        const auto lodToggle = [&button, state](const char* action, bool PanelSettings::*member) {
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
        struct Choice { const char* zh; const char* en; };
        const auto choice = [&](Section section, const char* id, Choice title, auto choices,
                                auto index, auto select, bool presetMember = false) {
            const auto binding = std::string("#3lr_") + id;
            const auto action = std::string("button.3lr_") + id;
            label(binding.c_str(), [state, title, choices, index] {
                const auto i = index(*state);
                const Choice value = i < choices.size() ? choices[i] : Choice{"自定义", "Custom"};
                return std::string(state->tr(title.zh, title.en)) + ": " + state->tr(value.zh, value.en);
            });
            button(action.c_str(), [state, section, choices, index, select, presetMember] {
                if (state->active(section) && callbacks.submit) {
                    const auto i = index(*state);
                    select(*state, i < choices.size() ? (i + 1) % choices.size() : 0);
                    if (presetMember) state->preset = QualityPreset::Custom;
                    state->notice = ControlForm::Notice::Draft;
                }
                return refresh();
            });
        };
        const auto indexOf = [](const auto& choices, auto value) {
            return static_cast<std::size_t>(std::ranges::find(choices, value) - choices.begin());
        };
        const auto lod = Section::Lod, quality = Section::Display;
        choice(lod, "preset", {"画面预设", "Preset"},
            std::array{Choice{"低配","Low"}, Choice{"均衡","Balanced"}, Choice{"高画质","High"}, Choice{"自定义","Custom"}},
            [](auto& f) { return unsigned(f.preset); },
            [](auto& f, auto i) {
                f.preset = QualityPreset(i);
                if (f.preset == QualityPreset::Custom) return;
                applyPreset(f.draft, f.preset);
                f.radiusText = std::to_string(f.draft.radius);
                f.radiusValid = true;
            });
        choice(lod, "detail", {"远景细节", "Terrain detail"},
            std::array{Choice{"低","Low"}, Choice{"中","Medium"}, Choice{"高","High"}, Choice{"极高","Ultra"}},
            [indexOf](auto& f) { return indexOf(detailLevels, ThresholdPair{f.draft.subdividePxSq, f.draft.coarsenPxSq}); },
            [](auto& f, auto i) {
                f.draft.subdividePxSq = detailLevels[i].first;
                f.draft.coarsenPxSq = detailLevels[i].second;
            }, true);
        choice(lod, "vram", {"显存策略", "VRAM budget"},
            std::array{Choice{"省显存","Low"}, Choice{"自动","Auto"}, Choice{"宽裕","High"}},
            [](auto& f) { return unsigned(f.draft.quality.vramBudgetMode); },
            [](auto& f, auto i) { f.draft.quality.vramBudgetMode = render::v2::VramBudgetMode(i); }, true);
        choice(lod, "upload", {"加载流畅度", "Upload budget"},
            std::array{Choice{"防掉帧","Smooth"}, Choice{"均衡","Balanced"}, Choice{"加载优先","Fast"}},
            [](auto& f) { return unsigned(f.draft.quality.uploadBudgetMode); },
            [](auto& f, auto i) { f.draft.quality.uploadBudgetMode = render::v2::UploadBudgetMode(i); }, true);
        choice(lod, "workers", {"建网格线程（重进世界生效）", "Mesh workers (re-enter world)"},
            std::array{Choice{"1","1"}, Choice{"2","2"}, Choice{"3","3"}, Choice{"4","4"}},
            [](auto& f) { return f.draft.meshWorkers - 1; },
            [](auto& f, auto i) { f.draft.meshWorkers = unsigned(i + 1); });
        choice(quality, "fog", {"雾气范围", "Fog range"},
            std::array{Choice{"近","Near"}, Choice{"标准","Standard"}, Choice{"远","Far"}, Choice{"极远","Very far"}},
            [indexOf](auto& f) { return indexOf(fogLevels, ThresholdPair{f.draft.fogStart, f.draft.fogEnd}); },
            [](auto& f, auto i) { f.draft.fogStart = fogLevels[i].first; f.draft.fogEnd = fogLevels[i].second; });
        choice(quality, "ao", {"接触阴影", "Contact shadows (AO)"},
            std::array{Choice{"关闭","Off"}, Choice{"柔和","Soft"}, Choice{"标准","Standard"}, Choice{"浓郁","Strong"}},
            [indexOf](auto& f) { return indexOf(aoLevels, f.draft.quality.aoStrength); },
            [](auto& f, auto i) { f.draft.quality.aoStrength = aoLevels[i]; }, true);
        choice(quality, "leaves", {"远景树叶", "Leaves"},
            std::array{Choice{"跟随游戏","Follow game"}, Choice{"透明镂空","Cutout"}, Choice{"不透明","Opaque"}},
            [](auto& f) { return unsigned(f.draft.leavesMode); },
            [](auto& f, auto i) { f.draft.leavesMode = LeavesMode(i); }, true);
        const auto qualityToggle = [&](const char* id, Choice title, Choice off, Choice on, bool render::v2::QualityOptions::*field) {
            choice(quality, id, title, std::array{off, on},
                [field](auto& f) { return unsigned(f.draft.quality.*field); },
                [field](auto& f, auto i) { f.draft.quality.*field = i != 0; }, true);
        };
        qualityToggle("filter", {"纹理过滤","Terrain filter"}, {"性能","Single tap"}, {"标准","Two taps"}, &render::v2::QualityOptions::twoTapTerrainFilter);
        qualityToggle("sharpen", {"细节锐化","Detail sharpen"}, {"关","Off"}, {"开","On"}, &render::v2::QualityOptions::detailSharpen);
        qualityToggle("water", {"水面品质","Water"}, {"简约","Simple"}, {"标准","Standard"}, &render::v2::QualityOptions::fancyWater);
        constexpr std::array brightness{0.10F, 0.15F, 0.20F, 0.24F, 0.30F, 0.40F, 0.50F, 0.60F, 0.70F, 0.80F, 0.90F, 1.00F};
        choice(quality, "radiance", {"灵动视效亮度","Vibrant Visuals brightness"},
            std::array{Choice{"0.10","0.10"}, Choice{"0.15","0.15"}, Choice{"0.20","0.20"}, Choice{"0.24","0.24"},
                       Choice{"0.30","0.30"}, Choice{"0.40","0.40"}, Choice{"0.50","0.50"}, Choice{"0.60","0.60"},
                       Choice{"0.70","0.70"}, Choice{"0.80","0.80"}, Choice{"0.90","0.90"}, Choice{"1.00","1.00"}},
            [indexOf, brightness](auto& f) { return indexOf(brightness, f.draft.hdrRadianceScale); },
            [brightness](auto& f, auto i) { f.draft.hdrRadianceScale = brightness[i]; });
        choice(quality, "language", {"面板语言","Language"},
            std::array{Choice{"简体中文","简体中文"}, Choice{"English","English"}},
            [](auto& f) { return unsigned(f.draft.english); },
            [](auto& f, auto i) { f.draft.english = i != 0; });
        const auto hudStep = [state](std::size_t step) {
            if (state->active(Section::Display) && callbacks.submit) {
                state->draft.loadingHudPosition = hudPositions[(state->hudIndex() + step) % hudPositions.size()].position;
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
                       state->onOff(state->draft.debug.*field.member);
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
