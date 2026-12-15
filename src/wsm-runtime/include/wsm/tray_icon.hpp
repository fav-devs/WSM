#pragma once
#include "wsm/mac_apps_model.hpp"
#include "wsm/tray_menu.hpp"

#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {
class TrayIcon {
public:
    ~TrayIcon() { stop(); }
    void start(std::function<void(TrayAction)> action) {
        action_ = std::move(action);
        thread_ = std::thread([this] {
            WNDCLASSW wc{}; wc.lpfnWndProc = window_proc; wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"WSM.Runtime.Tray"; RegisterClassW(&wc);
            HWND window = CreateWindowW(wc.lpszClassName, L"WSM", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
            window_.store(window);
            if (!window) return;
            add_icon(window);
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
            window_.store(nullptr);
        });
    }
    // The daemon loop keeps this current so the menu can be built without any blocking call.
    void set_state(const TrayState& st) { std::lock_guard<std::mutex> lk(state_mu_); state_ = st; }
    // "Running on the Mac" (docs/mac-apps-mirroring.md): the section shown under "Open WSM", and what
    // a click on one of its items does. Set the callback before start(); it runs on the tray thread,
    // so it must not block (wsmd only queues the command).
    void set_mac_apps(macapps::TraySection section) { std::lock_guard<std::mutex> lk(state_mu_); mac_ = std::move(section); }
    void set_mac_app_action(std::function<void(const std::string& bundle, macapps::Verb verb)> f) { mac_action_ = std::move(f); }
    void stop() {
        // Startup and shutdown can race when HTTP binding fails immediately.
        if (!thread_.joinable()) return;
        stopping_ = true;
        if (auto window = window_.load()) PostMessageW(window, WM_CLOSE, 0, 0);
        thread_.join();
    }
private:
    void add_icon(HWND window) {
        NOTIFYICONDATAW data{}; data.cbSize = sizeof(data); data.hWnd = window; data.uID = 1;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP; data.uCallbackMessage = WM_APP + 1;
        data.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        if (!data.hIcon) data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(data.szTip, L"WSM — Mac apps on Windows");
        Shell_NotifyIconW(NIM_ADD, &data);
        if (stopping_) PostMessageW(window, WM_CLOSE, 0, 0);
    }
public:
    // Also used by the "WSM Mac" taskbar button (mac_apps_taskbar.cpp), which pops up the same menu.
    static std::wstring wide(const std::string& s) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L' ');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        // '&' would underline the next letter in a menu.
        std::wstring out;
        for (wchar_t c : w) { if (c == L'&') out += L'&'; out += c; }
        return out;
    }
    // Click an app: bring it to the front on the Mac (its windows show on Windows). Hide and Quit sit
    // one level down, under "Hide or quit", so a stray click never quits anything. Background apps
    // (no Dock icon) are in their own submenu, each with its actions.
    static void append_mac_apps(HMENU menu, const macapps::TraySection& mac) {
        auto actions = [](const macapps::TrayAppItem& app) {
            HMENU sub = CreatePopupMenu();
            for (const auto& [id, label] : app.context) AppendMenuW(sub, MF_STRING, static_cast<UINT_PTR>(id), wide(label).c_str());
            return sub;
        };
        HMENU manage = CreatePopupMenu();
        int managed = 0;
        for (const auto& it : mac.items) {
            if (it.separator) { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); continue; }
            if (it.header) { AppendMenuW(menu, MF_STRING | MF_GRAYED, 0xFFFF, wide(it.label).c_str()); continue; }
            if (!it.submenu.empty()) {   // "Background (N)"
                HMENU bg = CreatePopupMenu();
                for (const auto& app : it.submenu)
                    AppendMenuW(bg, MF_POPUP, reinterpret_cast<UINT_PTR>(actions(app)), wide(app.label).c_str());
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(bg), wide(it.label).c_str());
                continue;
            }
            AppendMenuW(menu, MF_STRING, static_cast<UINT_PTR>(it.id), wide(it.label).c_str());
            if (it.context.size() > 1) {   // more than "Show"
                AppendMenuW(manage, MF_POPUP, reinterpret_cast<UINT_PTR>(actions(it)), wide(it.label).c_str());
                ++managed;
            }
        }
        if (managed) AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(manage), L"Hide or quit a Mac app");
        else DestroyMenu(manage);
    }
private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto self = reinterpret_cast<TrayIcon*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<TrayIcon*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(window, message, wparam, lparam);
        static const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        if (message == taskbar_created) { self->add_icon(window); return 0; }
        if (message == WM_APP + 1) {
            if (lparam == WM_LBUTTONDBLCLK) self->action_(TrayAction::Open);
            if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
                TrayState st;
                macapps::TraySection mac;
                { std::lock_guard<std::mutex> lk(self->state_mu_); st = self->state_; mac = self->mac_; }
                HMENU menu = CreatePopupMenu();
                int previous_id = -1;
                for (const auto& it : build_tray_menu(st)) {
                    if (it.separator) {
                        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                        // The Mac apps go right under "Open WSM".
                        if (previous_id == static_cast<int>(TrayAction::Open) && !mac.items.empty() && self->mac_action_) {
                            append_mac_apps(menu, mac);
                            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                        }
                        previous_id = 0;
                        continue;
                    }
                    UINT flags = MF_STRING | (it.enabled ? MF_ENABLED : MF_GRAYED) | (it.checked ? MF_CHECKED : 0);
                    AppendMenuW(menu, flags, it.id ? it.id : 0xFFFF, wide(it.label).c_str());
                    previous_id = it.id;
                }
                POINT point{}; GetCursorPos(&point); SetForegroundWindow(window);
                const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, window, nullptr);
                DestroyMenu(menu); PostMessageW(window, WM_NULL, 0, 0);   // destroys the submenus too
                if (command >= macapps::kTrayBase && command != 0xFFFF) {
                    // Decoded against the section this menu was built from, not a newer one.
                    if (auto c = macapps::decode_tray_id(mac, command); c && self->mac_action_) self->mac_action_(c->bundle, c->verb);
                } else if (command > 0 && command != 0xFFFF) {
                    self->action_(static_cast<TrayAction>(command));
                }
            }
            return 0;
        }
        if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
        if (message == WM_DESTROY) {
            NOTIFYICONDATAW data{}; data.cbSize = sizeof(data); data.hWnd = window; data.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &data); PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }
    std::atomic<HWND> window_{nullptr};
    std::atomic<bool> stopping_{false};
    std::function<void(TrayAction)> action_;
    std::function<void(const std::string&, macapps::Verb)> mac_action_;
    macapps::TraySection mac_;
    std::mutex state_mu_;
    TrayState state_;
    std::thread thread_;
};
}
