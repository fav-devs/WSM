#pragma once
// WindowStreamer — puts each macOS app window on the Windows desktop as its own window.
//
// macOS runs as a hidden runtime. Nothing is compiled or installed inside it for this:
//   - Window list: one long-lived SSH session runs a small JXA script in the runtime that
//     reports on-screen app windows (CGWindowListCopyWindowInfo: bounds need no TCC grant).
//   - Pixels: the runtime's framebuffer is read over QMP (screendump) and each window's
//     rectangle is cropped out and presented in its own DirectComposition window.
//   - Input: Windows mouse/keyboard events on those windows are mapped back to runtime
//     screen coordinates and injected over QMP (input-send-event), so the app receives them
//     as normal HID input. Windows Ctrl is sent as Command, so Ctrl+C/V/S work as expected.
// Limits (honest): frame rate is bounded by screendump (~5-10 fps); windows that overlap
// inside the runtime show whatever is on top there; the macOS menu bar is not mirrored yet.
#include "wsm/compositor.hpp"
#include "wsm/guest_tool.hpp"
#include "wsm/desktop_input.hpp"
#include "wsm/desktop_window.hpp"
#include "wsm/multi_display.hpp"
#include "wsm/protocol.hpp"
#include "wsm/window_offsets.hpp"
#include "wsm/window_resize.hpp"

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::core { class QmpSession; }

namespace wsm::runtime {

class WinshotClient;
class CanvasController;

class WindowStreamer {
public:
    WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root);
    ~WindowStreamer();

    void start();
    void stop();

    // Returns true when the event belonged to a streamed window (and was forwarded).
    bool on_mouse_move(const proto::InputMouseMoveEvent& ev);
    bool on_mouse_button(const proto::InputMouseButtonEvent& ev);
    bool on_scroll(const proto::InputScrollEvent& ev);
    bool on_key(const proto::InputKeyEvent& ev);
    // Text that is not a physical key (VK_PACKET/IME/emoji, UTF-8): US-typeable runs go out as key
    // events; anything else through the guest helper (TYPE, needs its Accessibility grant).
    bool on_text(uint64_t window_id, const std::string& utf8);

    // ---- Mac Desktop mode: the whole macOS screen in one Windows window (docs/desktop-mode.md)
    struct DesktopOptions {
        int monitor = -1;                 // -1 = the monitor under the cursor
        std::string scale = "fit";        // fit | fill | integer | native
        bool borderless = true;           // fullscreen on the monitor; false = normal window
        std::string modifiers = "windows";   // windows: Ctrl->Cmd, Win->Ctrl | mac: Ctrl->Ctrl, Win->Cmd
        bool capture_keys = true;         // Win key, Alt+Tab ... go to the Mac while the window has focus
        bool guest_cursor = false;        // hide the Windows cursor over the picture
        bool match_resolution = false;    // ask the guest to switch to the window's resolution (needs the helper)
        std::string filter = "auto";      // auto | nearest | bilinear | bicubic | lanczos
        double sharpen = 0.0;             // 0..1
        std::string span;                 // "" | "all" | "0,2": one window across several monitors
        bool toolbar = true;              // fullscreen toolbar
        bool exclusive = false;           // Mac Mode: borderless independent-flip present (tearing), bypasses DWM composition
        bool extra_displays = true;       // use the extra Mac displays of runtime/config/second-display.json (docs/multi-display.md); ignored with a span
        bool full_session = false;        // the full macOS session (docs/full-session.md): no rootless guest prep, no wsm session needed
    };
    bool desktop_open(const DesktopOptions& options, std::string& err);
    void desktop_close();
    bool desktop_active() const noexcept { return desktop_active_.load(); }
    // Full session (docs/full-session.md): the console belongs to another macOS account, so everything that only
    // makes sense for the rootless account stops (window reporter, per-window capture, trim, app scans, idle rules,
    // the "stuck at the login window" restart). Turning it off brings all of it back.
    void set_full_session(bool on);
    bool full_session() const noexcept { return full_session_.load(); }
    std::string desktop_state_json() const;
    std::string multi_state_json() const;     // the extra displays of Desktop mode: "null" while there are none
    void debug_key(const std::string& qcode);   // diagnostics: a key press through the real input path
    bool on_window_action(const proto::WindowActionEvent& ev);
    // Why an opened app shows no window (#155): "<reason> <detail>" from wsm-app-check.sh, or empty.
    std::string check_app(const std::string& bundle_path);
    // Empty title-bar area (uniform pixels near the top) drags natively on Windows.
    int hit_caption(uint64_t window_id, int x, int y);
    // A click on a host-drawn traffic light (compositor): 0 close, 1 minimise (the Mac window too), 3 restore. Queued for the
    // traffic-light thread (docs/window-mode-path.md Q3).
    void on_traffic_light(uint64_t window_id, int action);

