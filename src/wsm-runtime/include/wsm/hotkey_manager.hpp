#pragma once
// RegisterHotKey for the show/hide, quick-launcher and pause/resume hotkeys, plus the launcher palette
// window (type to filter the installed Mac apps, Enter opens, Esc closes). One message thread owns the
// hotkeys and the palette. Callbacks run on that thread and must not block.
#include "wsm/hotkeys.hpp"
#include "wsm/shell_frame.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime::hotkeys {

class HotkeyManager {
public:
    struct Callbacks {
        std::function<void(Action)> on_action;                          // ShowHide, PauseResume
        std::function<std::vector<AppEntry>()> list_apps;              // for the launcher
        std::function<void(const std::string& app_id)> launch_app;
    };
    ~HotkeyManager() { stop(); }

    void start(Callbacks cb) {
        cb_ = std::move(cb);
        thread_ = std::thread([this] { run(); });
        for (int i = 0; i < 200 && !window_.load(); ++i) Sleep(10);
    }
    void stop() {
        if (!thread_.joinable()) return;
        if (auto w = window_.load()) PostMessageW(w, WM_APP + 2, 0, 0);
        thread_.join();
    }
    // Applies a binding ("" = off). The result is in status(a): "ok", "off" or why it failed.
    void set(Action a, const std::string& text) {
        { std::lock_guard<std::mutex> lk(mu_); wanted_[a] = text; }
        if (auto w = window_.load()) SendMessageTimeoutW(w, WM_APP + 1, static_cast<WPARAM>(a), 0, SMTO_ABORTIFHUNG, 2000, nullptr);
    }
    std::string status(Action a) const { std::lock_guard<std::mutex> lk(mu_); auto it = status_.find(a); return it == status_.end() ? "off" : it->second; }

private:
    static int id_of(Action a) { return 100 + static_cast<int>(a); }

    void apply(HWND w, Action a) {
        UnregisterHotKey(w, id_of(a));
        std::string text; { std::lock_guard<std::mutex> lk(mu_); text = wanted_[a]; }
        std::string st;
        if (text.empty()) st = "off";
        else {
            const auto c = parse_chord(text);
            if (!c.valid) st = "not a hotkey (use for example Ctrl+Alt+H)";
            else if (RegisterHotKey(w, id_of(a), c.mods | MOD_NOREPEAT, c.vk)) st = "ok";
            else st = "another program already uses " + format_chord(c);
        }
        std::lock_guard<std::mutex> lk(mu_); status_[a] = st;
    }

    void run() {
        WNDCLASSW wc{}; wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"WSM.Hotkeys";
        RegisterClassW(&wc);
        HWND w = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
        WNDCLASSW pc{}; pc.lpfnWndProc = palette_proc; pc.hInstance = wc.hInstance; pc.lpszClassName = L"WSM.Launcher";
        pc.hCursor = LoadCursorW(nullptr, IDC_ARROW); pc.hbrBackground = nullptr;
        RegisterClassW(&pc);
        window_.store(w);
        MSG m{};
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (palette_ && (m.message == WM_KEYDOWN) && IsChild(palette_, m.hwnd) && palette_key(static_cast<UINT>(m.wParam))) continue;
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        for (Action a : {Action::ShowHide, Action::Launcher, Action::PauseResume}) UnregisterHotKey(w, id_of(a));
        if (palette_) DestroyWindow(palette_);
        if (w) DestroyWindow(w);
        window_.store(nullptr);
    }

