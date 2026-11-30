#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <memory>
#include <optional>
#include <cstdint>

namespace horizon::ui {

enum class GenerationState { Idle, Running, Complete, Cancelled, NoWorld, Unavailable, Failed };
enum class MenuCommand { Save, Generate, Stop };
struct MenuAction { MenuCommand command; unsigned radius; std::int64_t epoch; };
struct GenerationProgress {
    GenerationState state{};
    unsigned completed{}, total{}, radius{};
    bool operator==(const GenerationProgress&) const = default;
};

class SettingsMenu {
public:
    static constexpr unsigned kMinRadiusChunks = 16;
    static constexpr unsigned kMaxRadiusChunks = 4096;
    static constexpr unsigned kBlocksPerChunk = 16;

    explicit SettingsMenu(struct CacheLibrary library);
    ~SettingsMenu() noexcept;

    SettingsMenu(const SettingsMenu&) = delete;
    SettingsMenu& operator=(const SettingsMenu&) = delete;
    SettingsMenu(SettingsMenu&&) = delete;
    SettingsMenu& operator=(SettingsMenu&&) = delete;

    // Non-blocking: opens or activates the modeless settings window on a dedicated UI thread.
    // The radius is clamped to [kMinRadiusChunks, kMaxRadiusChunks].
    void show(HWND owner, unsigned radius, std::int64_t epoch);
    void syncRadius(unsigned radius);

    [[nodiscard]] std::optional<MenuAction> takeAction();
    void saveResult(unsigned applied, bool success);
    void setProgress(GenerationProgress progress, std::int64_t epoch);

    // Thread-safe idempotent shutdown: closes the UI window, joins the UI thread,
    // and unregisters the window class for safe mod unload.
    void close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::ui
