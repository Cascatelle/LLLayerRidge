#pragma once

#include <atomic>
#include <string_view>

namespace horizon::ui {

enum class Language { Auto, English, Chinese };

constexpr bool isChineseLocale(std::string_view locale) noexcept {
    return locale.size() >= 2 && (locale[0] == 'z' || locale[0] == 'Z') &&
        (locale[1] == 'h' || locale[1] == 'H') &&
        (locale.size() == 2 || locale[2] == '_' || locale[2] == '-');
}

inline std::atomic_bool gameUsesEnglish{true};
inline std::atomic<Language> panelLanguage{Language::Auto};

inline void updateGameLanguage(std::string_view locale) noexcept {
    gameUsesEnglish.store(!isChineseLocale(locale), std::memory_order_relaxed);
}

inline bool usesEnglish(Language language) noexcept {
    return language == Language::English ||
        (language == Language::Auto && gameUsesEnglish.load(std::memory_order_relaxed));
}

inline bool usesEnglish() noexcept {
    return usesEnglish(panelLanguage.load(std::memory_order_relaxed));
}

} // namespace horizon::ui