    // Opens an app inside the runtime by bundle identifier (falls back to a path/name).
    bool launch_app(const std::string& bundle_id_or_path, std::string& err, const std::string& bundle_path = {});
    // Runs a shell command inside the runtime as the runtime user. Returns exit code.
    int guest_exec(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 60000,
                   const std::function<void(const std::string&)>& on_line = {}) const;
    // Runs a guest script tool (wsm/guest_tool.hpp): `~/bin/wsmg <sub> ARGS` when the guest payload is
    // installed (checked once per connection), else the copied src\wsm-guest\agent script, as before; a
    // wsmg run that finds no wsmg falls back to the script. args are shell-quoted by the caller; wrap, if
    // set, turns the final command into the one sent (a base64 pipe, a cleanup tail). Returns the exit
    // code, or kToolCopyFailed when the fallback script could not be copied.
    static constexpr int kToolCopyFailed = -2;
    int run_guest_tool(const guesttool::Tool& tool, const std::string& args, std::string* out = nullptr,
                       uint32_t timeout_ms = 60000, const std::function<void(const std::string&)>& on_line = {},
                       const std::string& prefix = {}, const std::function<std::string(const std::string&)>& wrap = {});
    // Runs a short command over the persistent shell session (fast path). Returns exit code.
    int quick(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 15000,
              bool counts_as_activity = true);
    // Copies a file into / out of the runtime user's home (remote paths relative to $HOME).
    bool copy_to_guest(const std::string& local, const std::string& remote_rel) const;
    bool copy_from_guest(const std::string& remote, const std::string& local) const;
    // Shared clipboard (text). on_guest_clipboard is called when a Mac app copies text;
    // set_guest_clipboard puts Windows' clipboard text on the Mac pasteboard.
    void set_on_guest_clipboard(std::function<void(const std::string&)> f) { on_guest_clipboard_ = std::move(f); }
    void set_guest_clipboard(const std::string& text);
    // Images and rich text (docs/clipboard.md, ClipTransfer) set the text of a copy along with the other
    // formats: recorded here so the same text coming back on the C line, or going out again, is not resent.
    void note_clipboard_text(const std::string& text, bool to_mac);
    // When the clipboard last crossed, in ms since the Unix epoch (0 = not since WSM started). Windows -> Mac, Mac -> Windows.
    int64_t clipboard_to_mac_ms() const { return clip_to_mac_ms_.load(); }
    int64_t clipboard_from_mac_ms() const { return clip_from_mac_ms_.load(); }
    // Guest -> host events on the same line channel as the clipboard: `N <b64 json>` (a Mac notification)
    // and `U <b64 url>` (open this link on Windows). `kind` is 'N' or 'U', `payload` the text after the prefix.
    void set_on_guest_event(std::function<void(char kind, const std::string& payload)> f) { on_guest_event_ = std::move(f); }
    // Called once per connection, on its own thread, after the connect-time trim: macOS is up and its guest payload
    // (~/bin/wsmg) has been looked for. For work that waits on the guest and must not hold up the windows (macos_sip.hpp).
    // Set before start().
    void set_on_guest_ready(std::function<void()> f) { on_guest_ready_ = std::move(f); }
    // Host -> guest command (`OPENURL <b64>`, `NOTIFY_ACK <id>`): appended as a line to
    // ~/Library/Caches/WSM/host-commands in the guest (docs/notifications.md). False if the Mac isn't up.
    // max_len: 4096 for commands; up to 61440 for "W <b64>" (docs/companion.md; the guest reads 64 KiB lines).
    bool send_guest_command(const std::string& line, size_t max_len = 4096);
    // The Windows drives in macOS at ~/Windows (WebDavServer's URL); mounted each time the runtime
    // comes up, unmounted when switched off. Safe to call any time.
    void set_share(const std::string& url, bool on);
    void mount_share();
    // Reconnects the window watcher now (after the runtime resumes).
    void kick();

