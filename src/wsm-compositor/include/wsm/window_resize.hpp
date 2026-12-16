#pragma once
// Pure logic for resizing streamed Mac windows on Windows (docs/window-mode-resize.md). No Win32 and
// no I/O in here: unit tested by wsm_window_resize_tests. compositor.cpp (hit testing, cursors) and
// window_streamer.cpp (request coalescing, per-stage statistics) use it.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wsm::resize {

// ---------------------------------------------------------------- hit testing

// The Win32 WM_NCHITTEST codes (winuser.h), so the compositor returns them as they are.
enum Hit : int {
    kNone = 0,          // not a resize band: the caller goes on (caption, client, transparent)
    kLeft = 10, kRight = 11, kTop = 12, kTopLeft = 13, kTopRight = 14,
    kBottom = 15, kBottomLeft = 16, kBottomRight = 17,
};

// Resize band widths in window pixels. The window is borderless and drawn edge to edge by the Mac, so
// the band lies just inside its edge (an outer, invisible band would need a bigger HWND than the
// picture). `edge` on the left, right and bottom; a thinner `top` band, because right below it is the
// Mac title bar where a press moves the window; `corner`: how far a corner's diagonal grip reaches
// along each edge (the corners are mostly the transparent rounded parts of the Mac window).
struct Bands {
    int edge = 6, top = 4, corner = 16;
};

// Bands for a monitor at `dpi_scale` (1.0 = 96 dpi): 6 px / 4 px / 16 px at 100 %, wider when scaled.
inline Bands bands_for_scale(float dpi_scale) {
    const float s = std::clamp(dpi_scale, 1.0f, 4.0f);
    Bands b;
    b.edge = static_cast<int>(std::lround(6 * s));
    b.top = static_cast<int>(std::lround(4 * s));
    b.corner = static_cast<int>(std::lround(16 * s));
    return b;
}

// Which resize grip (if any) a client point (x, y) of a `cw` x `ch` window is on.
inline Hit hit_test(int cw, int ch, int x, int y, const Bands& b) {
    if (cw <= 0 || ch <= 0 || x < 0 || y < 0 || x >= cw || y >= ch) return kNone;
    // Tiny windows: the bands never take more than a third of a side.
    const int edge = std::min(b.edge, std::max(1, std::min(cw, ch) / 3));
    const int top = std::min(b.top, std::max(1, ch / 3));
    const int corner = std::min(b.corner, std::max(edge, std::min(cw, ch) / 3));
    const bool l = x < edge, r = x >= cw - edge, t = y < top, btm = y >= ch - edge;
    const bool near_l = x < corner, near_r = x >= cw - corner, near_t = y < corner, near_b = y >= ch - corner;
    if ((t && near_l) || (l && near_t)) return kTopLeft;
    if ((t && near_r) || (r && near_t)) return kTopRight;
    if ((btm && near_l) || (l && near_b)) return kBottomLeft;
    if ((btm && near_r) || (r && near_b)) return kBottomRight;
    if (t) return kTop;
    if (btm) return kBottom;
    if (l) return kLeft;
    if (r) return kRight;
    return kNone;
}

// The cursor Windows shows for a hit code. A borderless (WS_POPUP) window does not get the sizing
// cursors from DefWindowProc, so WM_SETCURSOR sets them itself.
enum class Cursor { Default, SizeWE, SizeNS, SizeNWSE, SizeNESW };
inline Cursor cursor_for(int hit) {
    switch (hit) {
        case kLeft: case kRight: return Cursor::SizeWE;
        case kTop: case kBottom: return Cursor::SizeNS;
        case kTopLeft: case kBottomRight: return Cursor::SizeNWSE;
        case kTopRight: case kBottomLeft: return Cursor::SizeNESW;
        default: return Cursor::Default;
    }
}

// WMSZ_* edge (WM_SIZING, SC_SIZE) for a hit code: WMSZ = HT - 9. 0 when not a resize grip.
inline int sizing_edge(int hit) { return hit >= kLeft && hit <= kBottomRight ? hit - 9 : 0; }

