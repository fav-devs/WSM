#pragma once
// WinshotClient: receives per-window frames from wsm_winshot (the guest LaunchAgent, see
// docs/per-window-capture.md). Opt-in (WSM_WINSHOT=1). Not used when the flag is off.
//
// An ssh -L tunnel (127.0.0.1:<free port> -> guest 127.0.0.1:4445) carries a TCP connection that
// speaks the wsm_winshot serve protocol: text commands in, frames out (winshot_protocol.hpp).
// When the guest runs wsm-winbus, the same protocol runs over the WSM bus instead (docs/window-bus.md):
// preferred whenever the bus's window channel is open; ssh stays the fallback. WSM_WINSHOT_BUS=0 turns it off.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wsm/winshot_protocol.hpp"

namespace wsm::runtime {

class WinshotClient {
public:
    // ssh_tunnel_command(local_port) returns the full command line of the ssh process that
    // forwards 127.0.0.1:local_port to the helper's port inside the guest.
    // on_activity is called (from the receive thread) when new frames or state arrive.
    WinshotClient(std::function<std::string(uint16_t)> ssh_tunnel_command, std::function<void()> on_activity,
                  std::function<void(const std::string&)> log);
    ~WinshotClient();

    void start();
    void stop();   // idempotent; returns promptly (interrupts connect, recv and backoff waits)

    // Windows to stream (guest window ids). Cheap; only sends when the set changed.
    void set_windows(const std::vector<uint32_t>& wids);

    // Connected, and the helper reports Screen Recording permission granted.
    bool usable() const noexcept { return usable_.load(); }
    // This window has delivered at least one valid frame and has not since failed.
    bool serving(uint32_t wid) const;
    // Empty when serving(wid); otherwise why the crop path is used for it (diagnostics).
    std::string why_not(uint32_t wid) const;

    struct Frame {
        int w = 0, h = 0; uint32_t seq = 0; std::vector<uint8_t> bgra;
        // Measurements (WSM_WINDOW_STATS, `wsm window-stats`), for the frames merged since the last take.
        double transfer_ms = 0;          // first byte -> last byte of the newest frame on this host
        double arrived_ms = 0;           // when it was complete (steady clock, ms): queue time = take - arrived
        double capture_ms = -1, encode_ms = -1;   // guest side (STAT messages, after STATS 1), -1 = unknown
        uint64_t wire_bytes = 0, raw_bytes = 0;   // received since the last take (compressed / pixels)
        int merged = 0;                  // frames received since the last take (more than 1: the host was slower)
    };
    // Copies the window's current picture if it changed since the last take. Returns false when
    // there is nothing new (or the window is not served).
    bool take(uint32_t wid, Frame& out);

    // Types UTF-8 text into the frontmost Mac app through the helper (CGEventKeyboardSetUnicodeString).
    // False when the helper is not usable or the text is too long (> 4 KiB).
    bool send_text(const std::string& utf8);
    // Sends one protocol command line to the helper (letters, digits, space, '_', '.', '-' only).
    // Used for DISPLAY <w> <h> / DISPLAY RESTORE (guest resolution in Desktop mode).
    bool send_command(const std::string& line);
    // Ask the helper for its per-frame capture/encode times (STATS 1/0; kept across reconnects).
    void set_stats(bool on);
    // The helper compresses frames (PROTO 3 accepted: its HELLO says "lz4").
    bool compressed() const noexcept { return lz4_.load(); }

    // The helper may set window frames: its HELLO says "ax=granted" (Accessibility for wsm_winshot).
    bool ax() const noexcept { return usable_.load() && ax_.load(); }
    struct Placed { int x = 0, y = 0, w = 0, h = 0; };
    // Sets a Mac window's frame (runtime screen points, top-left origin) through the helper's PLACE
    // command and waits for its answer, at most timeout_ms. True with the frame the window really has
    // afterwards (an app may refuse a size); false when the helper cannot (not usable, no Accessibility,
    // window not found: `why` says) or did not answer in time. Calls are serialized.
    bool place(uint32_t wid, int x, int y, int w, int h, Placed& out, std::string* why = nullptr, int timeout_ms = 2000);

