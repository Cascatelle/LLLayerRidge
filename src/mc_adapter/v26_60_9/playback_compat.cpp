#include "playback_compat.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace horizon::playback_compat {
namespace {

constexpr std::uint32_t PLAYBACK_API_VERSION = 1u;
constexpr std::uint32_t PLAYBACK_MOD_DATA_MAX_RECORD_SIZE = 16384u;
constexpr std::uint32_t PLAYBACK_CHANNEL_STATE = 0u;

constexpr std::uint32_t kWorldCacheMagic = 0x334C5243u; // "3LRC"
constexpr std::uint32_t kWorldCacheVersion = 1u;
constexpr std::size_t kWorldCacheHeaderSize = 24u;

struct ScopedModuleRef {
    HMODULE mod{};

    ScopedModuleRef() noexcept {
        if (!GetModuleHandleExW(0, L"playback.dll", &mod)) mod = nullptr;
    }
    ~ScopedModuleRef() noexcept {
        if (mod) FreeLibrary(mod);
    }
    ScopedModuleRef(const ScopedModuleRef&) = delete;
    ScopedModuleRef& operator=(const ScopedModuleRef&) = delete;
};

enum PlaybackStateFlags : std::uint32_t {
    RECORDING = 1u << 0,
    RECORDING_PAUSED = 1u << 1,
    REPLAY_ACTIVE = 1u << 2,
    REPLAY_PAUSED = 1u << 3,
    EXPORTING = 1u << 4,
    CATCHING_UP = 1u << 9,
};

struct PlaybackState {
    std::uint32_t structSize;
    std::uint32_t apiVersion;
    std::uint32_t flags;
    std::uint32_t cameraMode;
    std::int32_t playheadTick;
    std::int32_t totalTicks;
    float replaySpeed;
    float tickAlpha;
    double replayTimeSeconds;
    std::int64_t currentTick;
    std::int64_t followedActorRuntimeId;
    std::int64_t recordedPlayerRuntimeId;
    std::uint64_t seekGeneration;
};

static_assert(sizeof(PlaybackState) == 72);

struct PlaybackRecord {
    std::uint32_t structSize;
    std::uint32_t flags;
    std::int64_t tick;
    std::int64_t actorRuntimeId;
    std::uint32_t channelVersion;
    std::uint32_t size;
    std::uint8_t const* data;
};

static_assert(sizeof(PlaybackRecord) == 40);

struct PlaybackChannelDesc {
    std::uint32_t structSize;
    std::uint32_t kind;
    std::uint32_t version;
    std::uint32_t reserved0;
    char const* name;
    void* userData;
    void (*onRecord)(void* userData, const void* rawRecord);
    void (*onReset)(void* userData);
};

static_assert(sizeof(PlaybackChannelDesc) == 48);

struct PlaybackApiV1 {
    std::uint32_t structSize;
    std::uint32_t apiVersion;
    bool (*getState)(PlaybackState* outState);
    std::uint32_t (*registerChannel)(PlaybackChannelDesc const* desc);
    void (*unregisterChannel)(std::uint32_t handle);
    bool (*writeRecord)(std::uint32_t handle, std::int64_t actorRuntimeId, void const* data, std::uint32_t size);
};

template <class T>
void writeLe(std::uint8_t* dst, T value) noexcept {
    using Unsigned = std::make_unsigned_t<T>;
    const auto u = static_cast<Unsigned>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dst[i] = static_cast<std::uint8_t>((u >> (i * 8u)) & 0xFFu);
    }
}

template <class T>
T readLe(const std::uint8_t* src) noexcept {
    using Unsigned = std::make_unsigned_t<T>;
    Unsigned u = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        u |= static_cast<Unsigned>(src[i]) << (i * 8u);
    }
    return static_cast<T>(u);
}

std::string u8ToString(const std::u8string& value) {
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

std::optional<RecordedWorldCache> decodeWorldCache(const std::uint8_t* data, std::uint32_t size) {
    if (!data || size < kWorldCacheHeaderSize || size > PLAYBACK_MOD_DATA_MAX_RECORD_SIZE) {
        return std::nullopt;
    }

    const auto magic = readLe<std::uint32_t>(data + 0);
    const auto version = readLe<std::uint32_t>(data + 4);
    if (magic != kWorldCacheMagic || version != kWorldCacheVersion) {
        return std::nullopt;
    }

    const auto worldHash = readLe<std::uint64_t>(data + 8);
    const auto dimension = readLe<std::int32_t>(data + 16);
    const auto fileNameLen = readLe<std::uint16_t>(data + 20);
    const auto fullPathLen = readLe<std::uint16_t>(data + 22);

    const std::size_t expectedSize =
        kWorldCacheHeaderSize + static_cast<std::size_t>(fileNameLen) + static_cast<std::size_t>(fullPathLen);
    if (expectedSize != size) {
        return std::nullopt;
    }

    RecordedWorldCache decoded;
    decoded.worldHash = worldHash;
    decoded.dimension = dimension;
    decoded.fileName.assign(reinterpret_cast<const char*>(data + kWorldCacheHeaderSize), fileNameLen);
    return decoded;
}

} // namespace

