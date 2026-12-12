#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace horizon::playback_compat {

struct RecordedWorldCache {
    std::uint64_t worldHash{};
    std::int32_t dimension{};
    std::string fileName;

    bool operator==(const RecordedWorldCache&) const = default;
};

struct Snapshot {
    bool available{};
    bool recording{};
    bool recordingPaused{};
    bool replayActive{};
    bool exporting{};
    bool catchingUp{};
    std::uint64_t seekGeneration{};
    std::uint64_t overrideGeneration{};
    std::optional<RecordedWorldCache> activeOverride;
};

class PlaybackCompat {
public:
    PlaybackCompat() = default;
    ~PlaybackCompat() noexcept;

    PlaybackCompat(const PlaybackCompat&) = delete;
    PlaybackCompat& operator=(const PlaybackCompat&) = delete;

    Snapshot poll() noexcept;
    bool recordWorldCache(
        std::uint64_t worldHash,
        std::int32_t dimension,
        const std::filesystem::path& dbPath
    ) noexcept;
    void shutdown() noexcept;

private:
    static void onRecordCallback(void* userData, const void* rawRecord) noexcept;
    static void onResetCallback(void* userData) noexcept;
    void resetDetached() noexcept;

    const void* api_{};
    std::uint32_t channelHandle_{};
    bool hasTriedAttach_{};
    std::chrono::steady_clock::time_point lastAttachAttempt_{};

    Snapshot lastSnapshot_{};
    std::optional<RecordedWorldCache> lastSent_;
    std::optional<RecordedWorldCache> activeOverride_;
    std::uint64_t overrideGeneration_{};

    std::mutex callbackMutex_;
    bool pendingReset_{};
    std::optional<RecordedWorldCache> pendingOverride_;
};

} // namespace horizon::playback_compat