    bool watching() const noexcept { return watching_.load(); }
    bool desktop_ready() const noexcept { return watching_ && setup_detection_known_ && !setup_active_; }
    bool launching() const { std::lock_guard<std::mutex> lock(mu_); return !pending_launches_.empty(); }
    bool setup_active() const noexcept { return setup_active_.load(); }
    bool setup_needs_attention() const noexcept { return setup_needs_attention_.load(); }
    // Monotonic ms (steady_clock) of the last command, copy or input sent to the runtime.
    int64_t last_activity_ms() const noexcept { return last_activity_ms_.load(); }
    // While WSM itself has the Mac frozen the window reporter is silent: keep the windows (input on one wakes the Mac).
    void set_frozen(bool f) noexcept { frozen_.store(f); }
    // Milliseconds since the user last typed or clicked into a Mac window; -1 when there was no input yet in this session
    // (hand to the host governor, which treats "never" as quiet).
    int64_t input_quiet_ms() const noexcept {
        const int64_t t = last_user_ms_.load();
        const int64_t now = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        return t == 0 ? INT64_MAX / 2 : now - t;
    }
    size_t window_count() const;
    // (bundle id, window id) of each Mac app window shown on Windows (the running-apps model's counts).
    std::vector<std::pair<std::string, uint32_t>> window_bundles() const;
    // The Mac app's Dock badge on this window's taskbar button (macapps::BadgeTracker decides; "" clears).
    void set_window_badge(uint64_t wid, const std::string& text, const std::string& description) {
        compositor_.set_window_badge(kIdBase | wid, text, description);
    }
    // A Mac download's progress on this window's taskbar button (macprogress::Tracker decides).
    void set_window_progress(uint64_t wid, int state, int permille) {
        compositor_.set_window_progress(kIdBase | wid, state, permille);
    }
    std::string debug_json() const;   // runtime windows as the streamer sees them (diagnostics)
    // Canvas display state (GET /api/settings/canvas-display adds it): {"state":...} or null when it does not exist.
    std::string canvas_state_json() const;
    bool debug_dump_frame(uint32_t wid, const std::string& path);  // last presented frame, .bmp
    uint64_t frames_presented() const noexcept { return frames_.load(); }
    // Per-window pipeline statistics (docs/window-mode-resize.md): fps, guest capture/encode, transfer,
    // queue, prepare, present and resize round trip, one report a second. WSM_WINDOW_STATS=1 logs them to
    // logs\window-stats.log all the time; this call turns collection on for the next `keep_s` seconds and
    // returns the newest report as JSON ({"enabled":..,"windows":[..]}).
    std::string window_stats_json(int keep_s = 30);

