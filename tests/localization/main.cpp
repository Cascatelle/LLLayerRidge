#include "game_language.hpp"
#include "translation_entry.hpp"

#include <array>
#include <cstddef>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string_view>

namespace {

using horizon::ui::Language;
using horizon::ui::detail::TranslationEntry;

void check(bool condition, char const* what) {
    if (!condition) throw std::runtime_error(what);
}

std::size_t placeholderCount(std::string_view text) {
    std::size_t count{};
    for (std::size_t i = 0; i + 1 < text.size(); ++i) {
        if (text[i] == '{' && text[i + 1] == '}') ++count;
    }
    return count;
}

} // namespace

int main() {
    try {
        using horizon::ui::languageFromLocale;
        check(languageFromLocale("zh_CN") == Language::Chinese, "zh_CN should map to Simplified Chinese");
        check(languageFromLocale("zh_TW") == Language::TraditionalChinese,
              "zh_TW should map to Traditional Chinese");
        check(languageFromLocale("zh-Hant") == Language::TraditionalChinese,
              "zh-Hant should map to Traditional Chinese");
        check(languageFromLocale("en_US") == Language::English, "en_US should map to English");
        check(languageFromLocale("ja_JP") == Language::Japanese, "ja_JP should map to Japanese");
        check(languageFromLocale("ko_KR") == Language::Korean, "ko_KR should map to Korean");
        check(languageFromLocale("de_DE") == Language::German, "de_DE should map to German");
        check(languageFromLocale("fr_FR") == Language::French, "fr_FR should map to French");
        check(languageFromLocale("es_ES") == Language::Spanish, "es_ES should map to Spanish");
        check(languageFromLocale("pt_BR") == Language::Portuguese, "pt_BR should map to Portuguese");
        check(languageFromLocale("ru_RU") == Language::Russian, "ru_RU should map to Russian");
        check(languageFromLocale("xx_YY") == Language::English, "unknown locales should fall back to English");

        horizon::ui::updateGameLanguage("ja_JP");
        check(horizon::ui::effectiveLanguage(Language::Auto) == Language::Japanese,
              "Auto should resolve to the detected game language");
        check(horizon::ui::effectiveLanguage(Language::German) == Language::German,
              "manual selection should override the detected game language");

        check(horizon::ui::localize(Language::Chinese, "中文", "English") == "中文",
              "Chinese should return the Chinese source text");
        check(horizon::ui::localize(Language::English, "中文", "English") == "English",
              "English should return the English source text");
        check(horizon::ui::localize(Language::Japanese, "不存在的键", "Fallback") == "Fallback",
              "missing translation keys should fall back to English");

        const auto eta = horizon::ui::localize(Language::Japanese, "预计剩余：约 {} 分 {} 秒", "ETA: ~{}m {}s");
        check(eta != "ETA: ~{}m {}s", "Japanese ETA should use a translated format string");
        check(placeholderCount(eta) == 2, "translated ETA must keep both format placeholders");

        horizon::ui::panelLanguage.store(Language::German, std::memory_order_relaxed);
        using horizon::ui::localizePanel;
        check(localizePanel(true, Language::English, "3LR 远景设置", "3LR Settings") == "3LR Settings" &&
                  localizePanel(true, Language::Chinese, "返回", "Back") == "返回" &&
                  localizePanel(false, Language::Chinese, "返回", "Back") == horizon::ui::localize("返回", "Back") &&
                  horizon::ui::panelLanguage.load(std::memory_order_relaxed) == Language::German,
              "The open form must preview the draft language without applying it to the panel or logs");
        check(horizon::ui::localize("自动", "Auto") ==
                  horizon::ui::localize(Language::German, "自动", "Auto"),
              "the two-argument localize overload should use panelLanguage");

        const std::array tables{
            horizon::ui::detail::traditionalChineseTranslations(),
            horizon::ui::detail::japaneseTranslations(),
            horizon::ui::detail::koreanTranslations(),
            horizon::ui::detail::germanTranslations(),
            horizon::ui::detail::frenchTranslations(),
            horizon::ui::detail::spanishTranslations(),
            horizon::ui::detail::portugueseTranslations(),
            horizon::ui::detail::russianTranslations(),
        };
        const auto expected = tables.front().size();
        check(expected > 0, "translation tables must not be empty");
        for (const auto table : tables) {
            check(table.size() == expected, "all translation tables must contain the same number of keys");
            for (std::size_t i = 0; i < table.size(); ++i) {
                check(table[i].key != nullptr && table[i].key[0] != '\0', "translation keys must be non-empty");
                check(table[i].value != nullptr && table[i].value[0] != '\0', "translations must be non-empty");
                if (i > 0) {
                    check(std::string_view(table[i - 1].key) < std::string_view(table[i].key),
                          "translation tables must be strictly sorted by key");
                }
            }
        }
        std::cout << "PASS localization locale mapping, fallback, format placeholders and 8 sorted tables\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "localization_tests: " << error.what() << '\n';
        return 1;
    }
}
