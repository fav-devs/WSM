#pragma once
// Step B "canvas display" (docs/canvas-display.md, design: docs/step-b-canvas-display.md): the Mac arranges the windows
// WSM streams side by side on a hidden second display (head 1); the host reads head 1's framebuffer and crops each
// window from it. On by default ("auto"; [windows] canvas = "off" / runtime/config/canvas-display.json); with it off nothing
// here plugs, places, warps or reads anything and window mode behaves exactly as before.
//
// The decisions are pure and tested (canvas_layout.hpp, canvas_state.hpp); this file executes them:
//   - CanvasFrameSource: head N's pixels, from QEMU's VNC server for that head or from QMP screendumps of it;
//   - CanvasController: its own thread. Plugs display 1 (QMP qom-set), waits for it in the helper's DISPLAYS, starts a
//     frame source, asks WINSTATE for new windows, lays the canvas out and sends PLACE / FULLSCREEN; on leaving it puts
//     the windows back and unplugs. The WindowStreamer asks it which windows to crop from the canvas, whether WSM is
//     moving a window (so the Windows window stays where it is), and how to address the pointer (WARP first).
// Locking: the controller never calls into the WindowStreamer; the streamer may call it with its own lock held.
#include "wsm/canvas_state.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace wsm::core { class QmpSession; }

namespace wsm::runtime {

class WinshotClient;

// One head's framebuffer. read() locks it for the duration of the callback (the reader thread waits meanwhile).
class CanvasFrameSource {
public:
    virtual ~CanvasFrameSource() = default;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual const char* name() const = 0;
    virtual int failures() const = 0;          // consecutive failures (connect, handshake, screendump)
    virtual uint64_t frames() const = 0;       // updates received
    virtual void want(bool) {}                 // screendumps: only while somebody looks
    virtual bool frame_size(int& w, int& h) const = 0;   // false: no frame yet
    struct View {
        const uint8_t* px = nullptr;
        int w = 0, h = 0, bpp = 4;             // 4: B,G,R,X (VNC)   3: R,G,B (screendump)
        canvas::Rect dirty;                    // changed since the previous read (frame pixels)
        uint64_t seq = 0;
    };
    // False when there is no frame yet. The dirty area is reset by the read.
    virtual bool read(const std::function<void(const View&)>& fn) = 0;
};

// VNC (RFB 3.8, raw encoding) on 127.0.0.1:port, the server QEMU runs for one head (`-vnc 127.0.0.1:16,display=gfx,head=1`).
std::unique_ptr<CanvasFrameSource> make_vnc_source(int port, std::function<void()> on_frame);
// QMP screendump of `head` into ppm_path, as fast as it goes while wanted (about 10 a second for 2560x1440).
std::unique_ptr<CanvasFrameSource> make_screendump_source(std::shared_ptr<core::QmpSession> qmp, std::string ppm_path, int head,
                                                          std::function<void()> on_frame);
// Something listens on 127.0.0.1:port (the VM was started with the canvas VNC server).
bool canvas_vnc_listening(int port);

class CanvasController {
public:
    struct Deps {
        std::string settings_file;                                            // runtime/config/canvas-display.json
        std::function<bool()> single_head;                                    // true: the GPU device has no head 1 (macOS 27): stay off
        std::function<bool(const std::string& cmd, std::string& resp)> qmp;  // qom-get / qom-set (WSM's control socket)
        std::shared_ptr<core::QmpSession> cap_qmp;                            // screendumps (shared with the head-0 dumps)
        std::string ppm_path;                                                 // where head-1 screendumps go
        WinshotClient* winshot = nullptr;                                     // PLACE, WARP, DISPLAYS, WINSTATE, FULLSCREEN
        std::function<void(const std::string&)> log;
        std::function<void()> kick;                                           // wake the capture loop (a frame arrived)
    };
    explicit CanvasController(Deps deps);
    ~CanvasController();
    void start();
    // Puts the windows back on display 0 and unplugs display 1 when it was plugged (bounded: a few seconds at most).
    void stop();

    // Every window list (the streamer may hold its lock). active: window mode is running (Mac up, not Desktop mode,
    // not a full session). busy_wid: the user drags that window's edge; pointer_busy: a mouse button is held.
    void update(std::vector<canvas::WinFacts> wins, bool active, uint32_t busy_wid, bool pointer_busy);

