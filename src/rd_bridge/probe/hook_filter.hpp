#pragma once

#include <d3d12.h>
#include <string_view>
#include <tuple>
#include <type_traits>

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
        return desc && attachment(*desc);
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
