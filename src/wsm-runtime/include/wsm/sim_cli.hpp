// `wsm sim ...` on Windows (docs/ios-simulator.md): the pure part, unit-tested in tests/wsm_sim_cli_tests.cpp.
//
// Most subcommands run `wsmg sim ...` on the Mac (wsm_sim, src/wsm-guest-agent/wsm_sim.m) and pass its output
// and exit code through. Two are partly Windows-side:
//   screenshot [--out FILE]   the Mac sends the PNG as base64; wsm writes FILE on Windows
//   fps                       --method window (the default) is `wsmg sim fps` on the Mac: the Simulator window's own
//                             frames, counted with ScreenCaptureKit. --method mirror [--seconds N] [--interval MS]
//                             [--scroll up|down] samples frames_rendered of the Windows desktop mirror
//                             (GET /api/desktop): what reaches Windows, not what the simulator draws
// Exit codes: wsm_sim's (0 ok, 1 failed, 2 usage, 3 no such device / not booted / no window, 5 WSM's Mac helper
// not running, 6 missing permission), plus wsm's own (docs/mac-shell.md).
#pragma once
#include "wsm/mac_shell.hpp"
#include "wsm/mini_json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace wsm::runtime::simcli {

enum class Kind { Remote, Screenshot, Fps };

struct Plan {
    Kind kind = Kind::Remote;
    std::vector<std::string> args;   // for `wsmg sim` (Remote, Screenshot)
    std::string out_file;            // Screenshot: where on Windows ("" = a name made from the time)
    bool read_stdin = false;         // type with no text: the text comes from wsm's stdin
    // fps
    std::string method;              // "window" (Remote: `wsmg sim fps`) or "mirror" (Fps: the desktop mirror)
    int seconds = 5, interval_ms = 250;
    std::string scroll;              // "up" / "down": scroll the simulator while sampling
    std::string device;              // fps --scroll: which simulator
    bool json = false;
    std::string summary;             // for the agent activity log (never typed text)
};

inline const char* usage() {
    return "usage: wsm sim list [--json]\n"
           "       wsm sim boot NAME|UDID [--no-open]\n"
           "       wsm sim tap X Y [--ms HOLD] [--retry]        (device points, top-left of the screen; hold 100 ms)\n"
           "       wsm sim swipe X1 Y1 X2 Y2 [--ms N] [--hz N|display] [--ease E]\n"
           "       wsm sim scroll up|down|left|right [--repeat N] [--ms N] [--distance F] [--pause MS] [--hz N|display] [--ease E]\n"
           "       wsm sim type TEXT | type < file\n"
           "       wsm sim home\n"
           "       wsm sim screenshot [--out FILE.png]\n"
           "       wsm sim geometry [--json]\n"
           "       wsm sim fps [--seconds N] [--scroll up|down|left|right [--one-way]] [--hz N] [--capture C] [--json]\n"
           "                                    (the Simulator window's frames on the Mac; --seconds 1..25; it flings back and\n"
           "                                    forth for the whole count; --capture auto|sck|display-stream|window-server|window-poll)\n"
           "       wsm sim fps --method mirror [--seconds N] [--interval MS] [--scroll up|down] [--json]\n"
           "                                    (the frames of WSM's desktop mirror on Windows; needs `wsm desktop`)\n"
           "       every command: --device NAME|UDID (needed when several simulators are booted)\n"
           "       gestures: --hz events a second (10..480 or display; 120), --ease linear|in-out|out|fling, --no-move\n";
}

inline bool is_number(const std::string& s, double lo, double hi) {
    if (s.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    return end && *end == 0 && std::isfinite(v) && v >= lo && v <= hi;
}
inline bool is_int(const std::string& s, long lo, long hi, int* out = nullptr) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (!end || *end != 0 || v < lo || v > hi) return false;
    if (out) *out = static_cast<int>(v);
    return true;
}

