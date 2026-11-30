#include "cache_panel.hpp"
#include <algorithm>
#include <chrono>
#include <format>
#include <memory>

namespace horizon::ui {
namespace {
enum Id { List = 101, Destination, Copy, Erase, Confirm, Back, Status, Heading, Usage, ToLabel, Selection };
std::wstring wide(std::string_view s) {
    if (s.empty())
        return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(size, L' ');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), size);
    return out;
}
struct Panel {
    CacheLibrary library;
    std::vector<lod_storage::CacheEntry> entries;
    std::filesystem::path current;
    std::future<void> work;
    HWND dialog{}, owner{};
    HFONT font{};
    HBRUSH background{}, field{};
    int dpi = 96, pending{};
    ~Panel() {
        if (font)
            DeleteObject(font);
        if (background)
            DeleteObject(background);
        if (field)
            DeleteObject(field);
    }
    int px(int v) const {
        return MulDiv(v, dpi, 96);
    }
    HWND item(int id) const {
        return GetDlgItem(dialog, id);
    }
    void say(const std::wstring &text) {
        SetWindowTextW(item(Status), text.c_str());
    }
    std::wstring label(const lod_storage::CacheEntry &e) const {
        return e.owner && !e.owner->label.empty() ? wide(e.owner->label) : L"旧缓存 " + wide(e.file.substr(0, 16));
    }
    int selected() const {
        return static_cast<int>(SendMessageW(item(List), LB_GETCURSEL, 0, 0));
    }
    int destination() const {
        auto row = SendMessageW(item(Destination), CB_GETCURSEL, 0, 0);
        return row == CB_ERR ? -1 : static_cast<int>(SendMessageW(item(Destination), CB_GETITEMDATA, row, 0));
    }
    void child(int id, const wchar_t *cls, const wchar_t *text, int x, int y, int w, int h, DWORD style = 0) {
        auto control =
            CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, px(x), px(y), px(w), px(h), dialog,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        if (!control)
            throw std::runtime_error("Could not create cache control");
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    void init() {
        using DpiFn = UINT(WINAPI *)(HWND);
        auto getDpi = reinterpret_cast<DpiFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
        if (getDpi)
            dpi = getDpi(owner);
        font = CreateFontW(-px(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                           CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        background = CreateSolidBrush(RGB(20, 33, 46));
        field = CreateSolidBrush(RGB(30, 48, 61));
        RECT rect{0, 0, px(552), px(452)}, host{};
        AdjustWindowRectEx(&rect, GetWindowLongW(dialog, GWL_STYLE), FALSE, GetWindowLongW(dialog, GWL_EXSTYLE));
        GetWindowRect(owner, &host);
        MONITORINFO mon{sizeof(mon)};
        GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mon);
        const int w = rect.right - rect.left, h = rect.bottom - rect.top;
        const int x = std::clamp<int>((host.left + host.right - w) / 2, mon.rcWork.left,
                                      std::max<LONG>(mon.rcWork.left, mon.rcWork.right - w));
        const int y = std::clamp<int>((host.top + host.bottom - h) / 2, mon.rcWork.top,
                                      std::max<LONG>(mon.rcWork.top, mon.rcWork.bottom - h));
        SetWindowPos(dialog, HWND_TOP, x, y, w, h, 0);
        SetWindowTextW(dialog, L"遥远地平线 · 远景数据管理");
        child(Heading, L"STATIC", L"远景缓存", 18, 12, 110, 25);
        child(Usage, L"STATIC", L"", 132, 14, 400, 24, SS_RIGHT);
        child(List, L"LISTBOX", L"", 18, 45, 516, 135,
              WS_BORDER | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT);
        child(Selection, L"STATIC", L"", 18, 187, 516, 42, SS_NOPREFIX);
        child(ToLabel, L"STATIC", L"复用到同一存档的副本", 18, 236, 516, 23);
        child(Destination, L"COMBOBOX", L"", 18, 261, 516, 150, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL);
        child(Copy, L"BUTTON", L"复用所选缓存…", 18, 302, 155, 33, WS_TABSTOP);
        child(Erase, L"BUTTON", L"删除所选缓存…", 184, 302, 145, 33, WS_TABSTOP);
        child(Back, L"BUTTON", L"返回设置", 430, 302, 104, 33, WS_TABSTOP);
        child(Status, L"STATIC", L"", 18, 350, 516, 53, SS_NOPREFIX);
        child(Confirm, L"BUTTON", L"确认执行", 393, 408, 141, 32, WS_TABSTOP);
        reload();
    }
    void reload() {
        current = library.current();
        entries = lod_storage::listCaches(library.root);
        std::uintmax_t total = 0;
        SendMessageW(item(List), LB_RESETCONTENT, 0, 0);
        int initial = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto &e = entries[i];
            total += e.bytes;
            const bool active = library.root / e.file == current;
            std::wstring row = std::format(L"{}{}  ·  {:.1f} MiB  ·  {}", active ? L"当前  " : L"", label(e),
                                           e.bytes / 1048576.0, wide(e.file.substr(e.file.size() - 11, 4)));
            SendMessageW(item(List), LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
            if (active)
                initial = static_cast<int>(i);
        }
        SetWindowTextW(item(Usage),
                       std::format(L"{} 份缓存　共 {:.1f} MiB", entries.size(), total / 1048576.0).c_str());
        if (!entries.empty())
            SendMessageW(item(List), LB_SETCURSEL, initial, 0);
        select();
    }
    void select() {
        pending = 0;
        ShowWindow(item(Confirm), SW_HIDE);
        int i = selected();
        SendMessageW(item(Destination), CB_RESETCONTENT, 0, 0);
        if (i < 0) {
            SetWindowTextW(item(Selection), L"");
            say(L"还没有持久化的远景缓存。");
        } else {
            const auto &src = entries.at(i);
            SetWindowTextW(
                item(Selection),
                (wide(src.file) + L"\n" + (src.owner ? wide(src.owner->location) : L"旧版数据 · 尚未登记存档名称"))
                    .c_str());
            int initial = 0;
            for (std::size_t j = 0; j < entries.size(); ++j)
                if (lod_storage::canReuse(src, entries[j])) {
                    bool active = library.root / entries[j].file == current;
                    const auto text =
                        (active ? L"当前  " : L"") + label(entries[j]) + L"  ·  " + wide(entries[j].file);
                    auto row =
                        SendMessageW(item(Destination), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
                    SendMessageW(item(Destination), CB_SETITEMDATA, row, j);
                    if (active)
                        initial = static_cast<int>(row);
                }
            SendMessageW(item(Destination), CB_SETCURSEL, initial, 0);
            say(destination() >= 0 ? L"确认来源和目标是同一存档的副本。复用包含全部维度与生成进度。"
                                   : L"暂无可用目标。先进入同一存档的副本一次，即可在这里选择它。");
        }
        EnableWindow(item(Copy), i >= 0 && destination() >= 0);
        EnableWindow(item(Erase), i >= 0 && library.root / entries.at(i).file != current);
        if (i >= 0 && library.root / entries.at(i).file == current && destination() < 0)
            say(L"当前缓存正在使用。退出世界后可删除；复用到当前世界时，请先选来源缓存。");
    }
    void command(int id, int notification) {
        if (id == Back || id == IDCANCEL) {
            DestroyWindow(dialog);
            return;
        }
        if (work.valid())
            return;
        if (id == List && notification == LBN_SELCHANGE) {
            select();
            return;
        }
        if (id == Destination && notification == CBN_SELCHANGE) {
            pending = 0;
            ShowWindow(item(Confirm), SW_HIDE);
            say(L"已更改目标。");
            return;
        }
        const int from = selected(), to = destination();
        if (from < 0)
            return;
        if (id == Erase || id == Copy) {
            if (id == Copy && to < 0)
                return;
            pending = id;
            say(id == Erase ? L"永久删除「" + label(entries[from]) +
                                  L"」所有维度的远景缓存和生成记录？游戏存档仍可继续使用。"
                            : L"以「" + label(entries[from]) + L"」完整覆盖「" + label(entries[to]) +
                                  L"」的远景数据？来源保留。请确认两者是同一存档的副本。");
            SetWindowTextW(item(Confirm), id == Erase ? L"确认删除" : L"确认覆盖并复用");
            ShowWindow(item(Confirm), SW_SHOW);
            return;
        }
        if (id == Confirm && pending) {
            bool copy = pending == Copy;
            pending = 0;
            if (copy && to < 0)
                return;
            work = library.submit(copy ? entries[from].file : std::string{}, entries[copy ? to : from].file);
            ShowWindow(item(Confirm), SW_HIDE);
            for (int c : {List, Destination, Copy, Erase})
                EnableWindow(item(c), FALSE);
            say(copy ? L"正在复制各维度的缓存和进度…" : L"正在删除所选缓存…");
            SetTimer(dialog, 1, 200, nullptr);
        }
    }
    void poll() {
        if (!work.valid() || work.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        KillTimer(dialog, 1);
        std::wstring message = L"操作完成。";
        try {
            work.get();
        } catch (const std::exception &e) {
            message = L"操作未完成：" + wide(e.what());
        }
        EnableWindow(item(List), TRUE);
        EnableWindow(item(Destination), TRUE);
        reload();
        say(message);
    }
};

INT_PTR CALLBACK dialogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto *panel = reinterpret_cast<Panel *>(GetWindowLongPtrW(hwnd, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            panel = reinterpret_cast<std::unique_ptr<Panel> *>(lp)->release();
            panel->dialog = hwnd;
            SetWindowLongPtrW(hwnd, DWLP_USER, reinterpret_cast<LONG_PTR>(panel));
            panel->init();
            SetFocus(panel->item(List));
            return FALSE;
        }
        if (!panel)
            return FALSE;
        switch (msg) {
        case WM_COMMAND:
            panel->command(LOWORD(wp), HIWORD(wp));
            return TRUE;
        case WM_TIMER:
            panel->poll();
            return TRUE;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return TRUE;
        case WM_CTLCOLORDLG:
            return reinterpret_cast<INT_PTR>(panel->background);
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORLISTBOX: {
            auto dc = reinterpret_cast<HDC>(wp);
            bool list = msg == WM_CTLCOLORLISTBOX;
            SetBkColor(dc, list ? RGB(30, 48, 61) : RGB(20, 33, 46));
            SetTextColor(dc, RGB(228, 239, 242));
            return reinterpret_cast<INT_PTR>(list ? panel->field : panel->background);
        }
        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, DWLP_USER, 0);
            if (IsWindow(panel->owner))
                SetActiveWindow(panel->owner);
            delete panel;
            return FALSE;
        }
    } catch (const std::exception &e) {
        if (panel)
            panel->say(L"操作未完成：" + wide(e.what()));
    }
    return FALSE;
}
} // namespace
HWND openCachePanel(HWND parent, const CacheLibrary &library) {
    struct alignas(DWORD) Template {
        DLGTEMPLATE dlg;
        WORD menu, cls, title;
    };
    Template layout{};
    layout.dlg.style = WS_CAPTION | WS_SYSMENU | WS_POPUP | DS_MODALFRAME | WS_CLIPCHILDREN;
    auto panel = std::make_unique<Panel>();
    panel->library = library;
    panel->owner = parent;
    auto hwnd = CreateDialogIndirectParamW(GetModuleHandleW(nullptr), &layout.dlg, parent, dialogProc,
                                           reinterpret_cast<LPARAM>(&panel));
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
    }
    return hwnd;
}
} // namespace horizon::ui