    // ---- Canvas display (docs/canvas-display.md): the helper's HELLO says "canvas=1" ----
    bool canvas() const noexcept { return usable_.load() && canvas_.load(); }
    // Moves the guest cursor to a global point (before absolute events for another display). Waits for WARPED.
    bool warp(int x, int y, int timeout_ms = 250);
    // The active displays (DISPLAYS). After the first call the helper also reports changes by itself: last_displays().
    bool displays(std::vector<winshot::DisplayInfo>& out, int timeout_ms = 1500);
    // The newest DISPLAYS seen (asked or not); `gen` counts the reports (0: none since connecting).
    std::vector<winshot::DisplayInfo> last_displays(uint64_t* gen = nullptr) const;
    // Sets the origin of displays (ARRANGE), so macOS arranges them like the Windows monitors. The HELLO says "arrange=1".
    bool can_arrange() const noexcept { return usable_.load() && arrange_.load(); }
    bool arrange(const std::vector<winshot::ArrangeItem>& items, std::string* why = nullptr, int timeout_ms = 5000);
    // fullscreen / minimized / modal / AXSubrole of a window (WINSTATE). False when unknown (`why` says).
    bool winstate(uint32_t wid, winshot::WinStateReply& out, std::string* why = nullptr, int timeout_ms = 2000);
    // ---- Traffic lights (docs/window-mode-path.md Q3): the helper's HELLO says "winbtn=1" ----
    bool winbtn() const noexcept { return usable_.load() && ax_.load() && winbtn_.load(); }
    // The three buttons' rects and the active state of a window (CHROME). False when unknown (why says).
    bool chrome(uint32_t wid, winshot::ChromeReply& out, std::string* why = nullptr, int timeout_ms = 1500);
    // AXPress on close / min / zoom, or "restore" (AXMinimized off), through WINBTN. True on OK.
    bool press(uint32_t wid, const std::string& what, std::string* why = nullptr, int timeout_ms = 2500);
    // AXFullScreen on/off (FULLSCREEN), waits for the state; true when the window is in the asked state afterwards.
    bool set_fullscreen(uint32_t wid, bool on, std::string* why = nullptr, int timeout_ms = 3500);

    std::string status() const;   // one line for diagnostics

private:
    struct Slot { Frame frame; uint32_t taken_seq = 0; bool fresh = false; bool ok = false; };
    void run();
    bool session(const std::function<int(uint8_t*, size_t)>& in);
    bool run_bus_session();
    bool open_tunnel(uint16_t& port);
    void close_tunnel();
    bool send_line(const std::string& line);
    void resend_subscription();
    bool wait_ms(int ms);   // interruptible sleep; false when stopping

    std::function<std::string(uint16_t)> tunnel_cmd_;
    std::function<void()> on_activity_;
    std::function<void(const std::string&)> log_;
    std::atomic<bool> running_{false};
    std::atomic<bool> usable_{false};
    std::thread thread_;
    std::mutex tunnel_mu_;
    void* tunnel_proc_ = nullptr;      // HANDLE of the ssh process (tunnel_mu_)
    std::atomic<uintptr_t> sock_{~static_cast<uintptr_t>(0)};
    mutable std::mutex mu_;
    std::map<uint32_t, Slot> slots_;
    std::vector<uint32_t> wanted_;
    std::string last_sub_;
    std::mutex send_mu_;
    std::function<bool(const char*, size_t)> out_;   // writes to the helper (socket or bus session), send_mu_
    std::atomic<bool> via_bus_{false};
    int bus_fails_ = 0;                // bus sessions in a row without HELLO (receive thread only)
    bool bus_tried_ = false;           // the first look for the bus waits for it a little (receive thread only)
    int backoff_ = 1000;               // receive thread only
    std::string hello_;
    std::atomic<bool> ax_{false};
    std::atomic<bool> lz4_{false};
    std::atomic<bool> no_lz4_{false};      // LZ4 data failed to decode once: ask for PROTO 2 from then on
    std::atomic<bool> stats_{false};
    // PLACE: one request in flight (place_mu_); its answer arrives on the receive thread (mu_, place_cv_).
    std::mutex place_mu_;
    std::condition_variable place_cv_;
    uint32_t place_wid_ = 0;
    int place_kind_ = 0;                // 0 waiting, 1 placed, 2 refused
    Placed place_frame_;
    std::string place_why_;
    // Canvas commands: one request in flight per slot (AskSlot::one), answered on the receive thread through `match`
    // (mu_, place_cv_). Slot 0: DISPLAYS, WINSTATE, FULLSCREEN (the controller thread; seconds). Slot 1: WARP (the input
    // thread; must not wait behind a slow WINSTATE). PLACE keeps its own slot, so all three can be in flight.
    struct AskSlot {
        std::mutex one;
        std::function<bool(const std::string&)> match;   // mu_
        std::string reply;                               // mu_
        bool done = false;                               // mu_
    };
    AskSlot asks_[3];                                    // slot 2: CHROME / WINBTN (the traffic lights)
    bool ask(int slot, const std::string& line, std::function<bool(const std::string&)> match, std::string& reply, int timeout_ms);
    std::atomic<bool> canvas_{false};
    std::atomic<bool> winbtn_{false};
    std::atomic<bool> arrange_{false};
    std::vector<winshot::DisplayInfo> displays_;          // mu_
    uint64_t displays_gen_ = 0;                           // mu_
    std::mutex stop_mu_;
    std::condition_variable stop_cv_;
    // Counters for diagnostics (logged every ~10 s while frames flow).
    std::atomic<uint64_t> frames_full_{0}, frames_partial_{0}, bytes_{0}, taken_{0};
};

} // namespace wsm::runtime
