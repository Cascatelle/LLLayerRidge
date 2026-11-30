#include "settings_menu.hpp"
#include "cache_panel.hpp"
#include "settings_assets/horizon_art.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace horizon::ui {
namespace {

using Microsoft::WRL::ComPtr;
namespace art = horizon::ui::art;

constexpr UINT kMsgSyncShow = WM_APP + 1;
constexpr UINT kMsgCloseMenu = WM_APP + 2;
constexpr UINT kMsgProgress = WM_APP + 3;
constexpr UINT kMsgSaveResult = WM_APP + 4;
constexpr UINT kMsgSyncRadius = WM_APP + 5;
constexpr UINT_PTR kAnimTimerId = 1;
constexpr UINT_PTR kOwnerWatchTimerId = 2;

constexpr std::array<unsigned, 5> kPresetChunks{32, 128, 512, 1024, 4096};
constexpr std::array<unsigned, 5> kTickChunks{16, 64, 256, 1024, 4096};

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwcpRound = 2;

enum class ControlId : int {
    None = -1,
    Slider = 0,
    StepMinus = 1,
    StepPlus = 2,
    Preset0 = 3,
    Preset1 = 4,
    Preset2 = 5,
    Preset3 = 6,
    Preset4 = 7,
    Refresh = 8,
    Save = 9,
    Close = 10,
    Library = 11,
    Count = 12,
};

constexpr std::size_t toIndex(ControlId id) noexcept {
    return static_cast<std::size_t>(id);
}

constexpr unsigned clampRadius(unsigned radius) noexcept {
    return std::clamp(radius, SettingsMenu::kMinRadiusChunks, SettingsMenu::kMaxRadiusChunks);
}

float radiusToNorm(float radius) noexcept {
    return std::clamp(std::log2(std::max(radius,16.0F)/16.0F)/8.0F,0.0F,1.0F);
}

unsigned normToRadius(float norm) noexcept {
    const float raw = 16.0F * std::exp2(8.0F * std::clamp(norm, 0.0F, 1.0F));
    return clampRadius(static_cast<unsigned>(std::lround(raw)));
}

HMODULE currentModuleHandle() noexcept {
    HMODULE mod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&currentModuleHandle),
        &mod);
    return mod;
}

std::wstring formatGroupedNumber(unsigned value) {
    const std::wstring raw = std::to_wstring(value);
    if (raw.size() <= 3) {
        return raw;
    }
    std::wstring out;
    out.reserve(raw.size() + raw.size() / 3);
    const std::size_t lead = raw.size() % 3;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (i != 0 && (i == lead || (i > lead && (i - lead) % 3 == 0))) {
            out.push_back(L',');
        }
        out.push_back(raw[i]);
    }
    return out;
}