// The command line after `wsm sim`. stdin_is_pipe: wsm's stdin is a file or pipe (not a console).
// False with err set for a usage error. Everything the Mac checks again is only checked loosely here: enough to
// fail fast on the obvious, never stricter than wsm_sim.
inline bool parse(const std::vector<std::string>& a, bool stdin_is_pipe, Plan& p, std::string& err) {
    p = Plan{};
    if (a.empty() || a[0] == "help" || a[0] == "--help" || a[0] == "-h") { err = usage(); return false; }
    const std::string& cmd = a[0];
    static const char* const remote[] = {"list", "boot", "tap", "swipe", "scroll", "type", "home", "screenshot", "geometry"};
    bool known = cmd == "fps";
    for (const char* r : remote) if (cmd == r) known = true;
    if (!known) { err = "wsm sim: unknown command " + cmd + "\n" + usage(); return false; }

    // Options that take a value, so their values are not counted as positional arguments.
    auto takes_value = [&](const std::string& o) {
        return o == "--device" || o == "-d" || o == "--ms" || o == "--repeat" || o == "--pause" || o == "--distance" ||
               o == "--title-bar" || o == "--out" || o == "-o" || o == "--seconds" || o == "--interval" || o == "--scroll" ||
               o == "--hz" || o == "--ease" || o == "--method" || o == "--capture";
    };
    std::vector<std::string> pos;
    std::string device;
    bool dashdash = false;
    for (size_t i = 1; i < a.size(); ++i) {
        const std::string& x = a[i];
        if (!dashdash && x == "--") { dashdash = true; continue; }
        if (!dashdash && takes_value(x)) {
            if (i + 1 >= a.size()) { err = "wsm sim " + cmd + ": " + x + " needs a value\n"; return false; }
            if (x == "--device" || x == "-d") device = a[i + 1];
            ++i;
            continue;
        }
        if (!dashdash && x.size() > 1 && x[0] == '-' && !is_number(x, -1e9, 1e9)) continue;   // a flag: wsm_sim judges it
        pos.push_back(x);
    }

    if (cmd == "fps") {
        p.method = "window";
        std::vector<std::string> rest{"fps"};
        for (size_t i = 1; i < a.size(); ++i) {
            if (a[i] == "--method") {
                if (i + 1 >= a.size() || (a[i + 1] != "window" && a[i + 1] != "mirror")) { err = "wsm sim fps: --method is window or mirror\n"; return false; }
                p.method = a[++i];
            } else {
                rest.push_back(a[i]);
            }
        }
        if (p.method == "window") {
            // `wsmg sim fps` on the Mac (wsm_sim judges the details); checked here only to fail fast.
            p.kind = Kind::Remote;
            for (size_t i = 1; i < rest.size(); ++i) {
                const std::string& x = rest[i];
                const std::string v = i + 1 < rest.size() ? rest[i + 1] : std::string();
                if (x == "--seconds") {
                    if (!is_int(v, 1, 25, &p.seconds)) {
                        err = "wsm sim fps: --seconds is 1..25 (the Mac counts in one request; --method mirror goes to 300)\n";
                        return false;
                    }
                    ++i;
                } else if (x == "--scroll") {
                    if (v != "up" && v != "down" && v != "left" && v != "right") { err = "wsm sim fps: --scroll is up, down, left or right\n"; return false; }
                    p.scroll = v;
                    ++i;
                } else if (x == "--interval") {
                    err = "wsm sim fps: --interval is for --method mirror (the window method times every frame)\n";
                    return false;
                } else if (takes_value(x)) {
                    ++i;
                } else if (x == "--json") {
                    p.json = true;
                } else if (x.size() < 2 || x[0] != '-') {
                    err = "wsm sim fps: unexpected " + x + "\n";
                    return false;
                }
            }
            p.args = rest;
            p.summary = "fps " + std::to_string(p.seconds) + " s (window)" + (p.scroll.empty() ? "" : " scrolling " + p.scroll);
            return true;
        }
        p.kind = Kind::Fps;
        p.device = device;
        for (size_t i = 1; i < rest.size(); ++i) {
            const std::string& x = rest[i];
            const std::string v = i + 1 < rest.size() ? rest[i + 1] : std::string();
            if (x == "--seconds") { if (!is_int(v, 1, 300, &p.seconds)) { err = "wsm sim fps: --seconds is 1..300\n"; return false; } ++i; }
            else if (x == "--interval") { if (!is_int(v, 50, 2000, &p.interval_ms)) { err = "wsm sim fps: --interval is 50..2000 ms\n"; return false; } ++i; }
            else if (x == "--scroll") {
                if (v != "up" && v != "down") { err = "wsm sim fps --method mirror: --scroll is up or down\n"; return false; }
                p.scroll = v;
                ++i;
            }
            else if (x == "--device" || x == "-d") ++i;
            else if (x == "--json") p.json = true;
            else { err = "wsm sim fps --method mirror: unexpected " + x + "\n"; return false; }
        }
        if (p.interval_ms > p.seconds * 1000) { err = "wsm sim fps: --interval is longer than --seconds\n"; return false; }
        p.summary = "fps " + std::to_string(p.seconds) + " s (mirror)" + (p.scroll.empty() ? "" : " scrolling " + p.scroll);
        return true;
    }

    if (cmd == "tap" || cmd == "swipe") {
        const size_t want = cmd == "tap" ? 2 : 4;
        if (pos.size() != want) { err = std::string("usage: wsm sim ") + (cmd == "tap" ? "tap X Y [--ms HOLD]" : "swipe X1 Y1 X2 Y2 [--ms N]") + "\n"; return false; }
        for (const auto& v : pos)
            if (!is_number(v, 0, 100000)) { err = "wsm sim " + cmd + ": not a coordinate: " + v + " (device points)\n"; return false; }
    } else if (cmd == "scroll") {
        if (pos.size() != 1 || (pos[0] != "up" && pos[0] != "down" && pos[0] != "left" && pos[0] != "right")) {
            err = "usage: wsm sim scroll up|down|left|right [--repeat N] [--ms N] [--distance F]\n";
            return false;
        }
    } else if (cmd == "boot") {
        if (pos.size() + (device.empty() ? 0 : 1) != 1) { err = "usage: wsm sim boot NAME|UDID [--no-open]   (wsm sim list shows them)\n"; return false; }
    } else if (cmd == "type") {
        bool has_stdin_flag = false;
        for (size_t i = 1; i < a.size(); ++i) if (a[i] == "--stdin") has_stdin_flag = true;
        if (pos.empty() && !has_stdin_flag) {
            if (!stdin_is_pipe) { err = "usage: wsm sim type TEXT   (or pipe the text in: wsm sim type < file)\n"; return false; }
            p.read_stdin = true;
        } else if (pos.size() > 1) {
            err = "wsm sim type: quote the text as one argument\n";
            return false;
        } else if (has_stdin_flag) {
            p.read_stdin = true;
        }
    } else if (pos.size() > 0) {
        err = "wsm sim " + cmd + ": unexpected " + pos[0] + "\n";
        return false;
    }

    p.args.assign(a.begin(), a.end());
    if (cmd == "screenshot") {
        // The picture comes back as base64 and is written on Windows; --out is a Windows path.
        p.kind = Kind::Screenshot;
        std::vector<std::string> keep{"screenshot", "--base64"};
        for (size_t i = 1; i < a.size(); ++i) {
            if ((a[i] == "--out" || a[i] == "-o") && i + 1 < a.size()) { p.out_file = a[++i]; continue; }
            if (a[i] == "--base64") continue;
            keep.push_back(a[i]);
        }
        p.args = keep;
    }
    if (p.read_stdin) {
        bool has = false;
        for (const auto& x : p.args) if (x == "--stdin") has = true;
        if (!has) p.args.push_back("--stdin");
    }
    // The log never holds typed text (it may be a password).
    if (cmd == "type") p.summary = p.read_stdin ? "type (stdin)" : "type " + std::to_string(pos.empty() ? 0 : pos[0].size()) + " bytes";
    else p.summary = macshell::join_args(p.args);
    return true;
}