    static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<HotkeyManager*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<HotkeyManager*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(w, msg, wp, lp);
        if (msg == WM_APP + 1) { self->apply(w, static_cast<Action>(wp)); return 0; }
        if (msg == WM_APP + 2) { PostQuitMessage(0); return 0; }
        if (msg == WM_HOTKEY) {
            const Action a = static_cast<Action>(static_cast<int>(wp) - 100);
            if (a == Action::Launcher) self->toggle_palette();
            else if (self->cb_.on_action) self->cb_.on_action(a);
            return 0;
        }
        return DefWindowProcW(w, msg, wp, lp);
    }

    // ---- palette
    static bool dark_mode() {
        DWORD v = 1, n = sizeof(v);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n);
        return v == 0;
    }
    static std::wstring widen(const std::string& s) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? static_cast<size_t>(n - 1) : 0, L' ');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        return w;
    }
    void toggle_palette() {
        if (palette_) { DestroyWindow(palette_); return; }
        apps_ = cb_.list_apps ? cb_.list_apps() : std::vector<AppEntry>{};
        POINT pt{}; GetCursorPos(&pt);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi); GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
        const UINT dpi = GetDpiForSystem();
        const int W = MulDiv(560, dpi, 96), H = MulDiv(52 + 8 * 34 + 12, dpi, 96);
        const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - W) / 2;
        const int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top) / 5;
        palette_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"WSM.Launcher", L"WSM launcher", WS_POPUP, x, y, W, H, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!palette_) return;
        // Dark/light and rounded corners. No backdrop: the client is fully painted by GDI controls (extending glass under GDI text
        // gives alpha-0 text, tried and rejected), so Acrylic would be invisible here.
        wsm::runtime::frame::apply_frame(palette_, wsm::runtime::frame::Kind::Opaque);
        ShowWindow(palette_, SW_SHOW);
        SetForegroundWindow(palette_);
        SetFocus(edit_);
    }
    void refresh_list() {
        wchar_t buf[256]{}; GetWindowTextW(edit_, buf, 255);
        int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
        std::string q(n > 0 ? static_cast<size_t>(n - 1) : 0, ' ');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, buf, -1, q.data(), n, nullptr, nullptr);
        shown_ = rank_apps(q, apps_, 8);
        SendMessageW(list_, LB_RESETCONTENT, 0, 0);
        for (auto& a : shown_) SendMessageW(list_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(widen(a.name).c_str()));
        if (!shown_.empty()) SendMessageW(list_, LB_SETCURSEL, 0, 0);
    }
    void run_selected() {
        const int i = static_cast<int>(SendMessageW(list_, LB_GETCURSEL, 0, 0));
        if (i >= 0 && i < static_cast<int>(shown_.size()) && cb_.launch_app) { const std::string id = shown_[static_cast<size_t>(i)].id; cb_.launch_app(id); }
        DestroyWindow(palette_);
    }
    bool palette_key(UINT vk) {
        if (vk == VK_ESCAPE) { DestroyWindow(palette_); return true; }
        if (vk == VK_RETURN) { run_selected(); return true; }
        if (vk == VK_DOWN || vk == VK_UP) {
            const int n = static_cast<int>(SendMessageW(list_, LB_GETCOUNT, 0, 0));
            int i = static_cast<int>(SendMessageW(list_, LB_GETCURSEL, 0, 0)) + (vk == VK_DOWN ? 1 : -1);
            if (n > 0) SendMessageW(list_, LB_SETCURSEL, static_cast<WPARAM>((i + n) % n), 0);
            return true;
        }
        return false;
    }
    static LRESULT CALLBACK palette_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<HotkeyManager*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<HotkeyManager*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(w, msg, wp, lp);
        switch (msg) {
        case WM_CREATE: {
            const UINT dpi = GetDpiForSystem();
            auto S = [&](int v) { return MulDiv(v, dpi, 96); };
            self->dark_ = dark_mode();
            self->bg_ = CreateSolidBrush(self->dark_ ? RGB(32, 32, 32) : RGB(249, 249, 249));
            self->font_ = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI Variable Text");
            self->edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, S(16), S(14), S(528), S(26), w, reinterpret_cast<HMENU>(1), nullptr, nullptr);
            self->list_ = CreateWindowExW(0, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, S(8), S(52), S(544), S(8 * 34), w, reinterpret_cast<HMENU>(2), nullptr, nullptr);
            SendMessageW(self->edit_, WM_SETFONT, reinterpret_cast<WPARAM>(self->font_), TRUE);
            SendMessageW(self->list_, WM_SETFONT, reinterpret_cast<WPARAM>(self->font_), TRUE);
            SendMessageW(self->list_, LB_SETITEMHEIGHT, 0, S(34));
            SendMessageW(self->edit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Open a Mac app..."));
            self->refresh_list();
            return 0;
        }
        case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
            SetTextColor(reinterpret_cast<HDC>(wp), self->dark_ ? RGB(240, 240, 240) : RGB(20, 20, 20));
            SetBkColor(reinterpret_cast<HDC>(wp), self->dark_ ? RGB(32, 32, 32) : RGB(249, 249, 249));
            return reinterpret_cast<LRESULT>(self->bg_);
        case WM_ERASEBKGND: { RECT r; GetClientRect(w, &r); FillRect(reinterpret_cast<HDC>(wp), &r, self->bg_); return 1; }
        case WM_COMMAND:
            if (LOWORD(wp) == 1 && HIWORD(wp) == EN_CHANGE) self->refresh_list();
            if (LOWORD(wp) == 2 && HIWORD(wp) == LBN_DBLCLK) self->run_selected();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) DestroyWindow(w);
            return 0;
        case WM_DESTROY:
            if (self->bg_) { DeleteObject(self->bg_); self->bg_ = nullptr; }
            if (self->font_) { DeleteObject(self->font_); self->font_ = nullptr; }
            self->palette_ = self->edit_ = self->list_ = nullptr;
            return 0;
        }
        return DefWindowProcW(w, msg, wp, lp);
    }

    Callbacks cb_;
    std::thread thread_;
    std::atomic<HWND> window_{nullptr};
    mutable std::mutex mu_;
    std::map<Action, std::string> wanted_, status_;
    // palette (hotkey thread only)
    HWND palette_ = nullptr, edit_ = nullptr, list_ = nullptr;
    HBRUSH bg_ = nullptr; HFONT font_ = nullptr; bool dark_ = false, glass_ = false;
    std::vector<AppEntry> apps_, shown_;
};

} // namespace wsm::runtime::hotkeys
