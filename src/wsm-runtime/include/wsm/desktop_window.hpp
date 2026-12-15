#pragma once
// DesktopWindow: the whole macOS screen in one Windows window ("Mac Desktop mode").
//
// One borderless (fullscreen on a chosen monitor) or normal window with its own Direct3D 11 flip-model
// swap chain. The guest framebuffer (BGRX rows from the VNC reader or a screendump) is uploaded straight
// from the caller's memory into one GPU texture (only the dirty rectangle), and drawn with a hardware
// scaled textured triangle into the destination rectangle of the chosen scale mode (letterbox, fill,
// integer, native). Rendering only happens when something changed, so a static desktop costs nothing.
//
// Input arrives on the window thread and is handed to the callbacks already mapped to the guest's
// absolute pointer axes (letterbox aware); keys are raw Windows virtual keys (translation to macOS keys
// is the caller's job, see desktop_input.hpp). A low-level keyboard hook (while the window is focused
// and the keyboard is "captured") keeps the Windows key, Alt+Tab, Alt+Esc and Ctrl+Esc away from Windows;
// Ctrl+Alt+Win releases/recaptures the keyboard.
#include "wsm/desktop_layout.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wsm::runtime {

class DesktopWindow {
public:
    struct Options {
        int monitor = -1;                                  // index in EnumDisplayMonitors order; -1 = the monitor under the cursor
        desktop::ScaleMode scale = desktop::ScaleMode::Fit;
        bool fullscreen = true;                            // borderless on the whole monitor; false = normal window
        bool capture_system_keys = true;                   // Win key, Alt+Tab ... go to the Mac while focused
        bool guest_cursor = false;                         // true: hide the Windows cursor over the picture (the guest draws its own)
        bool show_indicator = true;                        // small notice when keyboard capture changes / at entry
        desktop::Filter filter = desktop::Filter::Auto;    // resampling filter (Auto: nearest at whole-number scales, bicubic otherwise)
        float sharpen = 0.0f;                              // 0..1 unsharp-mask strength applied after resampling
        bool span = false;                                 // one window across several monitors (fullscreen only)
        std::vector<int> span_monitors;                    // which ones (EnumDisplayMonitors order); empty = all
        bool show_toolbar = true;                          // auto-hiding toolbar in fullscreen (top edge / Ctrl+Alt+F10)
        bool exclusive = false;                            // Mac Mode: borderless independent-flip present (tearing allowed), bypasses DWM composition; needs fullscreen
        std::wstring screenshot_dir;                       // where the toolbar's Screenshot button saves PNGs ("" = Pictures\WSM)
        std::wstring title = L"macOS";
    };
    struct Callbacks {
        std::function<void(int ax, int ay)> on_pointer_move;                      // QEMU absolute axes 0..32767
        std::function<void(int button, bool down, int ax, int ay)> on_button;     // 0 L, 1 R, 2 M, 3 X1, 4 X2
        std::function<void(float dy, float dx)> on_wheel;                         // notches; dy > 0 = up, dx > 0 = right
        std::function<void(uint32_t vk, bool down, bool repeat)> on_key;          // left/right resolved (VK_LCONTROL ...)
        std::function<void(const std::string& utf8)> on_text;                     // Unicode / IME text
        std::function<void()> on_focus_gained;
        std::function<void()> on_focus_lost;
        std::function<void()> on_closed;                                          // the user closed the window (Alt+F4, taskbar, toolbar)
        std::function<void()> on_open_settings;                                   // toolbar "Settings"
        std::function<void(const std::string& text)> on_log;                      // diagnostics line
    };
    struct Info {
        bool open = false, fullscreen = false, keys_captured = false, focused = false;
        int monitor = -1, client_w = 0, client_h = 0, source_w = 0, source_h = 0;
        desktop::ScaleMode scale = desktop::ScaleMode::Fit;
        desktop::Filter filter = desktop::Filter::Auto, filter_used = desktop::Filter::Bilinear;   // requested / actually drawn with
        float sharpen = 0.0f;
        int dest_w = 0, dest_h = 0;                        // size of the picture on screen (equal to source = 1:1)
        bool span = false, toolbar_visible = false, hq_filters = false;
        uint64_t frames_rendered = 0, uploads = 0;
        std::string adapter;                               // GPU used ("WARP" = software)
        // Mac-Mode present path. present_mode is the app's own view; the OS verdict ("Hardware:
        // Independent Flip") is what PresentMon shows. frame_stats_ok = GetFrameStatistics succeeds,
        // which only happens on a real flip/independent path (a good in-app signal it took).
        bool exclusive = false;                            // Mac Mode requested
        bool tearing = false;                              // tearing allowed on the swap chain (adapter supports it)
        bool frame_stats_ok = false;                       // DXGI frame statistics available (flip/independent path active)
        std::string present_mode;                          // e.g. "flip-discard, independent-flip candidate (tearing)"
    };

    explicit DesktopWindow(Callbacks callbacks);
    ~DesktopWindow();
    DesktopWindow(const DesktopWindow&) = delete;
    DesktopWindow& operator=(const DesktopWindow&) = delete;

    bool open(const Options& options, std::string& err);   // returns when the window exists (or failed)
    void close();                                          // destroys the window and the device
    bool is_open() const;

    // Copies the rectangle (dx,dy,dw,dh) of a BGRX/BGRA frame (w x h, rows `stride` bytes apart, `base`
    // = top-left of the whole frame) into the GPU texture and schedules a render. A new w/h recreates
    // the texture (whole frame must then be supplied: dx=dy=0, dw=w, dh=h). Any thread.
    bool upload(const uint8_t* base, int w, int h, size_t stride, int dx, int dy, int dw, int dh);

    void set_scale(desktop::ScaleMode mode);
    void set_fullscreen(bool on);
    void set_capture_system_keys(bool on);
    void set_filter(desktop::Filter f);
    void set_sharpen(float amount);
    void set_monitor(int index);                           // move the fullscreen window; -2 = span (the span set, else all)
    // Fullscreen toolbar, same as the pointer at the top edge / Ctrl+Alt+F10 (keyboard-operable).
    void show_toolbar(bool on);
    // Presented image -> PNG file; `clipboard` also puts it on the Windows clipboard. Returns the path ("" on failure).
    std::wstring save_screenshot(bool clipboard);
    Info info() const;

    // Renders now and returns the image as it was presented (client-sized BGRA). For tests/diagnostics.
    bool snapshot(std::vector<uint8_t>& bgra, int& w, int& h);

    static int monitor_count();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::runtime
