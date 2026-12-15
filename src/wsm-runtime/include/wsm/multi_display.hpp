#pragma once
// Real multi-display Desktop mode (docs/multi-display.md): while Mac Desktop mode is open on head 0, this plugs the extra heads of
// the virtual GPU (2 and 3), arranges them in macOS like the Windows monitors, reads their framebuffers (VNC :17/:18, else QMP
// screendumps) and shows each in its own borderless DesktopWindow on its Windows monitor. The pointer of every window is routed
// to its own Mac display (WARP first when the cursor has to change displays, then the tablet value over that display).
// Nothing here runs unless runtime/config/second-display.json says mode auto|on and Desktop mode opens without Span.
//
// Threads: one run thread (plug, wait, arrange, sources, windows, then it supervises), one present thread (frames -> windows).
// Locking: mu_ guards the state; the windows' callbacks only read the cached displays under mu_ and never block on QMP or ssh.
#include "wsm/canvas_display.hpp"
#include "wsm/desktop_window.hpp"
#include "wsm/second_display_api.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::core { class QmpSession; }

namespace wsm::runtime {

class WinshotClient;

class MultiDisplay {
public:
    struct Deps {
        std::string root;
        std::function<bool(const std::string& cmd, std::string& resp)> qmp;   // qom-get / qom-set on WSM's control socket
        std::shared_ptr<core::QmpSession> cap_qmp;                            // screendump fallback
        std::string ppm_path;                                                 // base path of the fallback dumps
        WinshotClient* winshot = nullptr;                                     // DISPLAYS, ARRANGE, WARP
        std::function<bool()> canvas_plugged;                                 // head 1 still plugged: wait before touching `connected`
        std::function<void(const std::string& events, bool urgent)> queue_events;   // the input queue (events or a 'P' warp item)
        std::function<void(int button, bool down)> button;                    // the button event itself (the pointer was routed already)
        std::function<void(const std::string&)> log;
        std::function<void()> kick;
        DesktopWindow::Callbacks shared;                                      // keys, text, wheel, focus, closed, settings (same as head 0's window)
    };
    explicit MultiDisplay(Deps deps);
    ~MultiDisplay();

    // Starts the run thread for this Desktop session. `base` is head 0's window options (scale, filter, fullscreen, ...);
    // `plan` says which Windows monitor shows which head. The caller opens head 0's window itself.
    void start(const sd::Settings& settings, const sd::Plan& plan, const DesktopWindow::Options& base);
    // Closes the extra windows, stops the sources, unplugs heads 2 and 3 (bounded). Idempotent.
    void stop();

    // Pointer of head `head`'s window (axes 0..32767 across its picture). True when the events were queued here (the displays
    // are known); false: the caller maps as before (feature not ready).
    bool route(int head, int ax, int ay, bool urgent = true);
    // Input thread: moves the guest cursor to a global point (the 'P' item). False: the helper did not answer.
    bool warp(int gx, int gy);
    // True once the extra displays are plugged and known, until stop().
    bool routed() const;

    std::string state_json() const;

private:
    void run();
    void present_loop();
    bool plug(std::string& err);
    void unplug();
    bool wait_displays(int timeout_ms, std::string& err);
    void do_arrange();
    std::string dump_path(int head) const;
    void refresh_displays();
    void set_state(const std::string& s, const std::string& why = {});
    void log(const std::string& m) const { if (deps_.log) deps_.log("multi-display: " + m); }
    bool alive() const { return running_.load(); }

    struct Head {
        int head = 0;                                  // 2 or 3
        int monitor = -1;                              // Windows monitor
        sd::Size size;                                 // what the plan asked the Mac display to be
        std::unique_ptr<CanvasFrameSource> source;
        std::unique_ptr<DesktopWindow> window;
        const char* kind = "";                         // "vnc" | "screendump"
        int src_w = 0, src_h = 0;                      // last uploaded frame size (present thread)
        std::atomic<uint64_t> frames_shown{0};   // counted by the render thread, read by status
    };

    Deps deps_;
    sd::Settings settings_;
    sd::Plan plan_;
    DesktopWindow::Options base_;
    std::thread thread_, present_;
    std::atomic<bool> running_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::mutex wait_mu_;
    std::condition_variable frame_cv_;
    std::atomic<bool> frame_ready_{false};
    std::string state_ = "off", why_;                  // mu_
    std::vector<canvas::Display> displays_;            // mu_
    canvas::PointerTracker pointer_;                   // mu_
    bool ready_ = false;                               // mu_: displays known, windows open
    std::vector<std::unique_ptr<Head>> heads_;         // built by run() before ready_; windows closed by stop()
    uint32_t plugged_bits_ = 0;                        // bits this object set in `connected`
    bool arranged_ = false;
    std::string arrange_note_;
    std::atomic<uint64_t> warps_{0}, warp_fail_{0};
    int64_t started_ms_ = 0;
};

}  // namespace wsm::runtime