bool pointInRect(float x, float y, D2D1_RECT_F r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

D2D1_RECT_F insetRect(D2D1_RECT_F r, float dx, float dy) noexcept {
    return D2D1::RectF(r.left + dx, r.top + dy, r.right - dx, r.bottom - dy);
}

struct Layout {
    D2D1_RECT_F banner{0.0F, 0.0F, art::kWindowWidth, art::kBannerHeight};
    D2D1_RECT_F closeBtn{art::kWindowWidth - 46.0F, 16.0F, art::kWindowWidth - 16.0F, 46.0F};
    D2D1_RECT_F card{20.0F, 160.0F, art::kWindowWidth - 20.0F, 350.0F};
    D2D1_RECT_F stepMinus{38.0F, 228.0F, 68.0F, 258.0F};
    D2D1_RECT_F stepPlus{art::kWindowWidth - 68.0F, 228.0F, art::kWindowWidth - 38.0F, 258.0F};
    D2D1_RECT_F sliderHit{76.0F, 220.0F, art::kWindowWidth - 76.0F, 266.0F};
    D2D1_RECT_F sliderTrack{88.0F, 240.0F, art::kWindowWidth - 88.0F, 246.0F};
    std::array<D2D1_RECT_F, 5> presets{};
    D2D1_RECT_F refreshBtn{20.0F, 364.0F, 244.0F, 408.0F};
    D2D1_RECT_F saveBtn{256.0F, 364.0F, art::kWindowWidth - 20.0F, 408.0F};
    D2D1_RECT_F footer{20.0F, 449.0F, art::kWindowWidth - 20.0F, 478.0F};

    Layout() noexcept {
        constexpr float left = 38.0F;
        constexpr float totalWidth = (art::kWindowWidth - 38.0F) - left;
        constexpr float gap = 8.0F;
        constexpr float chipW = (totalWidth - gap * 4.0F) / 5.0F;
        constexpr float top = 280.0F;
        constexpr float bottom = 308.0F;
        for (std::size_t i = 0; i < presets.size(); ++i) {
            const float x0 = left + static_cast<float>(i) * (chipW + gap);
            presets[i] = D2D1::RectF(x0, top, x0 + chipW, bottom);
        }
    }

    [[nodiscard]] D2D1_RECT_F rectFor(ControlId id) const noexcept {
        switch (id) {
        case ControlId::Slider:    return sliderHit;
        case ControlId::StepMinus: return stepMinus;
        case ControlId::StepPlus:  return stepPlus;
        case ControlId::Preset0:   return presets[0];
        case ControlId::Preset1:   return presets[1];
        case ControlId::Preset2:   return presets[2];
        case ControlId::Preset3:   return presets[3];
        case ControlId::Preset4:   return presets[4];
        case ControlId::Refresh:   return refreshBtn;
        case ControlId::Save:      return saveBtn;
        case ControlId::Close:     return closeBtn;
        case ControlId::Library:   return D2D1::RectF(320, 16, 444, 46);
        default:                   return D2D1::RectF();
        }
    }

    [[nodiscard]] ControlId hitTest(float x, float y) const noexcept {
        for (int i = 0; i < static_cast<int>(ControlId::Count); ++i) {
            const auto id = static_cast<ControlId>(i);
            if (pointInRect(x, y, rectFor(id))) {
                return id;
            }
        }
        return ControlId::None;
    }
};

// Dynamically loaded system libraries to avoid extra link targets in xmake.lua
// and ensure deterministic FreeLibrary on UI thread exit (safe mod unload).
struct GraphicsLibraries {
    using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
    using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);

    HMODULE d2d1Dll{};
    HMODULE dwriteDll{};
    HMODULE dwmapiDll{};

    D2D1CreateFactoryFn d2d1CreateFactory{};
    DWriteCreateFactoryFn dwriteCreateFactory{};
    DwmSetWindowAttributeFn dwmSetWindowAttribute{};
    GetDpiForWindowFn getDpiForWindow{};
    SetThreadDpiAwarenessContextFn setThreadDpiAwarenessContext{};

    bool load() noexcept {
        if (const HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
            getDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow"));
            setThreadDpiAwarenessContext = reinterpret_cast<SetThreadDpiAwarenessContextFn>(
                GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
        }
        d2d1Dll = LoadLibraryExW(L"d2d1.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (d2d1Dll) {
            d2d1CreateFactory = reinterpret_cast<D2D1CreateFactoryFn>(GetProcAddress(d2d1Dll, "D2D1CreateFactory"));
        }
        dwriteDll = LoadLibraryExW(L"dwrite.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dwriteDll) {
            dwriteCreateFactory = reinterpret_cast<DWriteCreateFactoryFn>(
                GetProcAddress(dwriteDll, "DWriteCreateFactory"));
        }
        dwmapiDll = LoadLibraryExW(L"dwmapi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dwmapiDll) {
            dwmSetWindowAttribute = reinterpret_cast<DwmSetWindowAttributeFn>(
                GetProcAddress(dwmapiDll, "DwmSetWindowAttribute"));
        }
        return d2d1CreateFactory != nullptr && dwriteCreateFactory != nullptr;
    }

    ~GraphicsLibraries() noexcept {
        if (dwmapiDll) FreeLibrary(dwmapiDll);
        if (dwriteDll) FreeLibrary(dwriteDll);
        if (d2d1Dll) FreeLibrary(d2d1Dll);
    }

    [[nodiscard]] UINT queryDpi(HWND hwnd) const noexcept {
        if (getDpiForWindow && hwnd) {
            if (const UINT dpi = getDpiForWindow(hwnd); dpi >= 72 && dpi <= 480) {
                return dpi;
            }
        }
        return 96;
    }
};

struct TextFormats {
    ComPtr<IDWriteTextFormat> title;
    ComPtr<IDWriteTextFormat> subtitle;
    ComPtr<IDWriteTextFormat> badge;
    ComPtr<IDWriteTextFormat> sectionTitle;
    ComPtr<IDWriteTextFormat> sectionDesc;
    ComPtr<IDWriteTextFormat> valueHuge;
    ComPtr<IDWriteTextFormat> valueUnit;
    ComPtr<IDWriteTextFormat> blockPill;
    ComPtr<IDWriteTextFormat> tickLabel;
    ComPtr<IDWriteTextFormat> chip;
    ComPtr<IDWriteTextFormat> status;
    ComPtr<IDWriteTextFormat> button;
    ComPtr<IDWriteTextFormat> footer;

    static ComPtr<IDWriteTextFormat> make(IDWriteFactory* factory, float size,
                                          DWRITE_FONT_WEIGHT weight,
                                          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(factory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", fmt.GetAddressOf()))) {
            fmt->SetTextAlignment(align);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return fmt;
    }

    bool init(IDWriteFactory* factory) {
        title = make(factory, 17.5F, DWRITE_FONT_WEIGHT_BOLD);
        subtitle = make(factory, 10.5F, DWRITE_FONT_WEIGHT_NORMAL);
        badge = make(factory, 10.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        sectionTitle = make(factory, 14.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        sectionDesc = make(factory, 10.5F, DWRITE_FONT_WEIGHT_NORMAL);
        valueHuge = make(factory, 25.0F, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        valueUnit = make(factory, 11.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        blockPill = make(factory, 11.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        tickLabel = make(factory, 10.0F, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
        chip = make(factory, 11.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        status = make(factory, 10.8F, DWRITE_FONT_WEIGHT_MEDIUM);
        button = make(factory, 13.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        footer = make(factory, 10.5F, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
        return title && subtitle && badge && sectionTitle && sectionDesc && valueHuge &&
            valueUnit && blockPill && tickLabel && chip && status && button && footer;
    }
};

enum class ToastKind { None, Saved, Refreshed, Requested, Error };

} // namespace

struct SettingsMenu::Impl {
    enum class ThreadState { Idle, Starting, Open, ClosingWindow };

    CacheLibrary library;
    std::deque<MenuAction> actions;
    std::int64_t epoch{};
    GenerationProgress progress;

    // Coordinates the window, commands and current world.
    std::mutex mutex;
    std::condition_variable cv;
    ThreadState state{ThreadState::Idle};
    bool closing{false};
    bool reopenRequested{false};
    HWND hwnd{nullptr};
    HWND requestedOwner{nullptr};
    unsigned requestedRadius{128};
    std::thread uiThread;

    void show(HWND owner, unsigned radius, std::int64_t worldEpoch) {
        const unsigned clamped = clampRadius(radius);
        for (int attempt = 0; attempt < 2; ++attempt) {
            HWND existingHwnd = nullptr;
            std::thread finishedThread;
            {
                std::lock_guard lock(mutex);
                if (closing || (hwnd && owner == hwnd)) {
                    return;
                }
                requestedOwner = owner;
                if (epoch != worldEpoch) progress = {};
                epoch = worldEpoch;
                requestedRadius = clamped;
                if (state == ThreadState::Open && hwnd != nullptr) {
                    existingHwnd = hwnd;
                } else if (state == ThreadState::Starting) {
                    return;
                } else if (state == ThreadState::ClosingWindow) {
                    reopenRequested = true;
                    return;
                } else {
                    if (uiThread.joinable()) {
                        finishedThread = std::move(uiThread);
                    }
                    state = ThreadState::Starting;
                    reopenRequested = false;
                    hwnd = nullptr;
                    uiThread = std::thread([this] { runUiThread(); });
                }
            }
            if (finishedThread.joinable()) {
                finishedThread.join();
            }
            if (existingHwnd != nullptr) {
                AllowSetForegroundWindow(GetCurrentProcessId());
                if (PostMessageW(existingHwnd, kMsgSyncShow, 0, 0)) {
                    return;
                }
                // Window closed between lock release and PostMessageW; retry once.
                continue;
            }
            return;
        }
    }

    void close() noexcept {
        std::thread threadToJoin;
        {
            std::unique_lock lock(mutex);
            if (state == ThreadState::Idle && !uiThread.joinable()) {
                return;
            }
            closing = true;
            reopenRequested = false;
            cv.wait(lock, [this] { return state != ThreadState::Starting; });
            if (state == ThreadState::Open && hwnd != nullptr) {
                PostMessageW(hwnd, kMsgCloseMenu, 0, 0);
            }
            if (uiThread.joinable() && uiThread.get_id() != std::this_thread::get_id()) {
                threadToJoin = std::move(uiThread);
            }
        }
        if (threadToJoin.joinable()) {
            threadToJoin.join();
        }
        {
            std::lock_guard lock(mutex);
            closing = false;
            reopenRequested = false;
            hwnd = nullptr;
            state = ThreadState::Idle;
        }
    }

private:
    class WindowSession {
    public:
        WindowSession(Impl& ownerImpl, GraphicsLibraries& libs)
            : impl_(ownerImpl), libs_(libs) {}

        bool createAndRun() {
            if (!initDeviceIndependent()) {
                return false;
            }

            HMODULE hMod = currentModuleHandle();
            className_ = std::format(L"HorizonBedrock_SettingsMenu_{:X}",
                                     reinterpret_cast<std::uintptr_t>(&impl_));

            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &WindowSession::wndProcStatic;
            wc.hInstance = hMod;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = nullptr;
            wc.lpszClassName = className_.c_str();
            if (!RegisterClassExW(&wc)) {
                return false;
            }
            classRegistered_ = true;

            HWND initialOwner = nullptr;
            unsigned initialRadius = 128;
            {
                std::lock_guard lock(impl_.mutex);
                if (impl_.closing) {
                    cleanupClass();
                    return false;
                }
                initialOwner = impl_.requestedOwner;
                initialRadius = clampRadius(impl_.requestedRadius);
            }
            owner_ = (initialOwner && IsWindow(initialOwner)) ? initialOwner : nullptr;
            appliedRadius_ = initialRadius;
            selectedRadius_ = initialRadius;
            visualRadius_ = static_cast<float>(initialRadius);

            const UINT initialDpi = owner_ ? libs_.queryDpi(owner_) : 96;
            dpi_ = initialDpi;
            const int initW = MulDiv(static_cast<int>(art::kWindowWidth), static_cast<int>(dpi_), 96);
            const int initH = MulDiv(static_cast<int>(art::kWindowHeight), static_cast<int>(dpi_), 96);

            // Top-level unowned popup avoids cross-thread input-queue attachment with the DX12 game thread.
            hwnd_ = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                className_.c_str(),
                L"\x9065\x8FDC\x5730\x5E73\x7EBF - \x8BBE\x7F6E", // 遥远地平线 - 设置
                WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                CW_USEDEFAULT, CW_USEDEFAULT, initW, initH,
                nullptr, nullptr, hMod, this);

            if (!hwnd_) {
                cleanupClass();
                return false;
            }

            // CW_USEDEFAULT may create the window on another monitor initially.
            dpi_ = owner_ ? initialDpi : libs_.queryDpi(hwnd_);
            applyDwmStyling();
            positionWindowNearOwner(true);

            {
                std::lock_guard lock(impl_.mutex);
                impl_.hwnd = hwnd_;
                generation_ = impl_.progress;
                impl_.state = ThreadState::Open;
                if (impl_.closing) {
                    PostMessageW(hwnd_, kMsgCloseMenu, 0, 0);
                }
            }
            impl_.cv.notify_all();

            if (owner_) {
                SetTimer(hwnd_, kOwnerWatchTimerId, 500, nullptr);
            }

            ShowWindow(hwnd_, SW_SHOWNORMAL);
            UpdateWindow(hwnd_);
            activateForeground();

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (IsWindow(dataPanel_) && IsDialogMessageW(dataPanel_, &msg)) continue;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            releaseDeviceResources();
            if (hwnd_ && IsWindow(hwnd_)) {
                DestroyWindow(hwnd_);
            }
            hwnd_ = nullptr;
            cleanupClass();
            return true;
        }

        ~WindowSession() noexcept {
            releaseDeviceResources();
            cleanupClass();
        }

    private:
        bool initDeviceIndependent() {
            if (FAILED(libs_.d2d1CreateFactory(
                    D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory),
                    nullptr,
                    reinterpret_cast<void**>(d2dFactory_.GetAddressOf())))) {
                return false;
            }
            if (FAILED(libs_.dwriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
                return false;
            }
            D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
            if (FAILED(d2dFactory_->CreateStrokeStyle(strokeProps, nullptr, 0, roundStroke_.GetAddressOf()))) {
                return false;
            }
            return formats_.init(dwriteFactory_.Get());
        }

        void cleanupClass() noexcept {
            if (classRegistered_) {
                UnregisterClassW(className_.c_str(), currentModuleHandle());
                classRegistered_ = false;
            }
        }

        void applyDwmStyling() noexcept {
            if (!hwnd_) return;
            if (libs_.dwmSetWindowAttribute) {
                const BOOL dark = TRUE;
                libs_.dwmSetWindowAttribute(hwnd_, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
                const DWORD cornerPref = kDwmwcpRound;
                libs_.dwmSetWindowAttribute(hwnd_, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));
                const COLORREF border = RGB(58, 86, 110);
                libs_.dwmSetWindowAttribute(hwnd_, kDwmwaBorderColor, &border, sizeof(border));
            }
        }

        void positionWindowNearOwner(bool centerOnOwner) noexcept {
            const int physW = MulDiv(static_cast<int>(art::kWindowWidth), static_cast<int>(dpi_), 96);
            const int physH = MulDiv(static_cast<int>(art::kWindowHeight), static_cast<int>(dpi_), 96);

            RECT anchor{};
            HMONITOR monitor = nullptr;
            if (owner_ && IsWindow(owner_) && GetWindowRect(owner_, &anchor) &&
                (anchor.right - anchor.left) > 100 && (anchor.bottom - anchor.top) > 100) {
                monitor = MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST);
            } else {
                monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            }

            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            RECT work{0, 0, 1920, 1080};
            if (monitor && GetMonitorInfoW(monitor, &mi)) {
                work = mi.rcWork;
            }

            int x = work.left + ((work.right - work.left) - physW) / 2;
            int y = work.top + ((work.bottom - work.top) - physH) / 2;
            if (centerOnOwner && owner_ && IsWindow(owner_)) {
                x = anchor.left + ((anchor.right - anchor.left) - physW) / 2;
                y = anchor.top + ((anchor.bottom - anchor.top) - physH) / 2;
            }
            x = std::clamp(x, static_cast<int>(work.left + 12), std::max<int>(work.left + 12, work.right - physW - 12));
            y = std::clamp(y, static_cast<int>(work.top + 12), std::max<int>(work.top + 12, work.bottom - physH - 12));

            SetWindowPos(hwnd_, HWND_TOPMOST, x, y, physW, physH, SWP_NOACTIVATE);
            isTopmost_ = true;
        }

        void activateForeground() noexcept {
            if (!hwnd_) return;
            if (IsIconic(hwnd_)) {
                ShowWindow(hwnd_, SW_RESTORE);
            }
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            isTopmost_ = true;
            BringWindowToTop(hwnd_);
            SetForegroundWindow(hwnd_);
            SetFocus(hwnd_);
        }

        void returnFocusToOwner() noexcept {
            if (owner_ && IsWindow(owner_) && GetForegroundWindow() == hwnd_) {
                SetForegroundWindow(owner_);
            }
        }

        bool ensureDeviceResources() {
            if (renderTarget_) {
                return true;
            }
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            const UINT w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
            const UINT h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

            const D2D1_PIXEL_FORMAT pixelFmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
            const D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps =
                D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE);

            HRESULT hr = d2dFactory_->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, pixelFmt,
                                             static_cast<float>(dpi_), static_cast<float>(dpi_)),
                hwndProps, renderTarget_.GetAddressOf());
            if (FAILED(hr)) {
                hr = d2dFactory_->CreateHwndRenderTarget(
                    D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, pixelFmt,
                                                 static_cast<float>(dpi_), static_cast<float>(dpi_)),
                    hwndProps, renderTarget_.GetAddressOf());
            }
            if (FAILED(hr)) {
                return false;
            }
            renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            return SUCCEEDED(renderTarget_->CreateSolidColorBrush(art::Palette::textPrimary, brush_.GetAddressOf()));
        }

        void releaseDeviceResources() noexcept {
            brush_.Reset();
            renderTarget_.Reset();
        }

        [[nodiscard]] float toDip(int px) const noexcept {
            return static_cast<float>(px) * 96.0F / static_cast<float>(dpi_);
        }

        void ensureAnimRunning() noexcept {
            if (!animActive_ && hwnd_) {
                animActive_ = true;
                lastTick_ = std::chrono::steady_clock::now();
                SetTimer(hwnd_, kAnimTimerId, 16, nullptr);
            }
        }

        void stopAnimIfSettled() noexcept {
            if (animActive_ && hwnd_) {
                KillTimer(hwnd_, kAnimTimerId);
                animActive_ = false;
            }
        }

        void setSelectedRadius(unsigned value, bool immediateVisual = false) noexcept {
            const unsigned clamped = clampRadius(value);
            if (selectedRadius_ != clamped || immediateVisual) {
                selectedRadius_ = clamped;
                if (immediateVisual) {
                    visualRadius_ = static_cast<float>(clamped);
                }
                ensureAnimRunning();
                invalidate();
            }
        }

        void enqueue(MenuCommand command) {
            std::lock_guard lock(impl_.mutex);
            impl_.actions.push_back({command,selectedRadius_,impl_.epoch});
        }

        void feedback(ToastKind kind, std::wstring text) {
            toastKind_ = kind;
            toastText_ = std::move(text);
            toastTimerSec_ = 2.6F;
            ensureAnimRunning();
            invalidate();
        }

        void triggerSave() {
            enqueue(MenuCommand::Save);
            feedback(ToastKind::Refreshed,L"正在保存");
        }

        void triggerRefresh() {
            if (generation_.state == GenerationState::Running) {
                enqueue(MenuCommand::Stop);
                feedback(ToastKind::Refreshed,L"正在停止生成");
                return;
            }
            enqueue(MenuCommand::Generate);
            refreshSpin_ = 360.0F;
            feedback(ToastKind::Requested,L"正在请求生成远景");
        }

        void activateControl(ControlId id) noexcept {
            switch (id) {
            case ControlId::StepMinus: {
                const unsigned step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1U : 8U;
                setSelectedRadius(selectedRadius_ > SettingsMenu::kMinRadiusChunks + step
                                      ? selectedRadius_ - step
                                      : SettingsMenu::kMinRadiusChunks);
                break;
            }
            case ControlId::StepPlus: {
                const unsigned step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1U : 8U;
                setSelectedRadius(selectedRadius_ + step);
                break;
            }
            case ControlId::Preset0: setSelectedRadius(kPresetChunks[0]); break;
            case ControlId::Preset1: setSelectedRadius(kPresetChunks[1]); break;
            case ControlId::Preset2: setSelectedRadius(kPresetChunks[2]); break;
            case ControlId::Preset3: setSelectedRadius(kPresetChunks[3]); break;
            case ControlId::Preset4: setSelectedRadius(kPresetChunks[4]); break;
            case ControlId::Library:
                if (IsWindow(dataPanel_)) SetForegroundWindow(dataPanel_);
                else {
                    try { dataPanel_ = openCachePanel(hwnd_, impl_.library); }
                    catch (const std::exception&) { MessageBoxW(hwnd_, L"远景数据管理窗口打开失败", L"遥远地平线", MB_ICONERROR); }
                }
                break;
            case ControlId::Refresh: triggerRefresh(); break;
            case ControlId::Save:    triggerSave(); break;
            case ControlId::Close:   requestClose(true); break;
            default:                 break;
            }
        }

        void requestClose(bool restoreOwnerFocus) noexcept {
            if (restoreOwnerFocus) {
                returnFocusToOwner();
            }
            if (hwnd_) {
                DestroyWindow(hwnd_);
            }
        }

        void invalidate() noexcept {
            if (hwnd_) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }

        void stepAnimation() noexcept {
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::clamp(std::chrono::duration<float>(now - lastTick_).count(), 0.001F, 0.05F);
            lastTick_ = now;

            bool needsMore = false;

            // Smooth slider & horizon mist interpolation
            const float targetRadius = static_cast<float>(selectedRadius_);
            const float radiusDiff = targetRadius - visualRadius_;
            if (std::abs(radiusDiff) > 0.08F) {
                const float speed = draggingSlider_ ? 34.0F : 16.0F;
                visualRadius_ += radiusDiff * (1.0F - std::exp(-speed * dt));
                needsMore = true;
            } else {
                visualRadius_ = targetRadius;
            }

            // Smooth hover & press transitions
            const float hoverRate = 1.0F - std::exp(-18.0F * dt);
            for (std::size_t i = 0; i < static_cast<std::size_t>(ControlId::Count); ++i) {
                const auto id = static_cast<ControlId>(i);
                const float hTarget = (hovered_ == id || (draggingSlider_ && id == ControlId::Slider)) ? 1.0F : 0.0F;
                const float pTarget = (pressed_ == id || (draggingSlider_ && id == ControlId::Slider)) ? 1.0F : 0.0F;
                if (std::abs(hoverAlpha_[i] - hTarget) > 0.01F) {
                    hoverAlpha_[i] += (hTarget - hoverAlpha_[i]) * hoverRate;
                    needsMore = true;
                } else {
                    hoverAlpha_[i] = hTarget;
                }
                if (std::abs(pressAlpha_[i] - pTarget) > 0.01F) {
                    pressAlpha_[i] += (pTarget - pressAlpha_[i]) * hoverRate;
                    needsMore = true;
                } else {
                    pressAlpha_[i] = pTarget;
                }
            }

            // Refresh icon spin
            if (refreshSpin_ > 0.5F) {
                refreshSpin_ *= std::exp(-6.5F * dt);
                needsMore = true;
            } else {
                refreshSpin_ = 0.0F;
            }

            // Toast fade in/out
            if (toastTimerSec_ > 0.0F) {
                toastTimerSec_ = std::max(0.0F, toastTimerSec_ - dt);
                const float targetAlpha = toastTimerSec_ > 0.35F ? 1.0F : (toastTimerSec_ / 0.35F);
                toastAlpha_ += (targetAlpha - toastAlpha_) * (1.0F - std::exp(-16.0F * dt));
                needsMore = true;
            } else if (toastAlpha_ > 0.01F) {
                toastAlpha_ *= std::exp(-14.0F * dt);
                needsMore = true;
            } else {
                toastAlpha_ = 0.0F;
                toastKind_ = ToastKind::None;
            }

            invalidate();
            if (!needsMore) {
                stopAnimIfSettled();
            }
        }

        void handleSyncShow() noexcept {
            HWND nextOwner = nullptr;
            unsigned nextRadius = appliedRadius_;
            {
                std::lock_guard lock(impl_.mutex);
                nextOwner = impl_.requestedOwner;
                nextRadius = clampRadius(impl_.requestedRadius);
                generation_ = impl_.progress;
            }
            const bool hadUnsaved = (selectedRadius_ != appliedRadius_);
            appliedRadius_ = nextRadius;
            if (!hadUnsaved) {
                selectedRadius_ = nextRadius;
                visualRadius_ = static_cast<float>(nextRadius);
            }
            owner_ = (nextOwner && IsWindow(nextOwner)) ? nextOwner : nullptr;
            if (owner_) {
                SetTimer(hwnd_, kOwnerWatchTimerId, 500, nullptr);
            } else {
                KillTimer(hwnd_, kOwnerWatchTimerId);
            }
            activateForeground();
            invalidate();
        }

        void updateSliderFromDipX(float dipX) noexcept {
            const float norm = (dipX - layout_.sliderTrack.left) /
                (layout_.sliderTrack.right - layout_.sliderTrack.left);
            setSelectedRadius(normToRadius(norm), true);
        }

        void moveFocus(int delta) noexcept {
            constexpr int count = static_cast<int>(ControlId::Count);
            const int cur = static_cast<int>(focused_);
            focused_ = static_cast<ControlId>((cur + delta + count) % count);
            keyboardNav_ = true;
            invalidate();
        }

        void handleKeyDown(WPARAM vk) noexcept {
            if (!keyboardNav_ && focused_ >= ControlId::StepMinus && focused_ <= ControlId::Preset4 &&
                (vk == VK_RETURN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
                focused_ = ControlId::Slider;
            }
            keyboardNav_ = true;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

            if (vk == VK_ESCAPE) {
                requestClose(true);
                return;
            }
            if (ctrl && vk == 'S') {
                triggerSave();
                return;
            }
            if (vk == 'R') {
                if (generation_.state != GenerationState::Running) triggerRefresh();
                return;
            }
            if (vk == VK_TAB) {
                moveFocus(shift ? -1 : 1);
                return;
            }
            if (vk == VK_PRIOR) { // PageUp
                setSelectedRadius(selectedRadius_ + 16U);
                return;
            }
            if (vk == VK_NEXT) { // PageDown
                setSelectedRadius(selectedRadius_ > SettingsMenu::kMinRadiusChunks + 16U
                                      ? selectedRadius_ - 16U
                                      : SettingsMenu::kMinRadiusChunks);
                return;
            }
            if (vk == VK_HOME && focused_ == ControlId::Slider) {
                setSelectedRadius(SettingsMenu::kMinRadiusChunks);
                return;
            }
            if (vk == VK_END && focused_ == ControlId::Slider) {
                setSelectedRadius(SettingsMenu::kMaxRadiusChunks);
                return;
            }
            if (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) {
                const unsigned step = shift ? 1U : 4U;
                setSelectedRadius(selectedRadius_ > SettingsMenu::kMinRadiusChunks + step
                                      ? selectedRadius_ - step
                                      : SettingsMenu::kMinRadiusChunks);
                return;
            }
            if (vk == VK_OEM_PLUS || vk == VK_ADD) {
                const unsigned step = shift ? 1U : 4U;
                setSelectedRadius(selectedRadius_ + step);
                return;
            }

            if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
                if (focused_ == ControlId::Slider) {
                    const unsigned step = ctrl ? 16U : (shift ? 8U : ((vk == VK_UP || vk == VK_DOWN) ? 4U : 1U));
                    if (vk == VK_LEFT || vk == VK_DOWN) {
                        setSelectedRadius(selectedRadius_ > SettingsMenu::kMinRadiusChunks + step
                                              ? selectedRadius_ - step
                                              : SettingsMenu::kMinRadiusChunks);
                    } else {
                        setSelectedRadius(selectedRadius_ + step);
                    }
                    return;
                }
                if (focused_ >= ControlId::Preset0 && focused_ <= ControlId::Preset4 &&
                    (vk == VK_LEFT || vk == VK_RIGHT)) {
                    const int idx = static_cast<int>(focused_) - static_cast<int>(ControlId::Preset0);
                    const int next = std::clamp(idx + (vk == VK_RIGHT ? 1 : -1), 0, 4);
                    focused_ = static_cast<ControlId>(static_cast<int>(ControlId::Preset0) + next);
                    invalidate();
                    return;
                }
                if ((focused_ == ControlId::Refresh || focused_ == ControlId::Save) &&
                    (vk == VK_LEFT || vk == VK_RIGHT)) {
                    focused_ = (focused_ == ControlId::Refresh) ? ControlId::Save : ControlId::Refresh;
                    invalidate();
                    return;
                }
                moveFocus((vk == VK_RIGHT || vk == VK_DOWN) ? 1 : -1);
                return;
            }

            if (vk == VK_RETURN) {
                if (focused_ == ControlId::Slider) {
                    triggerSave();
                } else {
                    activateControl(focused_);
                }
                return;
            }
            if (vk == VK_SPACE) {
                if (focused_ != ControlId::Slider) {
                    activateControl(focused_);
                }
                return;
            }
        }

        void drawFocusOutline(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* solidBrush, D2D1_ROUNDED_RECT rr) {
            solidBrush->SetColor(art::Palette::focusRing);
            rt->DrawRoundedRectangle(rr, solidBrush, 1.8F);
        }

        void renderToDc(HDC hdc) {
            if (!hwnd_ || !hdc || !d2dFactory_) {
                return;
            }
            RECT rc{};
            if (!GetClientRect(hwnd_, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
                return;
            }
            const auto props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                static_cast<float>(dpi_), static_cast<float>(dpi_));
            ComPtr<ID2D1DCRenderTarget> dcTarget;
            if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, dcTarget.GetAddressOf()))) {
                return;
            }
            if (FAILED(dcTarget->BindDC(hdc, &rc))) {
                return;
            }
            dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            ComPtr<ID2D1SolidColorBrush> dcBrush;
            if (FAILED(dcTarget->CreateSolidColorBrush(art::Palette::textPrimary, dcBrush.GetAddressOf()))) {
                return;
            }
            dcTarget->BeginDraw();
            drawScene(dcTarget.Get(), dcBrush.Get());
            dcTarget->EndDraw();
        }

        void render() {
            if (!hwnd_ || !ensureDeviceResources()) {
                return;
            }

            renderTarget_->BeginDraw();
            drawScene(renderTarget_.Get(), brush_.Get());
            const HRESULT hr = renderTarget_->EndDraw();
            if (hr == D2DERR_RECREATE_TARGET) {
                releaseDeviceResources();
                invalidate();
            }
        }

        void drawScene(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* solidBrush) {
            rt->SetTransform(D2D1::Matrix3x2F::Identity());

            const float w = art::kWindowWidth;
            const float h = art::kWindowHeight;
            const float visNorm = radiusToNorm(visualRadius_);
            const float appliedNorm = radiusToNorm(static_cast<float>(appliedRadius_));
            const bool hasUnsaved = (selectedRadius_ != appliedRadius_);

            // 1. Canvas vertical slate gradient
            {
                const D2D1_GRADIENT_STOP stops[2] = {
                    {0.0F, art::Palette::canvasTop},
                    {1.0F, art::Palette::canvasBottom},
                };
                ComPtr<ID2D1GradientStopCollection> coll;
                ComPtr<ID2D1LinearGradientBrush> bgBrush;
                if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, 0.0F), D2D1::Point2F(0.0F, h)),
                        coll.Get(), bgBrush.GetAddressOf()))) {
                    rt->FillRectangle(D2D1::RectF(0.0F, 0.0F, w, h), bgBrush.Get());
                } else {
                    rt->Clear(art::Palette::canvasTop);
                }
            }

            // 2. Live Atmospheric Horizon Diorama Banner
            art::drawHorizonBanner(d2dFactory_.Get(), rt, solidBrush,
                                   w, art::kBannerHeight, visNorm, appliedNorm, hasUnsaved);

            // 3. Header Emblem, Title, F7 Pill Badge, Subtitle
            art::drawHorizonEmblem(rt, solidBrush, 20.0F, 16.0F, 32.0F);

            // Soft dark legibility shadow behind header title
            solidBrush->SetColor(art::rgba(5, 12, 20, 0.58F));
            rt->DrawTextW(L"\x9065\x8FDC\x5730\x5E73\x7EBF", 5, formats_.title.Get(),
                          D2D1::RectF(62.8F, 14.2F, 180.0F, 37.2F), solidBrush);
            solidBrush->SetColor(art::Palette::textPrimary);
            rt->DrawTextW(L"\x9065\x8FDC\x5730\x5E73\x7EBF", 5, formats_.title.Get(),
                          D2D1::RectF(62.0F, 13.0F, 179.0F, 36.0F), solidBrush);

            // "设置 · F7" frosted badge beside title
            {
                const D2D1_RECT_F badgeRect = D2D1::RectF(162.0F, 15.5F, 228.0F, 34.5F);
                const D2D1_ROUNDED_RECT badgeRR = D2D1::RoundedRect(badgeRect, 9.5F, 9.5F);
                solidBrush->SetColor(art::rgba(11, 24, 38, 0.72F));
                rt->FillRoundedRectangle(badgeRR, solidBrush);
                solidBrush->SetColor(art::rgba(125, 211, 252, 0.36F));
                rt->DrawRoundedRectangle(badgeRR, solidBrush, 1.0F);
                solidBrush->SetColor(art::Palette::skyLight);
                const std::wstring_view badgeText = L"\x8BBE\x7F6E \x00B7 F7"; // 设置 · F7
                rt->DrawTextW(badgeText.data(), static_cast<UINT32>(badgeText.size()),
                              formats_.badge.Get(), badgeRect, solidBrush);
            }

            // Subtitle below title
            solidBrush->SetColor(art::rgba(196, 220, 238, 0.90F));
            const std::wstring_view subText = L"HorizonBedrock \x8FDC\x666F\x89C6\x754C\x63A7\x5236\x53F0";
            rt->DrawTextW(subText.data(), static_cast<UINT32>(subText.size()),
                          formats_.subtitle.Get(), D2D1::RectF(62.0F, 35.0F, 320.0F, 51.0F), solidBrush);

            // Top-right Close ("×") Button
            {
                const float hv = hoverAlpha_[toIndex(ControlId::Close)];
                const float pr = pressAlpha_[toIndex(ControlId::Close)];
                const D2D1_ROUNDED_RECT closeRR = D2D1::RoundedRect(layout_.closeBtn, 8.0F, 8.0F);
                const D2D1_COLOR_F bg = art::lerpColor(
                    art::rgba(10, 20, 32, 0.50F),
                    pr > 0.3F ? art::rgba(190, 58, 72, 0.92F) : art::rgba(224, 79, 95, 0.85F),
                    hv);
                solidBrush->SetColor(bg);
                rt->FillRoundedRectangle(closeRR, solidBrush);
                solidBrush->SetColor(art::lerpColor(art::rgba(165, 208, 236, 0.22F), art::rgba(255, 195, 202, 0.55F), hv));
                rt->DrawRoundedRectangle(closeRR, solidBrush, 1.0F);
                const D2D1_POINT_2F center{
                    (layout_.closeBtn.left + layout_.closeBtn.right) * 0.5F,
                    (layout_.closeBtn.top + layout_.closeBtn.bottom) * 0.5F,
                };
                art::drawCloseIcon(rt, solidBrush, roundStroke_.Get(), center, 4.8F,
                                   art::lerpColor(art::rgba(216, 232, 245, 0.88F), art::rgba(255, 255, 255), hv));
                if (keyboardNav_ && focused_ == ControlId::Close) {
                    drawFocusOutline(rt, solidBrush, D2D1::RoundedRect(insetRect(layout_.closeBtn, -2.0F, -2.0F), 9.5F, 9.5F));
                }
            }

            // 4. Primary Settings Card
            {
                const D2D1_ROUNDED_RECT cardRR = D2D1::RoundedRect(layout_.card, 12.0F, 12.0F);
                const D2D1_GRADIENT_STOP stops[2] = {
                    {0.0F, art::Palette::cardTop},
                    {1.0F, art::Palette::cardBottom},
                };
                ComPtr<ID2D1GradientStopCollection> coll;
                ComPtr<ID2D1LinearGradientBrush> cardBrush;
                if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(0.0F, layout_.card.top), D2D1::Point2F(0.0F, layout_.card.bottom)),
                        coll.Get(), cardBrush.GetAddressOf()))) {
                    rt->FillRoundedRectangle(cardRR, cardBrush.Get());
                } else {
                    solidBrush->SetColor(art::Palette::cardTop);
                    rt->FillRoundedRectangle(cardRR, solidBrush);
                }
                solidBrush->SetColor(art::Palette::cardBorder);
                rt->DrawRoundedRectangle(cardRR, solidBrush, 1.0F);

                // Subtle top specular line inside card
                solidBrush->SetColor(art::Palette::cardTopSheen);
                rt->DrawLine(
                    D2D1::Point2F(layout_.card.left + 14.0F, layout_.card.top + 1.0F),
                    D2D1::Point2F(layout_.card.right - 14.0F, layout_.card.top + 1.0F),
                    solidBrush, 1.0F);
            }

            // Card Header Row: Title/Description (left) + Chunks & Blocks Readout (right)
            {
                solidBrush->SetColor(art::Palette::textPrimary);
                const std::wstring_view heading = L"\x8FDC\x666F\x6E32\x67D3\x534A\x5F84"; // 远景渲染半径
                rt->DrawTextW(heading.data(), static_cast<UINT32>(heading.size()),
                              formats_.sectionTitle.Get(), D2D1::RectF(38.0F, 173.0F, 240.0F, 195.0F),
                              solidBrush);

                solidBrush->SetColor(art::Palette::textMuted);
                const std::wstring_view desc = L"\x8C03\x6574\x539F\x7248\x89C6\x8DDD\x4E4B\x5916\x7684 LOD \x5730\x5F62\x8986\x76D6\x8303\x56F4";
                rt->DrawTextW(desc.data(), static_cast<UINT32>(desc.size()),
                              formats_.sectionDesc.Get(), D2D1::RectF(38.0F, 196.0F, 286.0F, 213.0F),
                              solidBrush);

                // Blocks readout pill (far right, cleanly formatted e.g. "2,048 格")
                const unsigned blocks = selectedRadius_ * SettingsMenu::kBlocksPerChunk;
                const std::wstring blockText = formatGroupedNumber(blocks) + L" \x683C";
                const D2D1_RECT_F pillRect = D2D1::RectF(390.0F, 178.0F, 462.0F, 204.0F);
                const D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(pillRect, 7.0F, 7.0F);
                solidBrush->SetColor(art::rgba(16, 40, 56, 0.92F));
                rt->FillRoundedRectangle(pillRR, solidBrush);
                solidBrush->SetColor(art::rgba(56, 189, 248, 0.34F));
                rt->DrawRoundedRectangle(pillRR, solidBrush, 1.0F);
                solidBrush->SetColor(art::Palette::skyLight);
                rt->DrawTextW(blockText.c_str(), static_cast<UINT32>(blockText.size()),
                              formats_.blockPill.Get(), pillRect, solidBrush);

                // "区块" unit beside big numeric readout
                solidBrush->SetColor(art::Palette::textSecondary);
                const std::wstring_view unit = L"\x533A\x5757";
                rt->DrawTextW(unit.data(), static_cast<UINT32>(unit.size()),
                              formats_.valueUnit.Get(), D2D1::RectF(356.0F, 183.0F, 388.0F, 205.0F),
                              solidBrush);

                // Hero numeric chunks readout
                const std::wstring radiusStr = std::to_wstring(selectedRadius_);
                solidBrush->SetColor(hasUnsaved ? art::rgba(255, 249, 232) : art::Palette::textPrimary);
                rt->DrawTextW(radiusStr.c_str(), static_cast<UINT32>(radiusStr.size()),
                              formats_.valueHuge.Get(), D2D1::RectF(286.0F, 171.0F, 353.0F, 206.0F),
                              solidBrush);
            }

            // 5. Stepper Buttons ("−" and "+")
            const auto drawStepper = [&](ControlId id, bool isPlus, bool enabled) {
                const D2D1_RECT_F rect = layout_.rectFor(id);
                const float hv = enabled ? hoverAlpha_[toIndex(id)] : 0.0F;
                const float pr = enabled ? pressAlpha_[toIndex(id)] : 0.0F;
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 8.0F, 8.0F);
                const D2D1_COLOR_F bg = !enabled
                    ? art::rgba(15, 22, 32, 0.70F)
                    : (pr > 0.3F ? art::rgba(18, 29, 42) : art::lerpColor(art::rgba(20, 31, 44), art::rgba(31, 47, 66), hv));
                solidBrush->SetColor(bg);
                rt->FillRoundedRectangle(rr, solidBrush);
                solidBrush->SetColor(enabled
                    ? art::lerpColor(art::rgba(148, 198, 232, 0.18F), art::rgba(125, 211, 252, 0.55F), hv)
                    : art::rgba(148, 198, 232, 0.08F));
                rt->DrawRoundedRectangle(rr, solidBrush, 1.0F);
                const D2D1_POINT_2F c{(rect.left + rect.right) * 0.5F, (rect.top + rect.bottom) * 0.5F};
                art::drawStepperIcon(rt, solidBrush, roundStroke_.Get(), c, isPlus,
                                     enabled ? art::lerpColor(art::Palette::textSecondary, art::Palette::textPrimary, hv)
                                             : art::rgba(82, 102, 122, 0.65F));
                if (keyboardNav_ && focused_ == id) {
                    drawFocusOutline(rt, solidBrush, D2D1::RoundedRect(insetRect(rect, -2.0F, -2.0F), 9.5F, 9.5F));
                }
            };
            drawStepper(ControlId::StepMinus, false, selectedRadius_ > SettingsMenu::kMinRadiusChunks);
            drawStepper(ControlId::StepPlus, true, selectedRadius_ < SettingsMenu::kMaxRadiusChunks);

            // 6. Custom High-Craft Slider Track, Applied Ghost Marker, Ticks & Glowing Thumb
            {
                const D2D1_RECT_F tr = layout_.sliderTrack;
                const float trackW = tr.right - tr.left;
                const float cy = (tr.top + tr.bottom) * 0.5F;
                const float thumbX = tr.left + trackW * visNorm;
                const float hv = hoverAlpha_[toIndex(ControlId::Slider)];
                const float pr = pressAlpha_[toIndex(ControlId::Slider)];

                // Recessed groove
                const D2D1_ROUNDED_RECT trackRR = D2D1::RoundedRect(tr, 3.0F, 3.0F);
                solidBrush->SetColor(art::Palette::trackRecess);
                rt->FillRoundedRectangle(trackRR, solidBrush);
                solidBrush->SetColor(art::Palette::trackBorder);
                rt->DrawRoundedRectangle(trackRR, solidBrush, 1.0F);

                // Active gradient fill
                if (thumbX > tr.left + 1.0F) {
                    const D2D1_GRADIENT_STOP stops[3] = {
                        {0.00F, art::Palette::emerald},
                        {0.74F, art::Palette::sky},
                        {1.00F, visNorm > 0.72F ? art::Palette::amber : art::Palette::skyLight},
                    };
                    ComPtr<ID2D1GradientStopCollection> coll;
                    ComPtr<ID2D1LinearGradientBrush> fillBrush;
                    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, coll.GetAddressOf())) &&
                        SUCCEEDED(rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(tr.left, cy), D2D1::Point2F(tr.right, cy)),
                            coll.Get(), fillBrush.GetAddressOf()))) {
                        rt->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(tr.left, tr.top, thumbX, tr.bottom), 3.0F, 3.0F),
                            fillBrush.Get());
                    }
                }

                // Subtle applied-value ghost marker when unsaved
                if (hasUnsaved) {
                    const float ax = tr.left + trackW * appliedNorm;
                    solidBrush->SetColor(art::rgba(246, 191, 79, 0.88F));
                    rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(ax - 1.5F, tr.top - 4.0F, ax + 1.5F, tr.bottom + 4.0F), 1.5F, 1.5F),
                        solidBrush);
                }

                // Tick marks follow the logarithmic distance scale.
                for (const unsigned tick : kTickChunks) {
                    const float tx = tr.left + trackW * radiusToNorm(static_cast<float>(tick));
                    const bool nearSelected = std::abs(static_cast<int>(selectedRadius_) - static_cast<int>(tick)) <= 4;
                    solidBrush->SetColor(nearSelected ? art::Palette::skyLight : art::rgba(130, 158, 184, 0.35F));
                    rt->DrawLine(D2D1::Point2F(tx, tr.bottom + 4.0F),
                                 D2D1::Point2F(tx, tr.bottom + 8.0F), solidBrush, 1.1F);
                    const std::wstring label = std::to_wstring(tick);
                    solidBrush->SetColor(nearSelected ? art::Palette::skyLight : art::Palette::textSubtle);
                    rt->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()),
                                  formats_.tickLabel.Get(),
                                  D2D1::RectF(tx - 18.0F, tr.bottom + 8.0F, tx + 18.0F, tr.bottom + 22.0F),
                                  solidBrush);
                }

                // Thumb outer halo + keyboard focus ring
                const float thumbRadius = 9.2F + 1.4F * hv - 0.5F * pr;
                if (hv > 0.02F || (keyboardNav_ && focused_ == ControlId::Slider)) {
                    solidBrush->SetColor(art::rgba(56, 189, 248, 0.22F + 0.14F * hv));
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), thumbRadius + 5.5F, thumbRadius + 5.5F), solidBrush);
                }
                // Soft drop shadow
                solidBrush->SetColor(art::rgba(4, 9, 15, 0.55F));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy + 1.5F), thumbRadius + 0.5F, thumbRadius + 0.5F), solidBrush);
                // Crisp luminous body
                solidBrush->SetColor(art::rgba(238, 248, 255));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), thumbRadius, thumbRadius), solidBrush);
                // Accent inner core
                const D2D1_COLOR_F coreColor = visNorm > 0.72F
                    ? art::lerpColor(art::Palette::sky, art::Palette::amber, (visNorm - 0.72F) / 0.28F)
                    : art::lerpColor(art::Palette::emerald, art::Palette::sky, visNorm / 0.72F);
                solidBrush->SetColor(coreColor);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), 4.2F + 0.5F * pr, 4.2F + 0.5F * pr), solidBrush);

                if (keyboardNav_ && focused_ == ControlId::Slider) {
                    solidBrush->SetColor(art::Palette::focusRing);
                    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), thumbRadius + 3.2F, thumbRadius + 3.2F), solidBrush, 1.8F);
                }
            }

            // Quick presets
            for (std::size_t i = 0; i < kPresetChunks.size(); ++i) {
                const auto id = static_cast<ControlId>(static_cast<int>(ControlId::Preset0) + static_cast<int>(i));
                const D2D1_RECT_F rect = layout_.presets[i];
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 7.5F, 7.5F);
                const bool active = (selectedRadius_ == kPresetChunks[i]);
                const float hv = hoverAlpha_[toIndex(id)];
                const float pr = pressAlpha_[toIndex(id)];

                if (active) {
                    const D2D1_GRADIENT_STOP stops[2] = {
                        {0.0F, art::Palette::chipSelectedTop},
                        {1.0F, art::Palette::chipSelectedBottom},
                    };
                    ComPtr<ID2D1GradientStopCollection> coll;
                    ComPtr<ID2D1LinearGradientBrush> chipBrush;
                    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
                        SUCCEEDED(rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, rect.top), D2D1::Point2F(0.0F, rect.bottom)),
                            coll.Get(), chipBrush.GetAddressOf()))) {
                        rt->FillRoundedRectangle(rr, chipBrush.Get());
                    }
                    solidBrush->SetColor(art::rgba(56, 189, 248, 0.72F));
                    rt->DrawRoundedRectangle(rr, solidBrush, 1.25F);
                } else {
                    solidBrush->SetColor(pr > 0.3F ? art::rgba(14, 22, 32)
                                                   : art::lerpColor(art::Palette::chipBg, art::Palette::chipHover, hv));
                    rt->FillRoundedRectangle(rr, solidBrush);
                    solidBrush->SetColor(art::lerpColor(art::rgba(148, 198, 232, 0.14F), art::rgba(125, 211, 252, 0.44F), hv));
                    rt->DrawRoundedRectangle(rr, solidBrush, 1.0F);
                }

                const std::wstring text = std::to_wstring(kPresetChunks[i]) + L" \x533A\x5757";
                solidBrush->SetColor(active ? art::rgba(230, 248, 255)
                                            : art::lerpColor(art::Palette::textSecondary, art::Palette::textPrimary, hv));
                rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                              formats_.chip.Get(), rect, solidBrush);

                if (keyboardNav_ && focused_ == id) {
                    drawFocusOutline(rt, solidBrush, D2D1::RoundedRect(insetRect(rect, -2.0F, -2.0F), 9.0F, 9.0F));
                }
            }

            // 8. Scale Tier & Sync Status Strip inside Card
            {
                solidBrush->SetColor(art::Palette::cardDivider);
                rt->DrawLine(D2D1::Point2F(38.0F, 318.0F), D2D1::Point2F(w - 38.0F, 318.0F), solidBrush, 1.0F);

                D2D1_COLOR_F tierDot = art::Palette::emerald;
                std::wstring tierName;
                if (selectedRadius_ <= 48) {
                    tierDot = art::Palette::emerald;
                    tierName = L"\x8F7B\x8F7D\x8FD1\x666F"; // 轻载近景
                } else if (selectedRadius_ <= 128) {
                    tierDot = art::Palette::emeraldSoft;
                    tierName = L"\x5E73\x8861\x8FDC\x666F"; // 平衡远景
                } else if (selectedRadius_ <= 192) {
                    tierDot = art::Palette::sky;
                    tierName = L"\x8FBD\x9614\x89C6\x754C"; // 辽阔视界
                } else {
                    tierDot = art::Palette::amber;
                    tierName = L"\x6781\x9650\x89C6\x754C"; // 极限视界
                }

                const unsigned diameterBlocks = selectedRadius_ * SettingsMenu::kBlocksPerChunk * 2U;
                std::wstring scaleInfo = tierName + L" \x00B7 \x76F4\x5F84 " +
                    formatGroupedNumber(diameterBlocks) + L" \x683C";
                if (selectedRadius_ > 192) {
                    scaleInfo += L" (\x8F83\x9AD8\x5F00\x9500)"; // (较高开销)
                }

                solidBrush->SetColor(tierDot);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(43.0F, 333.5F), 3.2F, 3.2F), solidBrush);
                solidBrush->SetColor(art::Palette::textSecondary);
                formats_.status->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                rt->DrawTextW(scaleInfo.c_str(), static_cast<UINT32>(scaleInfo.size()),
                              formats_.status.Get(), D2D1::RectF(52.0F, 323.0F, 316.0F, 344.0F), solidBrush);

                // Right-aligned applied/unsaved indicator
                const std::wstring syncText = hasUnsaved
                    ? std::format(L"\x5F85\x5E94\x7528 (\x5F53\x524D {})", appliedRadius_)
                    : L"\x5F53\x524D\x5DF2\x751F\x6548"; // 当前已生效
                solidBrush->SetColor(hasUnsaved ? art::Palette::amber : art::Palette::emeraldSoft);
                formats_.status->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                rt->DrawTextW(syncText.c_str(), static_cast<UINT32>(syncText.size()),
                              formats_.status.Get(), D2D1::RectF(318.0F, 323.0F, w - 38.0F, 344.0F), solidBrush);
            }

            // 9. Action Buttons Row: "刷新附近区块" (Left) & "保存应用" (Right)
            // Secondary Button: Refresh Nearby Chunks
            {
                const D2D1_RECT_F rect = layout_.refreshBtn;
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 10.0F, 10.0F);
                const float hv = hoverAlpha_[toIndex(ControlId::Refresh)];
                const float pr = pressAlpha_[toIndex(ControlId::Refresh)];

                if (pr > 0.35F) {
                    solidBrush->SetColor(art::Palette::secondaryBtnPress);
                    rt->FillRoundedRectangle(rr, solidBrush);
                } else {
                    const D2D1_GRADIENT_STOP stops[2] = {
                        {0.0F, art::lerpColor(art::Palette::secondaryBtnTop, art::Palette::secondaryBtnHoverTop, hv)},
                        {1.0F, art::lerpColor(art::Palette::secondaryBtnBottom, art::Palette::secondaryBtnHoverBottom, hv)},
                    };
                    ComPtr<ID2D1GradientStopCollection> coll;
                    ComPtr<ID2D1LinearGradientBrush> btnBrush;
                    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
                        SUCCEEDED(rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, rect.top), D2D1::Point2F(0.0F, rect.bottom)),
                            coll.Get(), btnBrush.GetAddressOf()))) {
                        rt->FillRoundedRectangle(rr, btnBrush.Get());
                    }
                }
                solidBrush->SetColor(art::lerpColor(art::rgba(125, 211, 252, 0.26F), art::rgba(125, 211, 252, 0.62F), hv));
                rt->DrawRoundedRectangle(rr, solidBrush, 1.1F);

                const float cy = (rect.top + rect.bottom) * 0.5F;
                if (generation_.state == GenerationState::Running) {
                    const float x = (rect.left + rect.right) * 0.5F - 35.0F;
                    solidBrush->SetColor(art::rgba(255,178,119));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x-5,cy-5,x+5,cy+5),1,1),solidBrush);
                } else art::drawRefreshIcon(d2dFactory_.Get(), rt, solidBrush, roundStroke_.Get(),
                                     D2D1::Point2F(rect.left + 58.0F, cy), 1.0F, refreshSpin_,
                                     art::lerpColor(art::Palette::skyLight, art::rgba(255, 255, 255), hv));

                solidBrush->SetColor(art::lerpColor(art::rgba(222, 238, 250), art::rgba(255, 255, 255), hv));
                const std::wstring_view label = generation_.state == GenerationState::Running ? L"停止生成" : L"生成并刷新远景";
                rt->DrawTextW(label.data(), static_cast<UINT32>(label.size()),
                              formats_.button.Get(),
                              D2D1::RectF(rect.left + 22.0F, rect.top, rect.right, rect.bottom),
                              solidBrush);

                if (keyboardNav_ && focused_ == ControlId::Refresh) {
                    drawFocusOutline(rt, solidBrush, D2D1::RoundedRect(insetRect(rect, -2.5F, -2.5F), 12.0F, 12.0F));
                }
            }

            // Primary Button: Save & Apply
            {
                const D2D1_RECT_F rect = layout_.saveBtn;
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 10.0F, 10.0F);
                const float hv = hoverAlpha_[toIndex(ControlId::Save)];
                const float pr = pressAlpha_[toIndex(ControlId::Save)];

                // Subtle emerald invitation glow when there are unsaved edits
                if (hasUnsaved) {
                    solidBrush->SetColor(art::rgba(46, 204, 143, 0.16F + 0.10F * hv));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(insetRect(rect, -3.0F, -3.0F), 12.5F, 12.5F), solidBrush);
                }

                const D2D1_COLOR_F topCol = pr > 0.35F
                    ? art::Palette::primaryBtnPressTop
                    : art::lerpColor(art::Palette::primaryBtnTop, art::Palette::primaryBtnHoverTop, hv);
                const D2D1_COLOR_F botCol = pr > 0.35F
                    ? art::Palette::primaryBtnPressBottom
                    : art::lerpColor(art::Palette::primaryBtnBottom, art::Palette::primaryBtnHoverBottom, hv);

                const D2D1_GRADIENT_STOP stops[2] = {{0.0F, topCol}, {1.0F, botCol}};
                ComPtr<ID2D1GradientStopCollection> coll;
                ComPtr<ID2D1LinearGradientBrush> btnBrush;
                if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, rect.top), D2D1::Point2F(0.0F, rect.bottom)),
                        coll.Get(), btnBrush.GetAddressOf()))) {
                    rt->FillRoundedRectangle(rr, btnBrush.Get());
                }
                solidBrush->SetColor(art::lerpColor(art::rgba(167, 243, 208, 0.38F), art::rgba(209, 250, 229, 0.72F), hv));
                rt->DrawRoundedRectangle(rr, solidBrush, 1.1F);

                // Top specular sheen
                solidBrush->SetColor(art::rgba(255, 255, 255, 0.20F));
                rt->DrawLine(D2D1::Point2F(rect.left + 12.0F, rect.top + 1.0F),
                             D2D1::Point2F(rect.right - 12.0F, rect.top + 1.0F), solidBrush, 1.0F);

                const float cy = (rect.top + rect.bottom) * 0.5F;
                art::drawCheckIcon(d2dFactory_.Get(), rt, solidBrush, roundStroke_.Get(),
                                   D2D1::Point2F(rect.left + 74.0F, cy), 1.0F, art::rgba(255, 255, 255));

                solidBrush->SetColor(art::rgba(255, 255, 255));
                const std::wstring_view label = L"\x4FDD\x5B58\x5E94\x7528"; // 保存应用
                rt->DrawTextW(label.data(), static_cast<UINT32>(label.size()),
                              formats_.button.Get(),
                              D2D1::RectF(rect.left + 20.0F, rect.top, rect.right, rect.bottom),
                              solidBrush);

                if (keyboardNav_ && focused_ == ControlId::Save) {
                    drawFocusOutline(rt, solidBrush, D2D1::RoundedRect(insetRect(rect, -2.5F, -2.5F), 12.0F, 12.0F));
                }
            }

            // 10. Footer Shortcut Legend / Animated Confirmation Toast
            if (generation_.state != GenerationState::Idle) {
                const auto& g = generation_;
                const auto done = std::min(g.completed,g.total);
                const auto fraction = g.total ? static_cast<float>(done) / g.total : 0.f;
                const wchar_t* state = L"正在生成";
                if (g.state == GenerationState::Complete) state = L"生成完成";
                if (g.state == GenerationState::Failed) state = L"生成停滞，可重新开始";
                if (g.state == GenerationState::Cancelled) state = L"已停止";
                const auto label = g.state == GenerationState::NoWorld ? std::wstring(L"请先进入本机世界，再生成远景") :
                    g.state == GenerationState::Unavailable ? std::wstring(L"已请求刷新；预生成仅支持本机世界") :
                    std::format(L"{} · {} 区块半径　　{} / {} 区块　{}%",state,g.radius,
                        formatGroupedNumber(done),formatGroupedNumber(g.total),g.total ? std::uint64_t{done} * 100 / g.total : 0);
                solidBrush->SetColor(art::Palette::textPrimary);
                rt->DrawTextW(label.data(),static_cast<UINT32>(label.size()),formats_.footer.Get(),
                    D2D1::RectF(20,413,w-20,438),solidBrush);
                if (g.total && g.state != GenerationState::Unavailable && g.state != GenerationState::NoWorld) {
                    solidBrush->SetColor(art::rgba(56,86,100));
                    rt->FillRectangle(D2D1::RectF(22,439,w-22,444),solidBrush);
                    solidBrush->SetColor(art::Palette::skyLight);
                    rt->FillRectangle(D2D1::RectF(22,439,22+(w-44)*fraction,444),solidBrush);
                }
            }
            if (toastAlpha_ > 0.02F && toastKind_ != ToastKind::None) {
                const bool isSave = (toastKind_ == ToastKind::Saved);
                const bool failed = toastKind_ == ToastKind::Error;
                const D2D1_RECT_F toastRect = D2D1::RectF(38.0F, 450.0F, w - 38.0F, 476.0F);
                const D2D1_ROUNDED_RECT toastRR = D2D1::RoundedRect(toastRect, 13.0F, 13.0F);
                solidBrush->SetColor(isSave ? art::rgba(17, 74, 56, 0.78F * toastAlpha_)
                                            : failed ? art::rgba(95,46,21,0.86F*toastAlpha_) : art::rgba(18, 60, 88, 0.78F * toastAlpha_));
                rt->FillRoundedRectangle(toastRR, solidBrush);
                solidBrush->SetColor(isSave ? art::rgba(52, 211, 153, 0.65F * toastAlpha_)
                                            : failed ? art::rgba(245,167,79,0.85F*toastAlpha_) : art::rgba(56, 189, 248, 0.65F * toastAlpha_));
                rt->DrawRoundedRectangle(toastRR, solidBrush, 1.0F);
                solidBrush->SetColor(art::rgba(235, 250, 252, toastAlpha_));
                rt->DrawTextW(toastText_.c_str(), static_cast<UINT32>(toastText_.size()),
                              formats_.footer.Get(), toastRect, solidBrush);
            } else {
                solidBrush->SetColor(art::Palette::textSubtle);
                // ←/→ 调节  ·  Tab 切换焦点  ·  Enter 保存应用  ·  Esc 关闭
                const std::wstring_view hint =
                    L"\x2190/\x2192 \x8C03\x8282  \x00B7  Tab \x5207\x6362\x7126\x70B9  \x00B7  "
                    L"Enter \x4FDD\x5B58\x5E94\x7528  \x00B7  Esc \x5173\x95ED";
                rt->DrawTextW(hint.data(), static_cast<UINT32>(hint.size()),
                              formats_.footer.Get(), layout_.footer, solidBrush);
            }

            const auto libraryRect = layout_.rectFor(ControlId::Library);
            const auto libraryBox = D2D1::RoundedRect(libraryRect, 7, 7);
            solidBrush->SetColor(D2D1::ColorF(0x122c36, 0.95F));
            rt->FillRoundedRectangle(libraryBox, solidBrush);
            solidBrush->SetColor(D2D1::ColorF(hovered_ == ControlId::Library || focused_ == ControlId::Library ? 0x85f4cd : 0x64afa7));
            rt->DrawRoundedRectangle(libraryBox, solidBrush);
            rt->DrawTextW(L"远景数据管理", 6, formats_.chip.Get(), libraryRect, solidBrush);

            // 11. Subtle metallic outer window border & top edge sheen
            solidBrush->SetColor(art::Palette::windowRim);
            rt->DrawRectangle(D2D1::RectF(0.5F, 0.5F, w - 0.5F, h - 0.5F), solidBrush, 1.0F);
            solidBrush->SetColor(art::Palette::windowInnerSheen);
            rt->DrawLine(D2D1::Point2F(1.0F, 1.5F), D2D1::Point2F(w - 1.0F, 1.5F), solidBrush, 1.0F);
        }

        static LRESULT CALLBACK wndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
            WindowSession* self = nullptr;
            if (msg == WM_NCCREATE) {
                const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
                self = static_cast<WindowSession*>(cs->lpCreateParams);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
                self->hwnd_ = hwnd;
            } else {
                self = reinterpret_cast<WindowSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            }
            if (self) {
                return self->handleMessage(msg, wParam, lParam);
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
            switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                BeginPaint(hwnd_, &ps);
                render();
                EndPaint(hwnd_, &ps);
                return 0;
            }

            case WM_PRINTCLIENT:
                renderToDc(reinterpret_cast<HDC>(wParam));
                return 0;

            case WM_SIZE:
                if (renderTarget_) {
                    const UINT w = std::max<UINT>(1U, LOWORD(lParam));
                    const UINT h = std::max<UINT>(1U, HIWORD(lParam));
                    renderTarget_->Resize(D2D1::SizeU(w, h));
                }
                return 0;

            case WM_DPICHANGED: {
                dpi_ = std::clamp<UINT>(HIWORD(wParam), 72U, 480U);
                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                const int physW = MulDiv(static_cast<int>(art::kWindowWidth), static_cast<int>(dpi_), 96);
                const int physH = MulDiv(static_cast<int>(art::kWindowHeight), static_cast<int>(dpi_), 96);
                SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top, physW, physH,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                if (renderTarget_) {
                    renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
                    renderTarget_->Resize(D2D1::SizeU(static_cast<UINT>(physW), static_cast<UINT>(physH)));
                }
                invalidate();
                return 0;
            }

            case WM_NCHITTEST: {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd_, &pt);
                const float x = toDip(pt.x);
                const float y = toDip(pt.y);
                // Allow dragging the window anywhere across the top hero diorama except the Close button.
                if (pointInRect(x, y, layout_.banner) && layout_.hitTest(x,y) == ControlId::None) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }

            case WM_SETCURSOR:
                if (LOWORD(lParam) == HTCLIENT) {
                    const bool interactive = (hovered_ != ControlId::None || draggingSlider_);
                    SetCursor(LoadCursorW(nullptr, interactive ? IDC_HAND : IDC_ARROW));
                    return TRUE;
                }
                break;

            case WM_MOUSEMOVE: {
                if (!trackingLeave_) {
                    TRACKMOUSEEVENT tme{sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd_, 0};
                    if (TrackMouseEvent(&tme)) {
                        trackingLeave_ = true;
                    }
                }
                const float x = toDip(GET_X_LPARAM(lParam));
                const float y = toDip(GET_Y_LPARAM(lParam));
                if (draggingSlider_) {
                    updateSliderFromDipX(x);
                    return 0;
                }
                const ControlId nextHover = layout_.hitTest(x, y);
                if (nextHover != hovered_) {
                    hovered_ = nextHover;
                    ensureAnimRunning();
                }
                return 0;
            }

            case WM_MOUSELEAVE:
                trackingLeave_ = false;
                if (hovered_ != ControlId::None) {
                    hovered_ = ControlId::None;
                    ensureAnimRunning();
                }
                return 0;

            case WM_LBUTTONDOWN: {
                SetFocus(hwnd_);
                keyboardNav_ = false;
                const float x = toDip(GET_X_LPARAM(lParam));
                const float y = toDip(GET_Y_LPARAM(lParam));
                const ControlId hit = layout_.hitTest(x, y);
                if (hit != ControlId::None) {
                    focused_ = hit;
                    pressed_ = hit;
                    SetCapture(hwnd_);
                    if (hit == ControlId::Slider) {
                        draggingSlider_ = true;
                        updateSliderFromDipX(x);
                    }
                    ensureAnimRunning();
                    invalidate();
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const float x = toDip(GET_X_LPARAM(lParam));
                const float y = toDip(GET_Y_LPARAM(lParam));
                const ControlId wasPressed = pressed_;
                const bool wasDragging = draggingSlider_;
                pressed_ = ControlId::None;
                draggingSlider_ = false;
                if (GetCapture() == hwnd_) {
                    ReleaseCapture();
                }
                if (wasDragging) {
                    updateSliderFromDipX(x);
                } else if (wasPressed != ControlId::None && layout_.hitTest(x, y) == wasPressed) {
                    activateControl(wasPressed);
                }
                ensureAnimRunning();
                return 0;
            }

            case WM_CAPTURECHANGED:
                pressed_ = ControlId::None;
                draggingSlider_ = false;
                ensureAnimRunning();
                return 0;

            case WM_MOUSEWHEEL: {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const unsigned step = ctrl ? 16U : (shift ? 1U : 4U);
                if (delta > 0) {
                    setSelectedRadius(selectedRadius_ + step);
                } else if (delta < 0) {
                    setSelectedRadius(selectedRadius_ > SettingsMenu::kMinRadiusChunks + step
                                          ? selectedRadius_ - step
                                          : SettingsMenu::kMinRadiusChunks);
                }
                return 0;
            }

            case WM_KEYDOWN:
                if ((lParam & (1L << 30)) && (wParam == 'R' || wParam == VK_RETURN || wParam == VK_SPACE)) return 0;
                handleKeyDown(wParam);
                return 0;

            case WM_ACTIVATEAPP:
                if (wParam == FALSE) {
                    // Drop topmost if the user switched to another application so we don't cover external apps.
                    DWORD fgPid = 0;
                    if (const HWND fg = GetForegroundWindow()) {
                        GetWindowThreadProcessId(fg, &fgPid);
                    }
                    if (fgPid != GetCurrentProcessId() && isTopmost_) {
                        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                        isTopmost_ = false;
                    }
                } else if (!isTopmost_) {
                    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    isTopmost_ = true;
                }
                return 0;

            case WM_TIMER:
                if (wParam == kAnimTimerId) {
                    stepAnimation();
                    return 0;
                }
                if (wParam == kOwnerWatchTimerId) {
                    if (owner_ && !IsWindow(owner_)) {
                        requestClose(false);
                    }
                    return 0;
                }
                break;

            case kMsgSyncShow:
                handleSyncShow();
                return 0;

            case kMsgProgress:
                { std::lock_guard lock(impl_.mutex); generation_ = impl_.progress; }
                if (toastKind_ == ToastKind::Requested && generation_.state != GenerationState::Idle)
                    toastKind_ = ToastKind::None;
                invalidate();
                return 0;

            case kMsgSaveResult:
                appliedRadius_ = static_cast<unsigned>(wParam);
                if (lParam) feedback(ToastKind::Saved,std::format(L"已保存并应用 {} 区块",appliedRadius_));
                else feedback(ToastKind::Error,std::format(L"保存失败，当前仍为 {} 区块",appliedRadius_));
                return 0;

            case kMsgSyncRadius: {
                unsigned radius;
                { std::lock_guard lock(impl_.mutex); radius = impl_.requestedRadius; }
                if (selectedRadius_ == appliedRadius_) setSelectedRadius(radius);
                appliedRadius_ = radius;
                invalidate();
                return 0;
            }

            case kMsgCloseMenu:
                requestClose(false);
                return 0;

            case WM_CLOSE:
                requestClose(true);
                return 0;

            case WM_DESTROY:
                stopAnimIfSettled();
                KillTimer(hwnd_, kOwnerWatchTimerId);
                {
                    std::lock_guard lock(impl_.mutex);
                    if (impl_.hwnd == hwnd_) {
                        impl_.hwnd = nullptr;
                        impl_.state = ThreadState::ClosingWindow;
                    }
                }
                impl_.cv.notify_all();
                PostQuitMessage(0);
                return 0;

            default:
                break;
            }
            return DefWindowProcW(hwnd_, msg, wParam, lParam);
        }

        Impl& impl_;
        GraphicsLibraries& libs_;
        Layout layout_{};
        std::wstring className_;
        bool classRegistered_{false};

        HWND hwnd_{nullptr};
        HWND dataPanel_{};
        HWND owner_{nullptr};
        UINT dpi_{96};
        bool isTopmost_{true};

        ComPtr<ID2D1Factory> d2dFactory_;
        ComPtr<IDWriteFactory> dwriteFactory_;
        ComPtr<ID2D1StrokeStyle> roundStroke_;
        TextFormats formats_{};
        ComPtr<ID2D1HwndRenderTarget> renderTarget_;
        ComPtr<ID2D1SolidColorBrush> brush_;

        unsigned appliedRadius_{128};
        unsigned selectedRadius_{128};
        float visualRadius_{128.0F};

        ControlId hovered_{ControlId::None};
        ControlId pressed_{ControlId::None};
        ControlId focused_{ControlId::Slider};
        bool keyboardNav_{false};
        bool draggingSlider_{false};
        bool trackingLeave_{false};

        std::array<float, static_cast<std::size_t>(ControlId::Count)> hoverAlpha_{};
        std::array<float, static_cast<std::size_t>(ControlId::Count)> pressAlpha_{};
        float refreshSpin_{0.0F};
        ToastKind toastKind_{ToastKind::None};
        GenerationProgress generation_;
        std::wstring toastText_;
        float toastTimerSec_{0.0F};
        float toastAlpha_{0.0F};

        bool animActive_{false};
        std::chrono::steady_clock::time_point lastTick_{std::chrono::steady_clock::now()};
    };

    void runUiThread() noexcept {
        try {
            GraphicsLibraries libs;
            if (libs.load()) {
                if (libs.setThreadDpiAwarenessContext) {
                    libs.setThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                }
                for (;;) {
                    {
                        WindowSession session(*this, libs);
                        session.createAndRun();
                    }
                    std::lock_guard lock(mutex);
                    hwnd = nullptr;
                    if (!closing && reopenRequested) {
                        reopenRequested = false;
                        state = ThreadState::Starting;
                        continue;
                    }
                    reopenRequested = false;
                    state = ThreadState::Idle;
                    cv.notify_all();
                    return;
                }
            }
        } catch (...) {
            // Never let exceptions escape across thread boundaries into std::terminate.
        }
        {
            std::lock_guard lock(mutex);
            hwnd = nullptr;
            reopenRequested = false;
            state = ThreadState::Idle;
        }
        cv.notify_all();
    }
};

