#pragma once

#include "horizon/lod_storage/cache_library.hpp"
#include <Windows.h>
#include <functional>
#include <future>

namespace horizon::ui {
struct CacheLibrary {
    std::filesystem::path root;
    std::function<std::filesystem::path()> current;
    std::function<std::future<void>(const std::string &source, const std::string &target)> submit;
};
// The modeless dialog and all child controls belong to the settings UI thread.
HWND openCachePanel(HWND parent, const CacheLibrary &library);
} // namespace horizon::ui
