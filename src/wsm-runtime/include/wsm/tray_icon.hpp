#pragma once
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
                TrayState st; { std::lock_guard<std::mutex> lk(self->state_mu_); st = self->state_; }
                HMENU menu = CreatePopupMenu();
                for (const auto& it : build_tray_menu(st)) {
                    if (it.separator) { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); continue; }
                    UINT flags = MF_STRING | (it.enabled ? MF_ENABLED : MF_GRAYED) | (it.checked ? MF_CHECKED : 0);
                    const int n = MultiByteToWideChar(CP_UTF8, 0, it.label.c_str(), -1, nullptr, 0);
                    std::wstring w(n > 0 ? n - 1 : 0, L' ');
                    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, it.label.c_str(), -1, w.data(), n);
                    AppendMenuW(menu, flags, it.id ? it.id : 0xFFFF, w.c_str());
                }
                POINT point{}; GetCursorPos(&point); SetForegroundWindow(window);
                const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, window, nullptr);
                DestroyMenu(menu); PostMessageW(window, WM_NULL, 0, 0);
                if (command > 0 && command != 0xFFFF) self->action_(static_cast<TrayAction>(command));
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
    std::mutex state_mu_;
    TrayState state_;
    std::thread thread_;
};
}