// The command for the Mac's login shell: `"$HOME/bin/wsmg" sim ARGS`.
inline std::string remote_command(const std::vector<std::string>& args) {
    return "\"$HOME/bin/wsmg\" sim " + macshell::join_args(args);
}

// fps --method mirror --scroll: the scroll prints kScrollReadyLine (--ready) as its first fling goes out, and the
// sampling starts then, not after a guessed lead (ssh, simctl and finding the window take seconds). It flings back
// and forth (--bounce) for two seconds more than the sampling, so the list never runs out and never stops early: the
// Mac sends the flings in requests of up to 5 s that its agent fills (no round trip between flings).
constexpr const char* kScrollReadyLine = "wsm-sim: scrolling";   // = WSM_SIM_READY_LINE (src/wsm-guest-agent/common/wsm_sim.h)
constexpr int kScrollReadyWaitMs = 60000;                         // for the scroll to begin
inline bool is_scroll_ready_line(std::string l) {
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    return l == kScrollReadyLine;
}
inline std::vector<std::string> scroll_args(const Plan& p) {
    const int secs = std::min(300, p.seconds + 2);
    std::vector<std::string> v{"scroll", p.scroll, "--seconds", std::to_string(secs), "--bounce", "--ready", "--ms", "250", "--pause", "100"};
    if (!p.device.empty()) { v.push_back("--device"); v.push_back(p.device); }
    return v;
}