// ---------------------------------------------------------------- latest-only requests

// At most one request in flight; a newer one replaces the waiting one instead of queueing behind it.
// Resizing sends many sizes a second; only the newest matters once the previous one is done.
template <typename T>
class LatestOnly {
public:
    // True: send `v` now (nothing in flight). False: it waits (replacing an older waiting request).
    bool submit(const T& v) {
        if (!busy_) { busy_ = true; ++sent_; return true; }
        if (pending_) ++dropped_;
        pending_ = v;
        return false;
    }
    // The request in flight finished: the waiting one (now in flight), or nothing (idle).
    std::optional<T> done() {
        if (!pending_) { busy_ = false; return std::nullopt; }
        std::optional<T> next = std::move(pending_);
        pending_.reset();
        ++sent_;
        return next;
    }
    bool busy() const { return busy_; }
    int sent() const { return sent_; }
    int dropped() const { return dropped_; }   // superseded before they were sent

private:
    bool busy_ = false;
    std::optional<T> pending_;
    int sent_ = 0, dropped_ = 0;
};

// ---------------------------------------------------------------- statistics

// Samples (milliseconds) of one pipeline stage over a reporting interval.
class Stage {
public:
    void add(double ms) { if (ms >= 0 && std::isfinite(ms)) v_.push_back(ms); }
    size_t count() const { return v_.size(); }
    double avg() const { double s = 0; for (double x : v_) s += x; return v_.empty() ? 0 : s / v_.size(); }
    double max() const { double m = 0; for (double x : v_) m = std::max(m, x); return m; }
    double p50() const { return pct(0.5); }
    double p95() const { return pct(0.95); }
    void clear() { v_.clear(); }
    // "name avg/p95/max ms (n)" or "" when empty.
    std::string summary(const char* name) const {
        if (v_.empty()) return {};
        char b[128];
        std::snprintf(b, sizeof b, "%s %.1f/%.1f/%.1f ms (%zu)", name, avg(), p95(), max(), v_.size());
        return b;
    }

private:
    double pct(double q) const {
        if (v_.empty()) return 0;
        std::vector<double> s = v_;
        std::sort(s.begin(), s.end());
        const size_t i = static_cast<size_t>(std::lround(q * (s.size() - 1)));
        return s[std::min(i, s.size() - 1)];
    }
    std::vector<double> v_;
};