    static constexpr uint64_t kIdBase = 1ull << 40;
    // QEMU's VNC server for the runtime's screen (localhost only): -vnc 127.0.0.1:15
    static constexpr uint16_t kVncPort = 5915;
    bool vnc_live() const noexcept { return vnc_live_.load(); }

private:
    // Window levels below the Dock's (20) are app windows: normal (0), floating panels (3),
    // modal panels (8, e.g. Xcode's component chooser, password sheets), utility (19). They get
    // native Windows behaviour. Menus (101), the status bar (25) and other system layers are
    // transient. Treating every non-zero level as a menu made panels undraggable on Windows
    // (dragged inside macOS instead, with the windows behind them flickering).
    static bool app_layer(int layer) { return layer >= 0 && layer < 20; }
    // Corner radii in points, for macOS's continuous curve (window_pixels.hpp): app window, menu, anything else.
    static double corner_radius(int layer, bool menubar_child) { return app_layer(layer) ? 28.0 : menubar_child || layer == 101 ? 16.0 : 10.0; }
    struct GuestWin {
        uint32_t wid = 0;
        uint32_t pid = 0;
        int layer = 0;
        int x = 0, y = 0, w = 0, h = 0;     // runtime screen points
        std::string owner, bundle;
        uint64_t last_hash = 0;
        int64_t changed_ms = 0;   // last geometry change in the runtime
        int z = 0;                // stacking order in the runtime (higher = in front)
        bool created = false;
        int missing = 0;
        bool menubar_child = false;   // a menu opened from WSM's menu bar: placed under it
        bool toolbar_popup = false;   // a list or popover hanging from a window's toolbar (shown as a menu)
        uint32_t owner_wid = 0;       // the window it belongs to (sheet, dialog, panel: window_owner.hpp), 0 = none
        int64_t born_ms = 0;          // when it first appeared (a missing owner is looked for again for a moment)
        // A menu's own panel inside its window (points from each edge). macOS 27 draws menus in
        // a window far bigger than the menu, for its glass shadow; the rest is see-through.
        int trim_l = 0, trim_t = 0, trim_r = 0, trim_b = 0;
        bool trim_known = false;
        int raw_x = 0, raw_y = 0, raw_w = 0, raw_h = 0;   // bounds as macOS lists them
        int covered_rects = -1;   // diagnostics: rects masked in its last rendered frame          // consecutive window lists without it (activation blips)
    };