// ---------------------------------------------------------------- fps

struct Sample {
    double t_ms = 0;           // when it was taken (any clock, ms)
    uint64_t frames = 0;       // frames_rendered
    uint64_t uploads = 0;
};

// GET /api/desktop: is the mirror open, and its counters. False when the body is not that document.
inline bool parse_desktop(const std::string& body, bool& active, Sample& s) {
    mj::Value v;
    if (!mj::parse(body, v) || !v.is_obj()) return false;
    // POST answers wrap it as {"ok":..,"state":{...}}; GET is the state itself.
    const mj::Value* st = v.get("state") && v.get("state")->is_obj() ? v.get("state") : &v;
    const double f = st->num("frames_rendered", -1), u = st->num("uploads", -1);
    if (f < 0 || u < 0) return false;
    active = st->boolean("active", false);
    s.frames = static_cast<uint64_t>(f);
    s.uploads = static_cast<uint64_t>(u);
    return true;
}

// An interval is "moving" when the mirror rendered at least this many frames per second in it: a blinking text
// cursor (about 2 frames a second) is idle, any animation or scroll is not.
constexpr double kMovingFps = 8.0;

struct FpsStats {
    bool ok = false;
    std::string error;
    double seconds = 0;              // sampled time
    uint64_t frames = 0, uploads = 0;
    double fps = 0, uploads_per_s = 0;
    double moving_seconds = 0, moving_fps = 0, min_moving_fps = 0, max_fps = 0;
    double idle_seconds = 0, idle_fraction = 0;
    int intervals = 0, moving_intervals = 0;
    std::string state;               // "idle", "moving" (>= 80% of the time) or "mixed"
};

