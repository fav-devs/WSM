#pragma once
#include "wsm/protocol.hpp"
#include "wsm/traffic_lights.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace wsm::compositor {

struct WindowSummary {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool visible = false;
    bool focused = false;
    uint64_t frames_presented = 0;
};

// A Windows drag-and-drop started from a Mac window (docs/drag-out.md). paths: what the drop holds (CF_HDROP;
// the files may still be on their way). wait_ready: called once when the button is released, before the drop
// target sees the drop; it may block until the files exist, and false cancels the drop. done: after
// DoDragDrop, with whether something took the files.
struct OutgoingDrag {
    std::vector<std::wstring> paths;
    std::function<bool()> wait_ready;
    std::function<void(bool dropped)> done;
};

struct InputCallbacks {
    std::function<void(const proto::InputKeyEvent&)> on_key;
    std::function<void(const proto::InputMouseMoveEvent&)> on_mouse_move;
    std::function<void(const proto::InputMouseButtonEvent&)> on_mouse_button;
    std::function<void(const proto::InputScrollEvent&)> on_scroll;
    std::function<void(const proto::WindowActionEvent&)> on_window_action;
    // For popup (guest-drawn) windows: a Win32 hit-test code for client point (x, y), e.g.
    // HTCAPTION for empty title bar (native drag) or HTMINBUTTON for the guest's minimize
    // button; 0 sends the point to the guest as normal input.
    std::function<int(uint64_t window_id, int x, int y)> hit_caption;
    // A click on a host-drawn traffic light (set_window_lights): action 0 = red (close), 1 = yellow (the host window is being
    // minimised too), 3 = the window came back from minimised (restore). Green is Windows' own maximize and has no call.
    std::function<void(uint64_t window_id, int action)> on_traffic_light;
    // Files dropped from File Explorer onto an app window (full Windows paths, UTF-16).
    std::function<void(uint64_t window_id, const std::vector<std::wstring>& paths)> on_files_dropped;
    // The same drop with where the pointer let go: window-local runtime points (the same space as mouse events).
    // When set it is called instead of on_files_dropped (IDropTarget on every app window).
    std::function<void(uint64_t window_id, int x, int y, const std::vector<std::wstring>& paths)> on_files_dropped_at;
    // Text that is not a physical key press: SendInput with KEYEVENTF_UNICODE (VK_PACKET), IME
    // results, emoji, non-US layouts. UTF-8, whole code points (surrogate pairs already joined).
    std::function<void(uint64_t window_id, const std::string& utf8)> on_text;
    // The user drags an edge of an app window (Windows' size loop). phase 0 = start, 1 = moved,
    // 2 = released; edge = WMSZ_* (left, right, bottom and the bottom corners); x/y/w/h = the
    // window's new rectangle in runtime points (Windows pixels / UI scale). The runtime resizes
    // its window to match; the Windows window follows its geometry once the drag ends.
    std::function<void(uint64_t window_id, int phase, int edge, int x, int y, int w, int h)> on_resize;
    // Keyboard focus left the app windows for a Windows window (Start menu, Alt+Tab, Win+Shift+S
    // ...). Keys and buttons still held go up there, so the runtime never sees them released.
    std::function<void(uint64_t window_id)> on_focus_lost;
    // The pointer left every app window while the left button is held (a drag that started in this Mac window).
    // Returning a drag starts a Windows drag-and-drop with it; nullopt keeps sending the moves to the runtime.
    // Called on the window thread on each such move until a drag starts; must not block.
    std::function<std::optional<OutgoingDrag>(uint64_t window_id)> drag_out;
};

// Translates a Windows VK code to a macOS Carbon/CGKeyCode virtual keycode
uint32_t vk_to_mac_keycode(uint32_t vk_code) noexcept;

class RootlessCompositor {
public:
    RootlessCompositor();
    ~RootlessCompositor();

    RootlessCompositor(const RootlessCompositor&) = delete;
    RootlessCompositor& operator=(const RootlessCompositor&) = delete;

    // Initializes D3D11 + DXGI + DirectComposition on the host GPU and starts the HWND message pump thread
    bool start(InputCallbacks callbacks, std::string& err);
    void stop();

    bool is_running() const noexcept;
    std::string gpu_adapter_name() const;