    void watch_loop();
    void setup_assistant_loop();
    void capture_loop();
    // Traffic lights: asks the helper (CHROME) for the AX rects of the windows marked dirty and hands them to the compositor,
    // and runs the queued WINBTN presses. One thread, because every answer takes an AX round trip.
    void chrome_loop();
    void chrome_mark(uint32_t wid, int delay_ms = 0);
    std::thread chrome_thread_;
    std::mutex chrome_mu_;
    std::condition_variable chrome_cv_;
    std::map<uint32_t, int64_t> chrome_due_;               // wid -> when to ask (chrome_mu_)
    std::map<uint32_t, int> chrome_tries_;                 // wid -> failed asks in a row
    std::set<uint32_t> chrome_nobtn_;                      // windows already logged as "no AX buttons"
    std::deque<std::pair<uint32_t, std::string>> press_q_; // WINBTN presses (chrome_mu_)
    void menubar_loop();
    // Screendumps on their own thread while the user interacts: the next frame is captured
    // while the current one is cropped and presented (was strictly one after the other:
    // ~36 ms a round, ~28 fps). The capture loop takes the newest finished frame.
    void dump_loop();
    std::mutex dump_mu_;
    std::condition_variable dump_cv_;
    std::vector<uint8_t> dump_px_;                 // RGB, newest finished screendump
    int dump_w_ = 0, dump_h_ = 0;
    uint64_t dump_seq_ = 0;
    uint64_t dump_taken_ = 0;                      // last frame the capture loop took (one ahead at most)
    std::atomic<int64_t> dump_wanted_ms_{0};       // capture loop wants screendumps (last asked)
    // The app's menu bar (File, Edit, View ... without the Apple menu), shown above the focused
    // app window while the pointer is over the strip just above it. It is a window like the
    // others, cut from the runtime's own menu bar, so clicks open the real macOS menus.
    static constexpr uint32_t kMenuBarWid = 0xFFFFFF01u;
    // The layer a toolbar popup takes (GuestWin::toolbar_popup): macOS's pop-up menu layer, so every
    // !app_layer() path treats it as one.
    static constexpr int kPopupLayer = 101;
    std::atomic<uint64_t> focused_host_id_{0};   // the app window Windows has focused
    std::atomic<int64_t> host_focus_ms_{0};       // when Windows last focused one
    int menubar_x0_ = 0, menubar_x1_ = 0, menubar_h_ = 0;   // app menus in the runtime, points (mu_)
    int reported_menubar_h_ = 0;                             // exact menu bar height from NSScreen (mu_)
    std::pair<int, int> menubar_off_{0, 0};       // host = runtime + this, for the bar and its menus (mu_)
    uint32_t menubar_pid_ = 0;                     // app whose bar is shown, 0 = hidden (mu_)
    std::atomic<int64_t> menubar_click_ms_{0};
    // Windows partly below the runtime's screen have no pixels there (Xcode came back at y 580,
    // 900 tall, on a 984-point screen: cut off). Each is moved up inside the runtime once, by
    // dragging its title bar there; its Windows window stays where it is.
    std::set<uint32_t> fitted_;   // (mu_)
    void fit_offscreen_windows();
    // Setup Assistant (MiniBuddy after an update) showing a screen WSM doesn't click through by
    // itself: its window and the app windows are shown instead of hidden, so the user can answer.
    std::atomic<bool> setup_unhandled_{false};
    void vnc_loop();
    void input_loop();
    void apply_window_list(const std::string& line);
    void sync_host_window(GuestWin& g);
    // Caller holds mu_. The window this one belongs to (window_owner.hpp), 0 = none.
    uint32_t pick_owner(const GuestWin& g) const;
    void restack_host_windows();   // (mu_ held)
    bool lookup(uint64_t host_id, GuestWin& out) const;
    std::vector<std::string> stage_dropped_files(const std::vector<std::wstring>& list, bool share_on);
    void open_staged_files(const std::string& bundle, const std::vector<std::string>& guest_paths);
    bool focus_guest_window(const GuestWin& window, bool pointer_click = false, int x = 0, int y = 0);
    void queue_events(const std::string& events_json, bool urgent = true);
public:
    // Files dropped from File Explorer onto a Mac app's window open in that app. Files on a
    // shared Windows drive are opened in place (~/Windows/C/...), so saving writes the Windows
    // file; anything else (network shares, sharing off) is copied to ~/Downloads first.
    void open_dropped_files(uint64_t host_window_id, const std::vector<std::wstring>& paths);
    // The same drop with the pointer position (window-local runtime points): a real drop through the guest-side dropper when it is
    // installed, else the same as open_dropped_files.
    void drop_files_at(uint64_t host_window_id, int local_x, int local_y, const std::vector<std::wstring>& paths);
    // Finder at the Windows drives (Settings > Files).
    void reveal_windows_drives();
private:
    void queue_abs(int gx, int gy, bool urgent = true);
public:
    // Windows edge drag -> the same edge dragged in the runtime (see InputCallbacks::on_resize).
    void on_resize_drag(uint64_t window_id, int phase, int edge, int x, int y, int w, int h);
    // Keyboard focus left WSM's windows: release everything still held in the runtime.
    void on_focus_lost();
private:
    std::string ssh_base() const;
    // Desktop mode internals
    std::atomic<bool> desktop_active_{false};
    std::atomic<bool> full_session_{false};
    mutable std::mutex desktop_mu_;
    std::unique_ptr<DesktopWindow> desktop_;
    DesktopOptions desktop_opts_;
    desktop::ModifierMode mod_mode_ = desktop::ModifierMode::Windows;
    desktop::WheelAccumulator desk_wheel_;
    bool desk_caps_ = false;                       // our idea of the guest's Caps Lock state
    int desk_src_w_ = 0, desk_src_h_ = 0;          // size of the texture the desktop window holds
    bool desk_force_full_ = true;
    std::vector<uint8_t> desk_scratch_;            // RGB screendump -> BGRA (fallback path only)
    bool desk_res_changed_ = false;
    void present_desktop(const uint8_t* src, int fw, int fh, int bpp, int dx0, int dy0, int dx1, int dy1);
    void desktop_prepare_guest(bool on, bool match_resolution);
    void desktop_sync_guest();
    void desk_key(uint32_t vk, bool down, bool repeat);
    void desk_button(int button, bool down, int ax, int ay);
    void desk_button_only(int button, bool down);      // the button event, the pointer was routed already (multi display)
    bool multi_route(int head, int ax, int ay, bool urgent);
    std::shared_ptr<MultiDisplay> multi_ptr() const;
    mutable std::mutex multi_mu_;
    std::shared_ptr<MultiDisplay> multi_;
    void forward_text(const std::string& utf8);
    std::string ssh_options() const;                     // everything before the host
    std::string ssh_tunnel_command(uint16_t local_port) const;   // ssh -N -L for wsm_winshot
    // Opt-in per-window capture from the guest helper (WSM_WINSHOT=1), docs/per-window-capture.md.
    std::unique_ptr<WinshotClient> winshot_;
    // Canvas display (docs/canvas-display.md): off by default; idle (no plug, no thread work) while its setting is off.
    // Created with winshot_ (it needs the helper). Lock order: mu_ may be held when calling it; it never calls back.
    std::unique_ptr<CanvasController> canvas_;
    void canvas_update_locked();                          // caller holds mu_: hands the window list to canvas_
    // QMP on wsm-cap.sock, shared by the head-0 screendumps (dump_loop) and the canvas (qom-get/set, head-1 dumps).
    std::shared_ptr<wsm::core::QmpSession> cap_qmp_;
    int scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const;