inline FpsStats fps_stats(const std::vector<Sample>& s) {
    FpsStats r;
    if (s.size() < 2) { r.error = "too few samples"; return r; }
    bool first_moving = true;
    for (size_t i = 1; i < s.size(); ++i) {
        const double dt = (s[i].t_ms - s[i - 1].t_ms) / 1000.0;
        // A counter that went back: the mirror was reopened; that interval says nothing.
        if (dt <= 0 || s[i].frames < s[i - 1].frames || s[i].uploads < s[i - 1].uploads) continue;
        const uint64_t df = s[i].frames - s[i - 1].frames, du = s[i].uploads - s[i - 1].uploads;
        const double f = static_cast<double>(df) / dt;
        r.seconds += dt;
        r.frames += df;
        r.uploads += du;
        r.intervals++;
        if (f > r.max_fps) r.max_fps = f;
        if (f >= kMovingFps) {
            r.moving_intervals++;
            r.moving_seconds += dt;
            if (first_moving || f < r.min_moving_fps) r.min_moving_fps = f;
            first_moving = false;
        } else {
            r.idle_seconds += dt;
        }
    }
    if (r.intervals == 0 || r.seconds <= 0) { r.error = "the counters went back in every interval (was the desktop mirror reopened?)"; return r; }
    r.fps = static_cast<double>(r.frames) / r.seconds;
    r.uploads_per_s = static_cast<double>(r.uploads) / r.seconds;
    r.idle_fraction = r.idle_seconds / r.seconds;
    if (r.moving_seconds > 0) {
        uint64_t mf = 0;
        for (size_t i = 1; i < s.size(); ++i) {
            const double dt = (s[i].t_ms - s[i - 1].t_ms) / 1000.0;
            if (dt <= 0 || s[i].frames < s[i - 1].frames || s[i].uploads < s[i - 1].uploads) continue;
            const uint64_t df = s[i].frames - s[i - 1].frames;
            if (static_cast<double>(df) / dt >= kMovingFps) mf += df;
        }
        r.moving_fps = static_cast<double>(mf) / r.moving_seconds;
    }
    r.state = r.moving_intervals == 0 ? "idle" : r.moving_seconds >= 0.8 * r.seconds ? "moving" : "mixed";
    r.ok = true;
    return r;
}

inline std::string fmt(double v, int decimals = 1) {
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", decimals, v);
    return b;
}

inline std::string fps_text(const FpsStats& r) {
    std::string o = "method: WSM's desktop mirror on Windows (frames rendered of the Mac's screen, GET /api/desktop); "
                    "not the Simulator window (that is the default, --method window)\n";
    o += "fps " + fmt(r.fps) + " over " + fmt(r.seconds) + " s (" + std::to_string(r.frames) + " frames; uploads " +
                    fmt(r.uploads_per_s) + "/s)\n";
    if (r.moving_intervals)
        o += "moving " + fmt(r.moving_seconds) + " s (" + fmt(100.0 * (1.0 - r.idle_fraction), 0) + "%): " + fmt(r.moving_fps) +
             " fps (min " + fmt(r.min_moving_fps) + ", max " + fmt(r.max_fps) + ")\n";
    else
        o += "moving 0 s: the picture did not change (scroll or animate something, or use --scroll down)\n";
    o += "idle " + fmt(r.idle_seconds) + " s (" + fmt(100.0 * r.idle_fraction, 0) + "%)\n";
    o += "state: " + r.state + "\n";
    return o;
}

inline std::string fps_json(const FpsStats& r, int interval_ms) {
    return "{\"method\":\"mirror\",\"seconds\":" + fmt(r.seconds, 3) + ",\"interval_ms\":" + std::to_string(interval_ms) + ",\"frames\":" + std::to_string(r.frames) +
           ",\"fps\":" + fmt(r.fps, 2) + ",\"uploads\":" + std::to_string(r.uploads) + ",\"uploads_per_s\":" + fmt(r.uploads_per_s, 2) +
           ",\"moving_seconds\":" + fmt(r.moving_seconds, 3) + ",\"moving_fps\":" + fmt(r.moving_fps, 2) + ",\"min_moving_fps\":" +
           fmt(r.min_moving_fps, 2) + ",\"max_fps\":" + fmt(r.max_fps, 2) + ",\"idle_seconds\":" + fmt(r.idle_seconds, 3) +
           ",\"idle_fraction\":" + fmt(r.idle_fraction, 3) + ",\"state\":" + mj::quote(r.state) + "}";
}

}  // namespace wsm::runtime::simcli