    // Guest -> Host window lifecycle & frame submission
    bool create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title);
    bool destroy_window(uint64_t window_id);
    // Supports full-frame or partial dirty-rect upload + DXGI Present1 damage tracking
    bool present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                            uint32_t stride, const uint8_t* bgra_pixels,
                            uint32_t dirty_x = 0, uint32_t dirty_y = 0,
                            uint32_t dirty_w = 0, uint32_t dirty_h = 0);

    // Benchmarks real DirectComposition hardware frame submission latency (microseconds)
    struct PerfMetrics {
        uint64_t frames = 0;
        double avg_us = 0.0;
        double p50_us = 0.0;
        double p99_us = 0.0;
        double fps = 0.0;
    };
    PerfMetrics benchmark_present(uint32_t width, uint32_t height, uint32_t frame_count, bool dirty_rect_only);

    std::vector<WindowSummary> list_windows() const;

    // Groups the window on the taskbar with its app's shortcut (AppUserModelID) and sets its icon.
    // With `relaunch_command` and `display_name`, the window also carries the relaunch properties:
    // the taskbar then takes the button's icon from `icon_path` (Windows 11 showed a blank page
    // for an AppUserModelID no shortcut registers, a built-in app's), and pins it as that command.
    bool set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                             const std::string& icon_path, const std::string& relaunch_command = {},
                             const std::string& display_name = {});

    // A small badge over the window's taskbar button (the Mac app's Dock badge, docs/mac-apps-mirroring.md):
    // `text` up to 3 characters (macapps::badge_overlay_text), "" removes it; `description` is read by screen
    // readers. Any thread; kept and put back when Explorer recreates the button.
    void set_window_badge(uint64_t window_id, const std::string& text, const std::string& description);
    // A progress bar on the window's taskbar button (Mac downloads, docs/taskbar-progress.md): state 0 none,
    // 1 indeterminate, 2 normal with permille 0..1000. Any thread; kept and put back when Explorer
    // recreates the button.
    void set_window_progress(uint64_t window_id, int state, int permille);
    // The Mac window's traffic lights (AX rects, window-local runtime points): drawn over the frame, hit-tested (HTCLOSE /
    // HTMINBUTTON / HTMAXBUTTON), hover handled locally. Any thread. lights.valid = false removes them.
    void set_window_lights(uint64_t window_id, const lights::Lights& lights);

    // Size of macOS windows on Windows: runtime points x scale = Windows pixels (1.0 to 3.0).
    // Without it a 150 % / 200 % Windows display showed Mac apps at their 100 % size, with text
    // far smaller than every Windows app. Windows follow on their next geometry update.
    void set_ui_scale(float scale);
    float ui_scale() const;
    // Frame pixels per runtime point (2 on a HiDPI runtime screen). Frames are drawn at their
    // own size, never stretched to the window: a window partly outside the runtime's screen
    // only has that part's pixels, and stretching them over the whole window squashed it.
    void set_frame_density(float pixels_per_point);
    // The Mac's usable screen in runtime points (its screen minus the menu bar), 0 = unknown: an edge drag
    // stops there instead of asking for a size the Mac clamps (the window used to jump back).
    void set_guest_screen(int width_points, int height_points);
    // What an edge drag shows before the Mac's frame of the new size arrives: 0 the frame at its true size,
    // 1 the last frame scaled to the window (default; WSM_RESIZE_PREVIEW=stretch), 2 the frame on its own
    // background colour (fill). WSM_RESIZE_PREVIEW=none|stretch|fill sets it at start.
    void set_resize_preview(int mode);
    // The window's rectangle on the Windows desktop (pixels) as it is now, wherever the user
    // dragged it; false if there is no such window.
    bool window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const;
    // Puts an app window into Windows fullscreen or takes it out (as its green button does).
    void set_fullscreen(uint64_t window_id, bool on);
    // Desktop mode: hides every app window (the Mac apps keep running) and keeps new/updated ones hidden
    // until it is switched off; then the windows that should be visible are shown again where they were.
    void set_parked(bool parked);
    // Global hotkey "show or hide all Mac windows": minimizes every visible app window, or restores the
    // ones it minimized. Returns true when it just hid them. (Not desktop mode's park.)
    bool toggle_all_minimized();
    // Taskbar / Alt+Tab thumbnails drawn by us from the last frame (DwmSetIconicThumbnail and
    // DwmSetIconicLivePreviewBitmap). Off by default: on current Windows 11 DWM already shows live thumbnails of these
    // windows (docs/shell-integration.md), and forcing iconic ones makes them static. For Windows builds where they are blank.
    void set_iconic_thumbnails(bool on);
    // Fractional DPI: draw each frame at the picture's native on-screen pixels with a GPU bicubic pass (Catmull-Rom,
    // 9 taps) instead of DirectComposition's bilinear scaling. Only for windows shown at a scale other than 1:1.
    void set_native_resample(bool on);
    bool native_resample() const;
    // True while the window is drawn through the native pass; sizes are the swap chain (device pixels) and the frame.
    bool window_native_info(uint64_t window_id, int& native_w, int& native_h, int& frame_w, int& frame_h) const;
    // Stacks these app windows (bottom first) above WSM's other windows, as macOS stacks them,
    // without moving them above windows of other Windows apps. With `activate`, and a WSM window
    // in the foreground, the last one takes the focus. Nothing changes when WSM's top window is
    // already of the last one's app.
    void restack(std::vector<uint64_t> bottom_to_top, bool activate);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::compositor