SettingsMenu::SettingsMenu(CacheLibrary library)
    : impl_(std::make_unique<Impl>()) { impl_->library = std::move(library); }

SettingsMenu::~SettingsMenu() noexcept {
    close();
}

void SettingsMenu::show(HWND owner, unsigned radius, std::int64_t epoch) {
    if (impl_) {
        impl_->show(owner, radius, epoch);
    }
}

std::optional<MenuAction> SettingsMenu::takeAction() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->actions.empty()) return {};
    const auto action = impl_->actions.front();
    impl_->actions.pop_front();
    return action;
}

void SettingsMenu::saveResult(unsigned applied, bool success) {
    std::lock_guard lock(impl_->mutex);
    impl_->requestedRadius = applied;
    if (impl_->hwnd) PostMessageW(impl_->hwnd,kMsgSaveResult,applied,success);
}

void SettingsMenu::syncRadius(unsigned radius) {
    std::lock_guard lock(impl_->mutex);
    impl_->requestedRadius = clampRadius(radius);
    if (impl_->hwnd) PostMessageW(impl_->hwnd,kMsgSyncRadius,0,0);
}

void SettingsMenu::setProgress(GenerationProgress progress, std::int64_t epoch) {
    std::lock_guard lock(impl_->mutex);
    impl_->epoch = epoch;
    if (impl_->progress == progress) return;
    impl_->progress = progress;
    if (impl_->hwnd) PostMessageW(impl_->hwnd,kMsgProgress,0,0);
}

void SettingsMenu::close() noexcept {
    if (impl_) {
        impl_->close();
    }
}

} // namespace horizon::ui
