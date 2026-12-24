#pragma once

#include <span>

namespace horizon::ui::detail {

struct TranslationEntry {
    char const* key;
    char const* value;
};

// 每张表按 key 的 UTF-8 字节序排序，供 std::string_view 二分查找。
std::span<TranslationEntry const> traditionalChineseTranslations() noexcept;
std::span<TranslationEntry const> japaneseTranslations() noexcept;
std::span<TranslationEntry const> koreanTranslations() noexcept;
std::span<TranslationEntry const> germanTranslations() noexcept;
std::span<TranslationEntry const> frenchTranslations() noexcept;
std::span<TranslationEntry const> spanishTranslations() noexcept;
std::span<TranslationEntry const> portugueseTranslations() noexcept;
std::span<TranslationEntry const> russianTranslations() noexcept;

} // namespace horizon::ui::detail
