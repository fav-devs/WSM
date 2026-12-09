#pragma once
// A system-wide hotkey (default Ctrl+Alt+M) that toggles Mac Desktop mode. Runs its own message-only
// window thread; the callback is invoked on that thread, so it must not block (wsmd starts a worker).
#include "wsm/desktop_input.hpp"

#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {

class DesktopHotkey {
public:
    ~DesktopHotkey() { stop(); }
    void start(std::function<void()> on_hotkey) {
        callback_ = std::move(on_hotkey);
        thread_ = std::thread([this] {
            WNDCLASSW wc{};
            wc.lpfnWndProc = proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"WSM.DesktopHotkey";
            RegisterClassW(&wc);
            HWND w = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
            window_.store(w);
            MSG m{};
            while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
            if (w) { UnregisterHotKey(w, 1); DestroyWindow(w); }
            window_.store(nullptr);
        });
        for (int i = 0; i < 100 && !window_.load(); ++i) Sleep(10);
    }
    void stop() {
        if (!thread_.joinable()) return;
        if (auto w = window_.load()) PostMessageW(w, WM_QUIT, 0, 0);
        thread_.join();
    }
    // "Ctrl+Alt+M"; empty text turns the hotkey off. Returns false for text that is not a hotkey.
    bool set(const std::string& text, std::string& err) {
        if (text.empty()) { post(0, 0); return true; }
        const auto hk = desktop::parse_hotkey(text);
        if (!hk.valid) { err = "not a hotkey (use for example Ctrl+Alt+M)"; return false; }
        post(hk.mods, hk.vk);
        return true;
    }
    std::string status() const { std::lock_guard<std::mutex> lk(mu_); return status_; }   // "ok", "off" or why it failed

private:
    void post(uint32_t mods, uint32_t vk) {
        if (auto w = window_.load()) PostMessageW(w, WM_APP + 1, mods, vk);
    }
    void apply(HWND w, uint32_t mods, uint32_t vk) {
        UnregisterHotKey(w, 1);
        std::lock_guard<std::mutex> lk(mu_);
        if (!vk) { status_ = "off"; return; }
        if (RegisterHotKey(w, 1, mods | MOD_NOREPEAT, vk)) status_ = "ok";
        else status_ = "another program already uses this hotkey";
    }
    static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<DesktopHotkey*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<DesktopHotkey*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && msg == WM_APP + 1) { self->apply(w, static_cast<uint32_t>(wp), static_cast<uint32_t>(lp)); return 0; }
        if (self && msg == WM_HOTKEY) { if (self->callback_) self->callback_(); return 0; }
        return DefWindowProcW(w, msg, wp, lp);
    }
    std::function<void()> callback_;
    std::thread thread_;
    std::atomic<HWND> window_{nullptr};
    mutable std::mutex mu_;
    std::string status_ = "off";
};

} // namespace wsm::runtime
