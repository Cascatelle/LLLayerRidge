#include "game_language.hpp"

#include "translation_entry.hpp"

#include <algorithm>
#include <cctype>
#include <span>

namespace horizon::ui {
namespace {

bool startsWith(std::string_view value, std::string_view prefix) noexcept {
    return value.size() >= prefix.size() &&
        std::equal(prefix.begin(), prefix.end(), value.begin(), [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        });
}

std::span<detail::TranslationEntry const> translationsFor(Language language) noexcept {
    switch (language) {
    case Language::TraditionalChinese:
        return detail::traditionalChineseTranslations();
    case Language::Japanese:
        return detail::japaneseTranslations();
    case Language::Korean:
        return detail::koreanTranslations();
    case Language::German:
        return detail::germanTranslations();
    case Language::French:
        return detail::frenchTranslations();
    case Language::Spanish:
        return detail::spanishTranslations();
    case Language::Portuguese:
        return detail::portugueseTranslations();
    case Language::Russian:
        return detail::russianTranslations();
    default:
        return {};
    }
}

} // namespace

Language languageFromLocale(std::string_view locale) noexcept {
    if (startsWith(locale, "zh")) {
        if (startsWith(locale, "zh-tw") || startsWith(locale, "zh_tw") ||
            startsWith(locale, "zh-hk") || startsWith(locale, "zh_hk") ||
            startsWith(locale, "zh-hant") || startsWith(locale, "zh_hant") ||
            startsWith(locale, "zh-mo") || startsWith(locale, "zh_mo")) {
            return Language::TraditionalChinese;
        }
        return Language::Chinese;
    }
    if (startsWith(locale, "en")) return Language::English;
    if (startsWith(locale, "ja")) return Language::Japanese;
    if (startsWith(locale, "ko")) return Language::Korean;
    if (startsWith(locale, "de")) return Language::German;
    if (startsWith(locale, "fr")) return Language::French;
    if (startsWith(locale, "es")) return Language::Spanish;
    if (startsWith(locale, "pt")) return Language::Portuguese;
    if (startsWith(locale, "ru")) return Language::Russian;
    return Language::English;
}

void updateGameLanguage(std::string_view locale) noexcept {
    gameLanguage.store(languageFromLocale(locale), std::memory_order_relaxed);
}

std::string_view localize(Language language, std::string_view zh, std::string_view en) noexcept {
    language = effectiveLanguage(language);
    if (language == Language::Chinese) return zh;
    if (language == Language::English) return en;
    const auto entries = translationsFor(language);
    const auto it = std::lower_bound(entries.begin(), entries.end(), zh,
        [](detail::TranslationEntry const& entry, std::string_view key) {
            return std::string_view(entry.key) < key;
        });
    if (it != entries.end() && zh == it->key) return it->value;
    return en;
}

std::string_view localize(std::string_view zh, std::string_view en) noexcept {
    return localize(panelLanguage.load(std::memory_order_relaxed), zh, en);
}

} // namespace horizon::ui
