#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace horizon::ui {

enum class Language : std::uint8_t {
    Auto,
    English,
    Chinese,
    TraditionalChinese,
    Japanese,
    Korean,
    German,
    French,
    Spanish,
    Portuguese,
    Russian,
};

inline constexpr std::size_t languageCount = 11;
static_assert(static_cast<std::size_t>(Language::Russian) + 1 == languageCount);

inline constexpr std::array<char const*, languageCount> languageCodes{
    "auto", "en-US", "zh-CN", "zh-TW", "ja-JP", "ko-KR", "de-DE", "fr-FR", "es-ES", "pt-BR", "ru-RU",
};

// 已解析的游戏语言（永不为 Auto），在每次渲染帧发布 UI 快照前从 Minecraft I18n 更新。
inline std::atomic<Language> gameLanguage{Language::English};
inline std::atomic<Language> panelLanguage{Language::Auto};

inline Language effectiveLanguage(Language selection) noexcept {
    return selection == Language::Auto ? gameLanguage.load(std::memory_order_relaxed) : selection;
}

Language languageFromLocale(std::string_view locale) noexcept;
void updateGameLanguage(std::string_view locale) noexcept;

// 翻译键使用简体中文原文，因此 "High" 这类一词多义在不同上下文中不会混淆。
std::string_view localize(Language language, std::string_view zh, std::string_view en) noexcept;
std::string_view localize(std::string_view zh, std::string_view en) noexcept;

inline std::string_view localizePanel(bool open, Language draft, std::string_view zh, std::string_view en) noexcept {
    return open ? localize(draft, zh, en) : localize(zh, en);
}

inline bool usesEnglish(Language language) noexcept {
    return effectiveLanguage(language) == Language::English;
}

inline bool usesEnglish() noexcept {
    return usesEnglish(panelLanguage.load(std::memory_order_relaxed));
}

} // namespace horizon::ui
