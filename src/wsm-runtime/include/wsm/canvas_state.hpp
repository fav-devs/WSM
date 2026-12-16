#pragma once
// Step B "canvas display": settings, the state machine, the placement planner and the QMP command texts. Pure (no OS
// calls); the Windows side (src/wsm-runtime/src/canvas_display.cpp) only executes what these decide.
// Tests: tests/wsm_canvas_tests.cpp. Design: docs/step-b-canvas-display.md section 7, user docs: docs/canvas-display.md.
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "wsm/canvas_layout.hpp"
#include "wsm/mini_json.hpp"

namespace wsm::runtime::canvas {

// ---------------------------------------------------------------- settings

// off: never (the default; window mode works exactly as before). auto: use the canvas when everything it needs is
// there, else the existing path, silently; a failure keeps it off until window mode starts again. on: the same, but
// a failure is retried every 30 s and logged as an error.
enum class Mode { Off, Auto, On };
// Where head 1's pixels come from. auto: VNC on 127.0.0.1:5916 when that listener exists (needs the VM started with
// `-vnc 127.0.0.1:16,display=gfx,head=1`, added when the mode is not off), else QMP screendump of head 1 (~10 fps).
enum class SourceKind { Auto, Vnc, Screendump };

inline const char* mode_name(Mode m) { return m == Mode::On ? "on" : m == Mode::Auto ? "auto" : "off"; }
inline std::optional<Mode> parse_mode(const std::string& s) {
    if (s == "off" || s == "false" || s == "0") return Mode::Off;
    if (s == "auto") return Mode::Auto;
    if (s == "on" || s == "true" || s == "1") return Mode::On;
    return std::nullopt;
}
inline const char* source_name(SourceKind k) { return k == SourceKind::Vnc ? "vnc" : k == SourceKind::Screendump ? "screendump" : "auto"; }
inline std::optional<SourceKind> parse_source(const std::string& s) {
    if (s == "auto") return SourceKind::Auto;
    if (s == "vnc") return SourceKind::Vnc;
    if (s == "screendump") return SourceKind::Screendump;
    return std::nullopt;
}

struct Settings {
    Mode mode = Mode::Auto;               // on by default: measured 26 fps / WindowServer 13-18 % vs 6-11 fps / 85 % for per-window SCK (docs/window-mode-path.md)
    SourceKind source = SourceKind::Auto;
    int gap = kGap;                       // points between canvas windows
    bool operator==(const Settings&) const = default;
};

inline std::string to_json(const Settings& s) {
    return std::string("{\"mode\":\"") + mode_name(s.mode) + "\",\"source\":\"" + source_name(s.source) + "\",\"gap\":" + std::to_string(s.gap) + "}";
}
// Partial updates keep `base`'s other fields. "mode" also takes true/false (on/off). False on bad JSON or values.
inline bool from_json(const std::string& text, const Settings& base, Settings& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    Settings s = base;
    if (const mj::Value* m = v.get("mode")) {
        if (m->t == mj::Value::T::Bool) s.mode = m->b ? Mode::On : Mode::Off;
        else if (auto p = parse_mode(v.str("mode"))) s.mode = *p;
        else return false;
    }
    if (v.get("source")) {
        auto p = parse_source(v.str("source"));
        if (!p) return false;
        s.source = *p;
    }
    s.gap = static_cast<int>(std::clamp(v.num("gap", s.gap), 8.0, 200.0));
    out = s;
    return true;
}

inline constexpr int kVncPortHead1 = 5916;    // -vnc 127.0.0.1:16
inline constexpr const char* kVncHead1Arg = "-vnc 127.0.0.1:16,display=gfx,head=1";

// QEMU arguments the canvas wants at the next VM start (a VNC server on head 1), empty when not needed.
inline std::string extra_args(const Settings& s) {
    return s.mode != Mode::Off && s.source != SourceKind::Screendump ? std::string(kVncHead1Arg) : std::string();
}

// vm.toml already carries the head-1 VNC server (the check runtime_host does before rewriting extra args).
inline bool args_present(const std::string& all_extra_args) { return all_extra_args.find("head=1") != std::string::npos; }

inline SourceKind choose_source(SourceKind setting, bool vnc_listening, int vnc_failures) {
    if (setting != SourceKind::Auto) return setting;
    return vnc_listening && vnc_failures < 3 ? SourceKind::Vnc : SourceKind::Screendump;
}

// ---------------------------------------------------------------- QMP (display 1 plug / unplug, screendump)

inline constexpr const char* kGfxPath = "/machine/peripheral/gfx";
inline std::string qom_get_cmd(const std::string& prop) {
    return std::string("{\"execute\":\"qom-get\",\"arguments\":{\"path\":\"") + kGfxPath + "\",\"property\":\"" + prop + "\"}}";
}
inline std::string qom_set_connected_cmd(uint32_t mask) {
    return std::string("{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"") + kGfxPath +
           "\",\"property\":\"connected\",\"value\":" + std::to_string(mask) + "}}";
}
// Display 0 is always connected; displays 1-3 are bits 1-3. The other bits are kept.
inline uint32_t plug_mask(uint32_t cur, int head = 1) { return cur | 1u | (1u << head); }
inline uint32_t unplug_mask(uint32_t cur, int head = 1) { return (cur | 1u) & ~(1u << head); }
inline bool head_connected(uint32_t mask, int head = 1) { return (mask >> head) & 1u; }

// {"return": 3} / {"return": true}. False on an error reply or anything else.
inline bool parse_return_int(const std::string& resp, long& out) {
    mj::Value v;
    if (!mj::parse(resp, v) || !v.is_obj()) return false;
    const mj::Value* r = v.get("return");
    if (!r || r->t != mj::Value::T::Num) return false;
    out = static_cast<long>(r->n);
    return true;
}
inline bool parse_return_bool(const std::string& resp, bool& out) {
    mj::Value v;
    if (!mj::parse(resp, v) || !v.is_obj()) return false;
    const mj::Value* r = v.get("return");
    if (!r || r->t != mj::Value::T::Bool) return false;
    out = r->b;
    return true;
}

// The screendump command for one head (the old code hard-coded head 0). Backslashes become slashes (QEMU on Windows).
inline std::string screendump_cmd(const std::string& path, int head) {
    std::string p;
    for (char c : path) {
        if (c == '\\') p += '/';
        else if (c == '"') continue;
        else p += c;
    }
    return "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + p + "\",\"device\":\"gfx\",\"head\":" + std::to_string(head) +
           ",\"format\":\"ppm\"}}";
}

// ---------------------------------------------------------------- state machine

enum class State { Off, Plugging, WaitDisplays, Ready, Degraded };
inline const char* state_name(State s) {
    switch (s) {
        case State::Off: return "off";
        case State::Plugging: return "plugging";
        case State::WaitDisplays: return "wait-displays";
        case State::Ready: return "ready";
        case State::Degraded: return "degraded";
    }
    return "?";
}

// What the controller observed since the last step.
struct Facts {
    bool want = false;             // setting not off, window mode on (Mac up, not Desktop mode / full session)
    bool helper_ok = false;        // wsm_winshot connected, ax=granted, canvas=1 in its HELLO
    bool plug_failed = false;      // the last Plug action failed (display-changes false, qom-set refused, no QMP)
    std::string plug_error;
    bool geometry_ok = false;      // DISPLAYS shows the canvas display, same scale as display 0
    bool frame_ok = false;         // the frame source delivered a head-1 frame of the canvas display's size
    int source_failures = 0;       // consecutive frame source failures
};

enum class Action { None, Plug, AskDisplays, Teardown };

// Off -> Plugging (Plug) -> WaitDisplays (AskDisplays every 500 ms; up to 6 s for the display, 8 s for a frame) -> Ready.
// Leaving (want false) from any plugged state: Teardown (windows back, unplug) -> Off. The helper lost: Teardown -> Off,
// plugged again 10 s after it is back. A failure: Teardown -> Degraded;
// Degraded stays (auto) or goes back to Off after 30 s (on) so the next step plugs again. The controller tells the
// machine about the plug with plugged().
class Machine {
public:
    explicit Machine(Mode mode = Mode::Auto) : mode_(mode) {}
    void set_mode(Mode m) { mode_ = m; }
    State state() const { return state_; }
    const std::string& why() const { return why_; }
    bool plugged() const { return plugged_; }
    void plugged(bool on, int64_t now) { plugged_ = on; freeze_until_ = now + kFreezeMs; }
    // Display 0 stops presenting for 1-2 s around a plug or unplug: "stalled" watchdogs should look away until then.
    int64_t freeze_until() const { return freeze_until_; }

    Action step(int64_t now, const Facts& f) {
        switch (state_) {
            case State::Off:
                if (!f.want) { why_ = "not wanted (setting off or window mode not running)"; return plugged_ ? teardown(State::Off, now) : Action::None; }
                if (!f.helper_ok) { why_ = "waiting for wsm_winshot (needs ax=granted and canvas=1)"; return Action::None; }
                if (now < not_before_) return Action::None;          // the helper came back just now: let it settle
                return go(State::Plugging, now, "plugging display 1"), Action::Plug;
            case State::Plugging:
                if (f.plug_failed) return fail(now, "plug failed: " + f.plug_error);
                if (!f.want) return teardown(State::Off, now);
                go(State::WaitDisplays, now, "waiting for display 1 and its first frame");
                last_ask_ = now;
                return Action::AskDisplays;
            case State::WaitDisplays:
                if (!f.want) return teardown(State::Off, now);
                if (!f.helper_ok) return lost(now);
                if (f.geometry_ok && f.frame_ok) { go(State::Ready, now, "ready"); return Action::None; }
                if (!f.geometry_ok && now - since_ > kDisplayWaitMs) return fail(now, "display 1 did not appear in DISPLAYS");
                if (!f.frame_ok && now - since_ > kFrameWaitMs) return fail(now, "no usable frame of head 1 (size mismatch or no source)");
                if (now - last_ask_ >= 500) { last_ask_ = now; return Action::AskDisplays; }
                return Action::None;
            case State::Ready:
                if (!f.want) return teardown(State::Off, now);
                if (!f.helper_ok) return lost(now);
                if (!f.geometry_ok) return fail(now, "canvas display changed or disappeared");
                if (f.source_failures >= kMaxSourceFailures) return fail(now, "frame source failed " + std::to_string(f.source_failures) + " times");
                return Action::None;
            case State::Degraded:
                if (!f.want) { go(State::Off, now, "not wanted"); return plugged_ ? Action::Teardown : Action::None; }
                if (plugged_) return Action::Teardown;
                if (mode_ == Mode::On && now - since_ >= kRetryMs) { go(State::Off, now, "retrying"); return Action::None; }
                return Action::None;
        }
        return Action::None;
    }
    // Window mode restarted (or the setting changed): a degraded canvas may try again.
    void reset(int64_t now) { if (state_ == State::Degraded) go(State::Off, now, "reset"); }

    static constexpr int64_t kFreezeMs = 4000, kDisplayWaitMs = 6000, kFrameWaitMs = 8000, kRetryMs = 30000, kReplugMs = 10000;
    static constexpr int kMaxSourceFailures = 3;

private:
    void go(State s, int64_t now, const std::string& why) { state_ = s; since_ = now; why_ = why; }
    Action teardown(State next, int64_t now) { go(next, now, next == State::Off ? "leaving" : why_); return plugged_ ? Action::Teardown : Action::None; }
    Action fail(int64_t now, const std::string& why) { go(State::Degraded, now, why); return plugged_ ? Action::Teardown : Action::None; }
    // The helper went away (guest restart, wsm_winshot restarted, Accessibility revoked): not a failure of the canvas.
    // Tear down and start again once it is back, at most every kReplugMs (each plug freezes display 0 for 1-2 s).
    Action lost(int64_t now) {
        go(State::Off, now, "helper lost (connection, Accessibility or canvas capability): waiting for it");
        not_before_ = now + kReplugMs;
        return plugged_ ? Action::Teardown : Action::None;
    }
    Mode mode_;
    State state_ = State::Off;
    std::string why_ = "off";
    int64_t since_ = 0, last_ask_ = 0, freeze_until_ = 0, not_before_ = 0;
    bool plugged_ = false;
};

// ---------------------------------------------------------------- placement planner

// What the helper said about a window (WINSTATE).
struct WinState { bool fullscreen = false, minimized = false, modal = false; std::string role; };

// A placement for the controller to send (PLACE), or a request to leave macOS fullscreen (FULLSCREEN wid 0).
struct Move {
    enum Kind { Place, Home, ExitFullscreen } kind = Place;
    uint32_t wid = 0;
    Rect to;
};

// Decides, from each window list, which windows go where; remembers what it asked and what macOS answered.
// Rules (step B doc section 7): classify; lay out the canvas windows (stable); PLACE a window whose frame differs from
// its slot, at most every 250 ms per window, never one the user is dragging or sizing; a refused placement 3 times ->
// that window stays on the fallback path; a window that stops qualifying goes back to its first frame on display 0;
// closed windows free their slots. Crop only windows that are settled (their frame equals the slot for 2 lists in a row)
// and not covered by another app's window.
class Planner {
public:
    struct Inputs {
        Rect area;                     // canvas visible area (global points)
        Rect home;                     // display 0 visible area: where windows go back to
        Rect canvas_bounds;            // the whole canvas display
        int gap = kGap;
        uint32_t busy_wid = 0;         // the user drags this window's edge
        bool pointer_busy = false;     // a mouse button is held: move nothing
    };

    std::vector<Move> plan(int64_t now, const std::vector<WinFacts>& wins_in, const Inputs& in) {
        std::vector<Move> moves;
        std::set<uint32_t> present;
        for (const WinFacts& w : wins_in) present.insert(w.wid);
        for (auto it = mem_.begin(); it != mem_.end();) it = present.count(it->first) ? std::next(it) : mem_.erase(it);
        for (auto it = states_.begin(); it != states_.end();) it = present.count(it->first) ? std::next(it) : states_.erase(it);

        std::vector<WinFacts> wins = wins_in;
        for (WinFacts& w : wins) {
            Mem& m = mem_[w.wid];
            if (!m.seen) { m.seen = true; m.order = ++order_; m.original = w.r; m.on_canvas_at_birth = contains(in.canvas_bounds, w.r); }
            if (auto s = states_.find(w.wid); s != states_.end()) {
                w.state_known = true; w.fullscreen = s->second.fullscreen; w.minimized = s->second.minimized;
                w.modal = s->second.modal; w.role = s->second.role;
            }
        }
        std::sort(wins.begin(), wins.end(), [&](const WinFacts& a, const WinFacts& b) { return mem_[a.wid].order < mem_[b.wid].order; });

        std::vector<Item> items;
        std::map<uint32_t, Rect> current;
        for (const WinFacts& w : wins) {
            Mem& m = mem_[w.wid];
            Verdict v = classify(w, in.area);
            if (m.refused) v = {Route::Fallback, "placement refused 3 times"};
            m.why = v.why;
            if (v.route == Route::Canvas) {
                items.push_back({w.wid, w.r.w, w.r.h});
                // Its position now, with the size of its slot (a size change lets the layout move the one that grew).
                if (contains(in.canvas_bounds, w.r))
                    current[w.wid] = m.assigned && same_origin(m.slot, w.r, 0) ? Rect{w.r.x, w.r.y, m.slot.w, m.slot.h} : w.r;
                continue;
            }
            m.assigned = false; m.settled = 0;
            // On the canvas and in macOS fullscreen: bring it back first (it hides every other canvas window).
            if (w.state_known && w.fullscreen && m.placed_by_us && contains(in.canvas_bounds, w.r)) {
                if (now - m.last_ask >= 2000 && m.fs_tries < 3 && !in.pointer_busy) {
                    m.last_ask = now; ++m.fs_tries; m.moving_until = now + 3000;
                    moves.push_back({Move::ExitFullscreen, w.wid, w.r});
                }
                continue;
            }
            // Was ours and no longer qualifies (grew beyond the canvas, became something else): back home. Not a window in
            // WSM's fullscreen: WSM itself is moving it to display 0 (set_host_fullscreen), and brings it back afterwards.
            if (m.placed_by_us && overlaps(in.canvas_bounds, w.r) && !w.fullscreen && !w.host_fullscreen && !in.pointer_busy &&
                w.wid != in.busy_wid && now - m.last_ask >= 1000) {
                m.last_ask = now; m.moving_until = now + 3000;
                moves.push_back({Move::Home, w.wid, home_frame(m, w.r, in.home)});
            }
        }
        const Layout l = layout(in.area, in.gap, items, current);
        unplaced_ = l.unplaced;
        for (uint32_t wid : l.unplaced) { mem_[wid].assigned = false; mem_[wid].settled = 0; mem_[wid].why = "canvas full"; }
        // A window with no slot that sits on the canvas display anyway (macOS opened it there while the canvas was full) would
        // cover the windows that have one: they could not be cropped cleanly and all fall back to ScreenCaptureKit. Send it
        // to display 0, where it takes the fallback path (it goes back to the canvas by itself when a slot frees up).
        for (const WinFacts& w : wins) {
            if (std::find(l.unplaced.begin(), l.unplaced.end(), w.wid) == l.unplaced.end()) continue;
            Mem& m = mem_[w.wid];
            if (overlaps(in.canvas_bounds, w.r) && !w.fullscreen && !w.host_fullscreen && !in.pointer_busy &&
                w.wid != in.busy_wid && now - m.last_ask >= 1000) {
                m.last_ask = now; m.moving_until = now + 3000;
                moves.push_back({Move::Home, w.wid, home_frame(m, w.r, in.home)});
            }
        }
        for (const WinFacts& w : wins) {
            auto s = l.slots.find(w.wid);
            if (s == l.slots.end()) continue;
            Mem& m = mem_[w.wid];
            m.assigned = true;
            m.slot = s->second;
            if (nearly_equal(w.r, m.slot, 1)) { if (m.settled < 1000) ++m.settled; m.fs_tries = 0; continue; }
            m.settled = 0;
            if (in.pointer_busy || w.wid == in.busy_wid || now < m.moving_until || now - m.last_ask < 250) continue;
            m.last_ask = now; m.moving_until = now + 3000;
            moves.push_back({Move::Place, w.wid, m.slot});
        }
        // Covered by another app's window on the canvas display (a new window cascaded onto it, a prompt): not clean.
        clean_.clear();
        for (const WinFacts& w : wins) {
            const Mem& m = mem_[w.wid];
            if (!m.assigned || m.settled < kSettleLists) continue;
            bool covered = false;
            for (const WinFacts& o : wins_in)
                if (o.wid != w.wid && o.pid != w.pid && overlaps(o.r, w.r)) { covered = true; break; }
            if (!covered) clean_.insert(w.wid);
        }
        return moves;
    }

    // The helper answered a Place/Home (ok: PLACED with `actual`) or refused it / did not answer.
    void placed(uint32_t wid, const Move& mv, bool ok, const Rect& actual, int64_t now) {
        auto it = mem_.find(wid);
        if (it == mem_.end()) return;
        Mem& m = it->second;
        m.moving_until = now + 1500;               // the window list still has to show the new frame
        if (mv.kind == Move::Home) { m.placed_by_us = false; return; }
        if (mv.kind == Move::ExitFullscreen) return;
        if (!ok || !same_origin(actual, mv.to, 2)) {
            if (++m.failures >= 3) m.refused = true;
        } else {
            m.failures = 0;
        }
        if (ok) m.placed_by_us = true;
    }

    // Windows whose WINSTATE is not known yet (new windows), at most `max` (oldest first).
    std::vector<uint32_t> need_state(const std::vector<WinFacts>& wins, size_t max = 4) const {
        std::vector<uint32_t> out;
        for (const WinFacts& w : wins) {
            if (out.size() >= max) break;
            if (states_.count(w.wid) || w.layer != 0 || w.owner_wid || w.popup || skipped_owner(w.owner, w.bundle)) continue;
            out.push_back(w.wid);
        }
        return out;
    }
    void set_state(uint32_t wid, const WinState& s) { states_[wid] = s; }
    // Ask again (a window that filled the canvas display may have entered fullscreen).
    void forget_state(uint32_t wid) { states_.erase(wid); }

    // Windows to put back when the canvas goes away: every window WSM placed that is still on the canvas display.
    std::vector<Move> teardown(const std::vector<WinFacts>& wins, const Rect& canvas_bounds, const Rect& home) {
        std::vector<Move> out;
        for (const WinFacts& w : wins) {
            auto it = mem_.find(w.wid);
            if (it == mem_.end() || !contains(canvas_bounds, w.r)) continue;
            if (!it->second.placed_by_us && !it->second.on_canvas_at_birth) continue;
            out.push_back({Move::Home, w.wid, home_frame(it->second, w.r, home)});
        }
        return out;
    }
    void clear() { mem_.clear(); states_.clear(); clean_.clear(); unplaced_.clear(); }

    bool clean(uint32_t wid) const { return clean_.count(wid) != 0; }
    bool assigned(uint32_t wid) const { auto it = mem_.find(wid); return it != mem_.end() && it->second.assigned; }
    bool moving(uint32_t wid, int64_t now) const { auto it = mem_.find(wid); return it != mem_.end() && now < it->second.moving_until; }
    std::optional<Rect> slot(uint32_t wid) const {
        auto it = mem_.find(wid);
        return it != mem_.end() && it->second.assigned ? std::optional<Rect>(it->second.slot) : std::nullopt;
    }
    std::string why(uint32_t wid) const { auto it = mem_.find(wid); return it == mem_.end() ? std::string("unknown window") : it->second.why; }
    const std::vector<uint32_t>& unplaced() const { return unplaced_; }

    static constexpr int kSettleLists = 2;

private:
    struct Mem {
        bool seen = false;
        uint64_t order = 0;
        Rect original;                 // first frame seen: where it goes back to
        bool on_canvas_at_birth = false;
        bool assigned = false, placed_by_us = false, refused = false;
        Rect slot;
        int settled = 0, failures = 0, fs_tries = 0;
        int64_t last_ask = -1000000, moving_until = 0;
        std::string why;
    };
    // Its first frame, when that was on display 0; else (born on the canvas) the same size at the home area's corner.
    static Rect home_frame(const Mem& m, const Rect& now, const Rect& home) {
        const Rect base = !m.on_canvas_at_birth ? m.original : Rect{home.x + 40, home.y + 20, now.w, now.h};
        return clamp_place({base.x, base.y, now.w, now.h}, home);
    }
    std::map<uint32_t, Mem> mem_;
    std::map<uint32_t, WinState> states_;
    std::set<uint32_t> clean_;
    std::vector<uint32_t> unplaced_;
    uint64_t order_ = 0;
};

// ---------------------------------------------------------------- pointer display tracking

// The usb-tablet maps over the display the guest cursor is on, and absolute events cannot cross displays: before an
// event for another display the guest has to warp the cursor there (WARP). After a warp QEMU would drop an absolute
// value equal to the last one it sent, so a nudge value goes first.
class PointerTracker {
public:
    struct Step { bool warp = false; int display = -1; int ax = 0, ay = 0; int nudge_x = 0; };
    // The point (global) the next abs event goes to.
    Step to(const std::vector<Display>& ds, int gx, int gy) {
        Step s;
        const AbsPoint a = abs_for(ds, gx, gy);
        s.display = a.display; s.ax = a.x; s.ay = a.y;
        s.nudge_x = a.x >= 64 ? a.x - 64 : a.x + 64;
        if (a.display >= 0 && a.display != current_) { s.warp = true; current_ = a.display; }
        return s;
    }
    void unknown() { current_ = -1; }        // reconnect, display change, a failed warp
    int current() const { return current_; }
private:
    int current_ = -1;
};

}  // namespace wsm::runtime::canvas