    compositor::RootlessCompositor& compositor_;
    std::string root_;
    std::string ppm_path_;

    std::atomic<bool> running_{false};
    std::atomic<bool> watching_{false};
    std::atomic<int> wsmg_state_{-1};   // ~/bin/wsmg in the guest: -1 not checked this connection, 0 no, 1 yes
    std::atomic<bool> setup_active_{false};
    std::atomic<bool> setup_detection_known_{false};
    std::atomic<bool> setup_needs_attention_{false};
    std::atomic<uint64_t> frames_{0};
    std::atomic<int64_t> last_input_ms_{0};
    std::atomic<int64_t> last_user_ms_{0};   // only real input from the host windows (last_input_ms_ also counts WSM's own cursor moves)
    // Last click, key or scroll: pointer moves shortly after one (menus, popovers, hover
    // highlights) get fast frames too, instead of QEMU's slowed-down idle VNC refresh.
    std::atomic<int64_t> last_press_ms_{0};
    // Diagnostics (ms): last screendump's duration, and input -> first presented change.
    std::atomic<int64_t> diag_dump_ms_{0}, diag_lat_ms_{0}, diag_cycle_ms_{0};
    std::atomic<bool> diag_wait_{false};
public:
    std::string latency_json() const {
        return "{\"dump_ms\":" + std::to_string(diag_dump_ms_.load()) + ",\"input_to_frame_ms\":" + std::to_string(diag_lat_ms_.load()) + ",\"cycle_ms\":" + std::to_string(diag_cycle_ms_.load()) + "}";
    }
private:
    mutable std::atomic<int64_t> last_activity_ms_{0};