// Resize round trip: a size asked of the Mac (Windows edge at w x h, runtime points) until the first
// frame of about that size is shown. Sizes still unanswered after `give_up_ms` are dropped (the app
// refused them, or a newer one overtook them: only the newest unanswered sizes are kept).
class RoundTrip {
public:
    explicit RoundTrip(int tol = 3, int64_t give_up_ms = 3000) : tol_(tol), give_up_ms_(give_up_ms) {}
    void asked(int w, int h, int64_t now_ms) {
        expire(now_ms);
        if (!q_.empty() && q_.back().w == w && q_.back().h == h) return;   // the same size again
        q_.push_back({w, h, now_ms});
        while (q_.size() > 64) q_.pop_front();
    }
    // A frame of w x h points was shown: the latency of the newest request it answers, if any.
    // Older requests are answered by it too (the Mac jumped past them).
    std::optional<double> shown(int w, int h, int64_t now_ms) {
        expire(now_ms);
        for (size_t i = q_.size(); i-- > 0;) {
            const Req& r = q_[i];
            if (std::abs(r.w - w) <= tol_ && std::abs(r.h - h) <= tol_) {
                const double ms = static_cast<double>(now_ms - r.t);
                q_.erase(q_.begin(), q_.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                return ms;
            }
        }
        return std::nullopt;
    }
    size_t waiting() const { return q_.size(); }

private:
    struct Req { int w, h; int64_t t; };
    void expire(int64_t now) { while (!q_.empty() && now - q_.front().t > give_up_ms_) q_.pop_front(); }
    int tol_;
    int64_t give_up_ms_;
    std::deque<Req> q_;
};

// Everything measured for one window between two reports (WSM_WINDOW_STATS=1, `wsm window-stats`).
struct WindowStats {
    uint32_t frames = 0;            // frames shown on Windows
    uint64_t bytes = 0;             // bytes received for them (after decompression: pixels)
    uint64_t wire_bytes = 0;        // bytes on the wire (compressed)
    Stage capture;                  // guest: capture of the window (wsm_winshot, reported by the helper)
    Stage encode;                   // guest: compression
    Stage transfer;                 // first byte to last byte of a frame on the host
    Stage queue;                    // frame complete -> taken by the capture loop
    Stage prepare;                  // host CPU work before upload (copies, corners, change detection)
    Stage present;                  // upload + DirectComposition commit
    Stage round_trip;               // resize asked -> frame of that size shown
    int resize_asks = 0;            // sizes sent to the Mac
    int resize_dropped = 0;         // sizes superseded before being sent (coalescing)
    void clear() { *this = WindowStats{}; }
};

// One log line, e.g. "wid 123 fps 28.0 MB/s 31.2 (wire 6.1) capture ... transfer ... present ... rt ...".
inline std::string format_stats(uint32_t wid, const WindowStats& s, double seconds) {
    char head[160];
    const double sec = seconds > 0 ? seconds : 1;
    std::snprintf(head, sizeof head, "wid %u fps %.1f MB/s %.1f (wire %.1f)", wid, s.frames / sec,
                  s.bytes / sec / 1e6, s.wire_bytes / sec / 1e6);
    std::string line = head;
    for (const auto& part : {s.capture.summary("capture"), s.encode.summary("encode"), s.transfer.summary("transfer"),
                             s.queue.summary("queue"), s.prepare.summary("prepare"), s.present.summary("present"),
                             s.round_trip.summary("resize-rt")})
        if (!part.empty()) line += " | " + part;
    if (s.resize_asks || s.resize_dropped)
        line += " | resize asks " + std::to_string(s.resize_asks) + " coalesced " + std::to_string(s.resize_dropped);
    return line;
}

// The slowest stage by average (the bottleneck to look at first); "" when nothing was measured.
inline std::string slowest_stage(const WindowStats& s) {
    const std::pair<const char*, const Stage*> all[] = {{"capture", &s.capture}, {"encode", &s.encode},
        {"transfer", &s.transfer}, {"queue", &s.queue}, {"prepare", &s.prepare}, {"present", &s.present}};
    const char* best = "";
    double m = 0;
    for (const auto& [n, st] : all)
        if (st->count() && st->avg() > m) { m = st->avg(); best = n; }
    return best;
}


// Guard for the pointer drag that mirrors a Windows edge drag onto the Mac window. The Mac's left button is held
// down for the whole drag, so something must always let it go: the normal end (phase 2), but also a window that
// vanished, a Windows size loop that ended without telling us, and a drag that outlived any sane time.
enum class DragRelease { None, WindowGone, ButtonUp, TooLong };
struct DragGuard {
    static constexpr int64_t kButtonUpGraceMs = 400;   // physical button up this long without a drag step
    static constexpr int64_t kMaxDragMs = 120000;      // nobody holds an edge for two minutes
    bool active = false;
    uint64_t window = 0;
    int64_t started_ms = 0, last_ms = 0;

    void begin(uint64_t wid, int64_t now) { active = true; window = wid; started_ms = last_ms = now; }
    void touch(int64_t now) { if (active) last_ms = now; }
    void end() { active = false; window = 0; }
    // Called from a periodic tick. A holder who keeps the button down without moving is fine (no timeout on idle).
    DragRelease check(int64_t now, bool window_alive, bool physical_button_down) const {
        if (!active) return DragRelease::None;
        if (!window_alive) return DragRelease::WindowGone;
        if (!physical_button_down && now - last_ms > kButtonUpGraceMs) return DragRelease::ButtonUp;
        if (now - started_ms > kMaxDragMs) return DragRelease::TooLong;
        return DragRelease::None;
    }
};

} // namespace wsm::resize