    canvas::Settings settings() const;
    canvas::State state() const;
    bool plugged() const;
    // This window's pixels come from the canvas: it is ready, the window lies wholly on the canvas display, and a window
    // WSM placed there is settled and not covered by another app's window.
    bool routed(uint32_t wid, const canvas::Rect& r) const;
    // The window lies wholly on the canvas display (its pixels are not on head 0: per-window capture must not be asked
    // for it either, while the canvas works).
    bool on_canvas_display(const canvas::Rect& r) const;
    // WSM is moving this window (PLACE in flight or just answered): its Windows window must not follow the move.
    bool moving(uint32_t wid) const;
    // A size asked from Windows for a window on the canvas: the frame to ask macOS for (inside the canvas). nullopt: not
    // a canvas window (the caller does what it did before).
    std::optional<canvas::Rect> resize_target(uint32_t wid, int x, int y, int w, int h) const;
    // Display 0 is frozen for 1-2 s around a plug or unplug: "stalled" checks should look away until then (steady ms).
    int64_t freeze_until() const;
    // The canvas display's bounds (global points) while it is plugged and known.
    std::optional<canvas::Rect> canvas_bounds() const;

    // Cropping, once per capture round: one lock of the frame source for all canvas windows.
    struct CropReq {
        uint32_t wid = 0;
        canvas::Rect r;              // the window, global points
        bool force = false;          // crop even when nothing changed there
        // out
        bool got = false;
        int pw = 0, ph = 0;          // pixels
        double density = 1.0;        // frame pixels per point
        std::vector<uint8_t> px;     // BGRA, alpha 255, tight rows
    };
    // False when there is no usable frame (nothing filled).
    bool crop(std::vector<CropReq>& reqs);

    // Pointer: where the next absolute event goes. use=false: the canvas is not plugged; the caller maps as before.
    // wx, wy: the point to WARP to (the asked point, inside its display) when warp is set.
    struct PointerStep { bool use = false, warp = false; int ax = 0, ay = 0, nudge_x = 0, wx = 0, wy = 0; };
    PointerStep pointer(int gx, int gy);
    // Input thread: moves the guest cursor to (gx, gy) before the events for that display. False: it did not answer.
    bool warp(int gx, int gy);

    std::string state_json() const;

private:
    void run();
    void reload_settings(int64_t now);
    bool do_plug(std::string& err);
    void do_teardown(const char* why);
    void ask_displays();
    void ensure_source();
    void plan_and_place(int64_t now);
    bool execute(const canvas::Move& mv, int timeout_ms);
    bool check_frame();
    bool machine_state_ready() const;
    void log(const std::string& m) const { if (deps_.log) deps_.log("canvas: " + m); }

    Deps deps_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool kicked_ = false;                                 // mu_
    canvas::Settings settings_;                           // mu_
    int64_t settings_read_ms_ = -100000;                  // thread only
    canvas::Machine machine_;                             // mu_
    canvas::Planner planner_;                             // mu_
    canvas::PointerTracker pointer_;                      // mu_
    std::vector<canvas::WinFacts> wins_;                  // mu_: the newest list
    bool active_ = false;                                 // mu_
    uint32_t busy_wid_ = 0;                               // mu_
    bool pointer_busy_ = false;                           // mu_
    std::vector<canvas::Display> displays_;               // mu_: newest DISPLAYS while plugged
    int canvas_idx_ = -1;                                 // mu_
    std::string plug_error_;                              // thread only
    bool plug_failed_ = false;                            // thread only
    bool frame_ok_ = false;                               // mu_
    std::map<uint32_t, int64_t> state_retry_;             // thread only: WINSTATE failed: ask again after this time
    std::map<uint32_t, int> state_tries_;                 // thread only
    std::map<uint32_t, int64_t> fs_check_;                // thread only: last re-ask of a window that fills the display
    std::map<uint32_t, int64_t> homing_;                  // mu_: put back / migrated by the unplug: moving() until then
    bool was_active_ = false;                             // mu_
    // The source pointer (capture thread vs controller thread). Lock order: mu_ may be held when taking src_mu_, never
    // the other way round.
    mutable std::mutex src_mu_;
    std::unique_ptr<CanvasFrameSource> source_;           // src_mu_
    canvas::SourceKind source_kind_ = canvas::SourceKind::Auto;   // src_mu_
    int vnc_failures_ = 0;                                // thread only
    std::map<uint32_t, canvas::Rect> crop_geom_;          // capture thread only (crop())
    uint64_t crop_seq_ = 0;                               // capture thread only
    std::atomic<int64_t> last_crop_ms_{0};                // the capture loop asked for canvas pixels (screendump pacing)
    std::atomic<uint64_t> placed_{0}, warps_{0}, warp_fail_{0};
};

}  // namespace wsm::runtime