void PlaybackCompat::resetDetached() noexcept {
    channelHandle_ = 0;
    api_ = nullptr;
    lastSnapshot_ = Snapshot{};
    lastSent_.reset();
    activeOverride_.reset();
    std::scoped_lock lock(callbackMutex_);
    pendingReset_ = false;
    pendingOverride_.reset();
}

PlaybackCompat::~PlaybackCompat() noexcept {
    shutdown();
}

void PlaybackCompat::onRecordCallback(void* userData, const void* rawRecord) noexcept {
    try {
        if (!rawRecord || !userData) {
            return;
        }
        const auto* record = static_cast<const PlaybackRecord*>(rawRecord);
        if (record->structSize < sizeof(PlaybackRecord) || record->channelVersion != kWorldCacheVersion) {
            return;
        }
        auto decoded = decodeWorldCache(record->data, record->size);
        if (!decoded.has_value()) {
            return;
        }
        auto* self = static_cast<PlaybackCompat*>(userData);
        std::scoped_lock lock(self->callbackMutex_);
        self->pendingReset_ = false;
        self->pendingOverride_ = std::move(decoded);
    } catch (...) {
    }
}

void PlaybackCompat::onResetCallback(void* userData) noexcept {
    try {
        if (!userData) {
            return;
        }
        auto* self = static_cast<PlaybackCompat*>(userData);
        std::scoped_lock lock(self->callbackMutex_);
        self->pendingReset_ = true;
        self->pendingOverride_.reset();
    } catch (...) {
    }
}

Snapshot PlaybackCompat::poll() noexcept {
    try {
        const ScopedModuleRef module;
        if (api_ && !module.mod) {
            resetDetached();
        }
        const auto* api = static_cast<const PlaybackApiV1*>(api_);
        if (!api) {
            const auto now = std::chrono::steady_clock::now();
            if (!hasTriedAttach_ || (now - lastAttachAttempt_) >= std::chrono::seconds(1)) {
                hasTriedAttach_ = true;
                lastAttachAttempt_ = now;
                if (HMODULE mod = module.mod) {
                    using AcquireApiFn = PlaybackApiV1 const* (*)(std::uint32_t);
                    auto acquire = reinterpret_cast<AcquireApiFn>(GetProcAddress(mod, "playback_acquire_api"));
                    if (acquire) {
                        const PlaybackApiV1* candidate = acquire(PLAYBACK_API_VERSION);
                        if (candidate &&
                            candidate->structSize >= sizeof(PlaybackApiV1) &&
                            candidate->apiVersion >= PLAYBACK_API_VERSION &&
                            candidate->getState &&
                            candidate->registerChannel &&
                            candidate->unregisterChannel &&
                            candidate->writeRecord) {
                            api_ = candidate;
                            api = candidate;
                        }
                    }
                }
            }
        }

        if (!api) {
            lastSnapshot_ = Snapshot{};
            lastSent_.reset();
            return lastSnapshot_;
        }

        if (channelHandle_ == 0) {
            PlaybackChannelDesc desc{};
            desc.structSize = sizeof(desc);
            desc.kind = PLAYBACK_CHANNEL_STATE;
            desc.version = kWorldCacheVersion;
            desc.reserved0 = 0u;
            desc.name = "lllayerridge:world_cache";
            desc.userData = this;
            desc.onRecord = &PlaybackCompat::onRecordCallback;
            desc.onReset = &PlaybackCompat::onResetCallback;
            channelHandle_ = api->registerChannel(&desc);
        }

        PlaybackState st{};
        st.structSize = sizeof(st);
        if (!api->getState(&st)) {
            lastSnapshot_ = Snapshot{};
            lastSent_.reset();
            return lastSnapshot_;
        }

        const bool wasReplayActive = lastSnapshot_.replayActive;
        const bool replayActive = (st.flags & REPLAY_ACTIVE) != 0u;
        {
            std::scoped_lock lock(callbackMutex_);
            if (!replayActive) {
                if (activeOverride_.has_value()) {
                    activeOverride_.reset();
                    ++overrideGeneration_;
                }
                if (wasReplayActive) {
                    pendingReset_ = false;
                    pendingOverride_.reset();
                }
            } else if (pendingReset_) {
                if (activeOverride_.has_value()) {
                    activeOverride_.reset();
                    ++overrideGeneration_;
                }
                pendingOverride_.reset();
                pendingReset_ = false;
            } else if (pendingOverride_.has_value()) {
                const bool sameTarget = activeOverride_.has_value() &&
                    activeOverride_->worldHash == pendingOverride_->worldHash &&
                    activeOverride_->fileName == pendingOverride_->fileName;
                activeOverride_ = pendingOverride_;
                if (!sameTarget) {
                    ++overrideGeneration_;
                }
                pendingOverride_.reset();
            }
        }

        Snapshot snapshot;
        snapshot.available = true;
        snapshot.recording = (st.flags & RECORDING) != 0u;
        snapshot.recordingPaused = (st.flags & RECORDING_PAUSED) != 0u;
        snapshot.replayActive = replayActive;
        snapshot.exporting = (st.flags & EXPORTING) != 0u;
        snapshot.catchingUp = (st.flags & CATCHING_UP) != 0u;
        snapshot.seekGeneration = st.seekGeneration;
        snapshot.overrideGeneration = overrideGeneration_;
        snapshot.activeOverride = activeOverride_;
        if (!snapshot.available || !snapshot.recording) {
            lastSent_.reset();
        }
        lastSnapshot_ = snapshot;
        return lastSnapshot_;
    } catch (...) {
        lastSnapshot_ = Snapshot{};
        lastSent_.reset();
        return lastSnapshot_;
    }
}