    mutable std::mutex mu_;
    std::map<uint32_t, GuestWin> wins_;
    std::map<std::string, int64_t> pending_launches_;
    offsets::Book offsets_;   // host = runtime + offset, per window (window_offsets.hpp)
    // Caller holds mu_. The window's offset ({0, 0} while nothing is known for its app).
    std::pair<int, int> offset_of(const GuestWin& g);
    static bool own_offset(const GuestWin& g) { return app_layer(g.layer) && !g.toolbar_popup && !g.menubar_child; }
    resize::DragGuard drag_guard_;                        // the pointer drag holds the Mac's button (mu_)
    void release_resize_drag(const char* why, bool force);
    uint64_t resize_window_ = 0;                          // edge drag in progress (mu_)
    int64_t resize_end_ms_ = 0;                           // last edge drag ended (mu_)
    uint32_t resize_resync_wid_ = 0;                      // re-sync host bounds once after drag settles (mu_)
    // Windows sized the window itself (Snap, Maximize, the window menu; #154) or it went into
    // WSM's fullscreen (#150): the Mac window is dragged to the same size inside macOS, one
    // placement at a time, so the picture is the app's own and not a stretched or blank one.
    struct Place {
        uint32_t wid = 0;
        int x = 0, y = 0, w = 0, h = 0;      // target in runtime points
        bool has_host = false;               // Windows window origin to keep (points), else where it is now
        int host_x = 0, host_y = 0;
    };
    std::map<uint32_t, Place> place_req_;   // newest request per window (mu_): a newer one replaces it, never a queue
    bool place_busy_ = false;              // (mu_)
    void request_place(const Place& p);
    // WSM_LIVE_RESIZE=ax: during an edge drag the Mac window is set by Accessibility (PLACE) instead of a
    // pointer drag on its edge: one request in flight, only the newest size waits (never a queue).
    resize::LatestOnly<Place> live_place_;   // (mu_)
    void live_place_loop(Place first);
    // Statistics (window_resize.hpp). stats_on() is cheap and checked before measuring anything.
    bool stats_on() const noexcept;
    void stats_frame(uint32_t wid, const std::function<void(resize::WindowStats&)>& f);
    void stats_asked(uint32_t wid, int w, int h, bool dropped = false);   // a size sent to (or coalesced for) the Mac
    void stats_shown(uint32_t wid, int w, int h);                         // a frame of w x h points was shown
    void stats_tick();                                                    // capture_loop: report once a second
    mutable std::mutex stats_mu_;
    std::map<uint32_t, resize::WindowStats> stats_;
    std::map<uint32_t, resize::RoundTrip> rt_;
    int64_t stats_since_ms_ = 0;
    std::string stats_json_;                // the newest report
    std::atomic<int64_t> stats_until_ms_{0};
    bool stats_env_ = false;
    void drag_place(const Place& p);
    struct SavedFrame { int x = 0, y = 0, w = 0, h = 0, host_x = 0, host_y = 0; };
    std::map<uint32_t, SavedFrame> host_fullscreen_;   // windows in WSM fullscreen: frame before (mu_)
    void set_host_fullscreen(const GuestWin& g, bool on);
    // macOS' own full screen (green button, Control+Command+F) puts the app in a Space of its own:
    // the Dock and macOS' menu bar slide in over it and every other window disappears (#156).
    // It is left again and WSM's fullscreen used instead. Caller holds mu_.
    std::map<uint32_t, std::pair<int64_t, int>> native_fs_;   // pid -> last attempt, attempts (mu_)
    void leave_native_fullscreen();
    std::pair<int, int> resize_anchor_{0, 0};
    std::map<uint32_t, int64_t> pid_empty_since_;         // app lost its last window at
    // When the user last asked an app to close a window (Windows close button, the red traffic
    // light, Command+W/Q). Only then does losing its last window quit the app: apps such as
    // Xcode close their welcome or progress window before the next one opens, and were killed
    // in that gap.
    std::map<uint32_t, int64_t> user_close_ms_;
    std::atomic<bool> command_down_{false};
    // Keys (qcode -> Windows VK) and mouse buttons (bit 0 left, 1 right, 2 middle) the runtime
    // has seen pressed and not released. A release that never arrives (focus moved to the Start
    // menu with the Windows key down) left Control held in macOS: left clicks became right
    // clicks and typing turned into Control shortcuts.
    std::mutex held_mu_;
    std::map<std::string, uint32_t> held_keys_;
    uint32_t held_buttons_ = 0;
    void release_held_input(bool all, const std::string& except_key = {}, int except_button = -1);
    std::atomic<bool> kick_watch_{false};
    std::atomic<int64_t> lost_since_{0};   // when the reporter was lost; windows stay up for kLostGraceMs meanwhile (watch_loop)
    std::atomic<bool> frozen_{false};
    std::atomic<int64_t> stack_changed_ms_{0};   // last change of which windows are where in the stack
    std::string stack_sig_;                       // (guarded by mu_)
    std::string guest_order_sig_;                 // app windows bottom to top, as last restacked (mu_)
    std::atomic<uint64_t> list_seq_{0};           // window lists read so far (each one after the last)
    std::string trim_report_;   // last output of the runtime profile script
    // Once, after setup: macOS is up and answering, so the installer is no longer needed.
    // Deletes its leftovers inside macOS and the installer images on Windows (~19 GB).
    void post_setup_cleanup();
    // Instant start: recently used apps are read into macOS's memory, and the most recent one
    // is started hidden, so opening it only has to show a window that already exists.
    void prewarm_apps();
    void fetch_system_icons();
    // iOS Simulator devices without Liquid Glass blurs and background indexing (wsm-sim-tune.sh).
    void tune_simulators();
    std::atomic<int64_t> sim_tune_ms_{0};
    void remember_recent(const std::string& bundle_id);
    std::mutex recent_mu_;
    std::string hidden_bundle_;        // started hidden by prewarm_apps; its windows stay
    int64_t hidden_until_ms_ = 0;      // off Windows until the user opens it (guarded by mu_)
    std::function<void(const std::string&)> on_guest_clipboard_;
    std::atomic<int64_t> clip_to_mac_ms_{0}, clip_from_mac_ms_{0};
    std::function<void(char, const std::string&)> on_guest_event_;
    std::function<void()> on_guest_ready_;
    std::mutex share_mu_;
    std::string share_url_;
    bool share_on_ = false;
    std::mutex clip_mu_;
    std::string last_clip_;
    std::mutex sh_mu_;
    void* sh_proc_ = nullptr;   // persistent ssh + zsh -s
    void* sh_in_ = nullptr;
    void* sh_out_ = nullptr;
    std::atomic<int64_t> last_raise_ms_{0};
    std::atomic<uint32_t> last_raise_pid_{0};
    std::atomic<uint32_t> suppressed_buttons_{0};
    float wheel_remainder_ = 0; // host UI thread; retain precise touchpad deltas
    float hwheel_remainder_ = 0;  // the same for sideways scrolling
    int screen_w_ = 1920, screen_h_ = 1080;               // runtime screen, points
    // The Mac screen follows the largest Windows monitor when that is bigger (a maximized window could
    // not fill it otherwise). WSM_MATCH_MONITOR=0 turns it off. mu_.
    void match_monitor_size();
    void screen_size_changed(int w, int h);   // a new "S" from the reporter (mu_ not held)
    int64_t match_check_ms_ = 0, match_sent_ms_ = 0;
    std::pair<int, int> match_asked_{0, 0}, match_from_{0, 0};
    bool match_pending_ = false;

