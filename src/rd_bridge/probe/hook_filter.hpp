#pragma once

#include <d3d12.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace horizon::rd::probe {
template<auto Method, auto Other>
inline constexpr bool sameMethod = std::is_same_v<std::integral_constant<decltype(Method), Method>,
                                                  std::integral_constant<decltype(Other), Other>>;

inline bool isArkeAttachmentLabel(LPCWSTR name) noexcept {
    if (!name) return false;
    const wchar_t first = name[0];
    if (first != L'd' && first != L'a' && first != L'c') return false;
    const std::wstring_view label(name);
    if (first == L'd') return label == L"depthtex0";
    if (first == L'a') return label == L"arke final";
    return label == L"colortex15 main" || label == L"colortex16 main" || label == L"colortex17 main" ||
           label == L"colortex18 main" || label == L"colortex19 main" || label == L"colortex20 main" ||
           label == L"colortex21 main" || label == L"colortex21 alt";
}

// Per-thread cache. The caller supplies its registry generation and owns the
// lifetime of each cached value (e.g. a pin or a registry read lock).
template<class Key, class Value>
class RecentFour {
public:
    Value* find(Key key, std::uint64_t generation) noexcept {
        if (generation_ != generation) return nullptr;
        for (unsigned n = 0; n < 4; ++n) {
            const auto index = (recent_ + n) & 3;
            if (index >= used_) continue;
            auto& slot = slots_[index];
            if (slot.key == key) {
                recent_ = index;
                return &slot.value;
            }
        }
        return nullptr;
    }

    Value& put(Key key, Value value, std::uint64_t generation) noexcept {
        if (generation_ != generation) {
            slots_ = {};
            used_ = next_ = 0;
            generation_ = generation;
        }
        recent_ = next_;
        slots_[recent_] = {key, std::move(value)};
        next_ = (next_ + 1) & 3;
        if (used_ < 4) ++used_;
        return slots_[recent_].value;
    }

private:
    struct Slot { Key key{}; Value value{}; };
    std::array<Slot, 4> slots_{};
    std::uint64_t generation_{};
    unsigned used_{}, recent_{}, next_{};
};

// Insert-only between metadata resets. Returning maybe for a stale address or
// a hash collision is harmless: the registry remains authoritative.
class AttachmentFilter {
public:
    void insert(std::uintptr_t address) noexcept {
        const auto value = hash(address);
        set(value);
        set(value >> 32);
    }

    [[nodiscard]] bool maybe(std::uintptr_t address) const noexcept {
        if (!address) return false;
        const auto value = hash(address);
        return test(value) && test(value >> 32);
    }

    void clear() noexcept {
        for (auto& word : words_) word.store(0, std::memory_order_release);
    }

private:
    static std::uint64_t hash(std::uintptr_t address) noexcept {
        auto value = static_cast<std::uint64_t>(address);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    }
    void set(std::uint64_t value) noexcept {
        auto& word = words_[(value >> 6) & (words_.size() - 1)];
        const auto bit = std::uint64_t{1} << (value & 63);
        if (!(word.load(std::memory_order_relaxed) & bit)) word.fetch_or(bit, std::memory_order_release);
    }
    bool test(std::uint64_t value) const noexcept {
        return (words_[(value >> 6) & (words_.size() - 1)].load(std::memory_order_acquire) >> (value & 63)) & 1;
    }
    std::array<std::atomic_uint64_t, 2048> words_{};
};

template<auto Method, bool Live, class Predicate, class... Args>
bool observeHook(Predicate attachment, const Args&... args) noexcept {
    using Device = ID3D12Device;
    using List = ID3D12GraphicsCommandList;
    const auto values = std::tie(args...);
    if constexpr (sameMethod<Method, &Device::CopyDescriptors> || sameMethod<Method, &Device::CopyDescriptorsSimple>) {
        const auto type = std::get<sizeof...(Args) - 1>(values);
        return type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    } else if constexpr (sameMethod<Method, &Device::CreateCommittedResource> || sameMethod<Method, &Device::CreatePlacedResource>) {
        const auto* desc = std::get<2>(values);
        // Live observation also retires an old attachment at a recycled address.
        return desc && (Live || attachment(*desc));
    } else if constexpr (sameMethod<Method, &ID3D12Object::SetName>) {
        // Allow non-Arke names through so pooled/recycled textures can reset stale AttachmentName::Other.
        return true;
    } else if constexpr (Live && sameMethod<Method, &List::ResourceBarrier>) {
        const auto* barriers = std::get<1>(values);
        if (!barriers) return false;
        for (UINT i = 0, count = std::get<0>(values); i < count; ++i)
            if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return true;
        return false;
    } else if constexpr (sameMethod<Method, &List::ClearDepthStencilView>) {
        return std::get<0>(values).ptr && (!Live || ((std::get<1>(values) & D3D12_CLEAR_FLAG_DEPTH) && !std::get<4>(values)));
    } else if constexpr (sameMethod<Method, &List::ClearRenderTargetView>) {
        const auto* color = std::get<1>(values);
        return std::get<0>(values).ptr && color &&
               (!Live || (!std::get<2>(values) && color[0] == 0.125F &&
                          (color[1] == 0.25F || color[1] == 0.375F) &&
                          (color[2] == 0.5F || color[2] == 0.75F) && color[3] == 0.0F));
    }
    return true;
}
} // namespace horizon::rd::probe