bool PlaybackCompat::recordWorldCache(
    std::uint64_t worldHash,
    std::int32_t dimension,
    const std::filesystem::path& dbPath
) noexcept {
    try {
        if (!lastSnapshot_.recording) {
            lastSent_.reset();
            return false;
        }
        const ScopedModuleRef module;
        if (!api_ || !module.mod) {
            if (api_) {
                resetDetached();
            }
            return false;
        }
        const auto* api = static_cast<const PlaybackApiV1*>(api_);
        if (lastSnapshot_.recordingPaused ||
            lastSnapshot_.replayActive ||
            channelHandle_ == 0 ||
            dbPath.empty() ||
            dbPath == ":memory:") {
            return false;
        }

        RecordedWorldCache cache;
        cache.worldHash = worldHash;
        cache.dimension = dimension;
        cache.fileName = u8ToString(dbPath.filename().u8string());

        if (lastSent_.has_value() && *lastSent_ == cache) {
            return false;
        }

        if (cache.fileName.size() > (std::numeric_limits<std::uint16_t>::max)()) {
            return false;
        }

        const std::size_t totalSize = kWorldCacheHeaderSize + cache.fileName.size();
        if (totalSize > PLAYBACK_MOD_DATA_MAX_RECORD_SIZE) {
            return false;
        }

        std::vector<std::uint8_t> buf(totalSize);
        writeLe<std::uint32_t>(buf.data() + 0, kWorldCacheMagic);
        writeLe<std::uint32_t>(buf.data() + 4, kWorldCacheVersion);
        writeLe<std::uint64_t>(buf.data() + 8, cache.worldHash);
        writeLe<std::int32_t>(buf.data() + 16, cache.dimension);
        writeLe<std::uint16_t>(buf.data() + 20, static_cast<std::uint16_t>(cache.fileName.size()));
        writeLe<std::uint16_t>(buf.data() + 22, 0u);
        if (!cache.fileName.empty()) {
            std::memcpy(buf.data() + kWorldCacheHeaderSize, cache.fileName.data(), cache.fileName.size());
        }

        if (!api->writeRecord(channelHandle_, 0, buf.data(), static_cast<std::uint32_t>(buf.size()))) {
            return false;
        }

        lastSent_ = std::move(cache);
        return true;
    } catch (...) {
        return false;
    }
}

void PlaybackCompat::shutdown() noexcept {
    if (!api_) return;
    try {
        const auto* api = static_cast<const PlaybackApiV1*>(api_);
        const ScopedModuleRef module;
        if (api && channelHandle_ != 0 && module.mod) {
            api->unregisterChannel(channelHandle_);
        }
    } catch (...) {
    }
    channelHandle_ = 0;
    api_ = nullptr;
    hasTriedAttach_ = false;
    lastAttachAttempt_ = {};
    lastSnapshot_ = Snapshot{};
    lastSent_.reset();
    activeOverride_.reset();
    overrideGeneration_ = 0;
    std::scoped_lock lock(callbackMutex_);
    pendingReset_ = false;
    pendingOverride_.reset();
}

} // namespace horizon::playback_compat