    struct Frame { int w = 0, h = 0; std::vector<uint8_t> px; };
    std::mutex frame_mu_;
    std::map<uint32_t, Frame> frames_by_win_;   // last presented pixels (BGRA) per window

    // VNC framebuffer (BGRX) and the area changed since the capture loop last looked.
    std::atomic<bool> vnc_live_{false};
    uintptr_t vnc_sock_ = static_cast<uintptr_t>(~0ULL);
    std::mutex fb_mu_;
    // Writes to the VNC socket come from two threads (update requests, input pokes).
    std::mutex vnc_write_mu_;
    std::vector<uint8_t> fb_;
    int fb_w_ = 0, fb_h_ = 0;
    int dirty_x0_ = 0x7fffffff, dirty_y0_ = 0x7fffffff, dirty_x1_ = 0, dirty_y1_ = 0;
    std::thread vnc_thread_;

    std::mutex cap_mu_;
    std::condition_variable cap_cv_;
    std::atomic<bool> cap_kick_{false};

    std::mutex in_mu_;
    std::condition_variable in_cv_;
    std::deque<std::string> in_q_;

    void* watch_proc_ = nullptr;  // HANDLE of the ssh process
    std::thread watch_thread_, capture_thread_, input_thread_, setup_thread_, menubar_thread_, dump_thread_;
};

} // namespace wsm::runtime
