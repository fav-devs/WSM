#pragma once
// A second Mac display (docs/second-display.md): the pure logic, no OS calls, unit tested by wsm_second_display_tests.
// reims-graphics-pci takes displays=N; head 0 is the existing VNC reader + Desktop window, head 1 gets its own
// VNC display (QEMU `-vnc ...,display=gfx,head=1`), its own Desktop window on another monitor and its own pointer mapping.
// Off by default; the QEMU arguments change only at the next VM start (never applied to a running VM).
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"

namespace wsm::runtime::sd {

inline constexpr int kVncPortHead1 = 5916;        // -vnc 127.0.0.1:16
inline constexpr int kMinDim = 640, kMaxDim = 8192;

struct Settings {
    bool enabled = false;
    int monitor = -1;           // -1: pick automatically; else the 0-based Windows monitor index for head 1
    int width = 0, height = 0;  // 0: same as head 0
    bool operator==(const Settings&) const = default;
};

inline int clamp_dim(int v) { return v <= 0 ? 0 : std::clamp(v, kMinDim, kMaxDim); }

inline std::string to_json(const Settings& s) {
    return std::string("{\"enabled\":") + (s.enabled ? "true" : "false") + ",\"monitor\":" + std::to_string(s.monitor) +
           ",\"width\":" + std::to_string(s.width) + ",\"height\":" + std::to_string(s.height) + "}";
}
inline bool from_json(const std::string& text, const Settings& base, Settings& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    Settings s = base;
    s.enabled = v.boolean("enabled", s.enabled);
    s.monitor = static_cast<int>(std::clamp(v.num("monitor", s.monitor), -1.0, 15.0));
    s.width = clamp_dim(static_cast<int>(v.num("width", s.width)));
    s.height = clamp_dim(static_cast<int>(v.num("height", s.height)));
    if ((s.width == 0) != (s.height == 0)) s.width = s.height = 0;      // both or neither
    out = s;
    return true;
}

// QEMU arguments appended to the VM's extra args when enabled; empty when disabled. reims-ctl already creates the
// device with displays=4,connected=1 (docs/step-b-canvas-display.md section 1), and a `-global ...displays=2` was
// shadowed by that device line, so only the VNC server for head 1 is added.
inline std::string extra_args(const Settings& s) {
    if (!s.enabled) return {};
    return "-vnc 127.0.0.1:16,display=gfx,head=1";
}
// vm.toml already carries the second head (the check runtime_host does before rewriting extra args).
inline bool args_present(const std::string& all_extra_args) { return all_extra_args.find("head=1") != std::string::npos; }
inline bool args_need_update(const std::string& all_extra_args, const Settings& s) { return args_present(all_extra_args) != s.enabled; }

// ---------------------------------------------------------------- monitors

struct Rect { int x = 0, y = 0, w = 0, h = 0; bool primary = false; };

// Which Windows monitor shows head 1. The head-0 window's monitor is excluded; an explicit choice wins if valid;
// otherwise the monitor to the right of head 0's, else the first other one. -1: only one monitor (open windowed).
inline int pick_monitor(const std::vector<Rect>& monitors, int head0_monitor, int wanted) {
    const int n = static_cast<int>(monitors.size());
    if (n < 2) return -1;
    if (wanted >= 0 && wanted < n && wanted != head0_monitor) return wanted;
    int best = -1;
    if (head0_monitor >= 0 && head0_monitor < n) {
        const Rect& a = monitors[static_cast<size_t>(head0_monitor)];
        for (int i = 0; i < n; ++i) {
            if (i == head0_monitor) continue;
            if (monitors[static_cast<size_t>(i)].x >= a.x + a.w - 1 && (best < 0 || monitors[static_cast<size_t>(i)].x < monitors[static_cast<size_t>(best)].x)) best = i;
        }
        if (best >= 0) return best;
    }
    for (int i = 0; i < n; ++i) if (i != head0_monitor) return i;
    return -1;
}

// ---------------------------------------------------------------- pointer routing

// The guest arranges head 1 to the right of head 0, tops aligned (the arrangement we set after boot).
struct Heads { int w0 = 1920, h0 = 1080, w1 = 1920, h1 = 1080; };

inline int total_width(const Heads& h) { return h.w0 + h.w1; }
inline int total_height(const Heads& h) { return std::max(h.h0, h.h1); }

struct Pointer { int head = 0; int x = 0, y = 0; };     // head-local pixels

// Guest global desktop point -> which head and where inside it. Points left of 0 or beyond the total clamp to the edge.
inline Pointer head_at_global(const Heads& h, int gx, int gy) {
    gx = std::clamp(gx, 0, total_width(h) - 1);
    if (gx < h.w0) return {0, gx, std::clamp(gy, 0, h.h0 - 1)};
    return {1, gx - h.w0, std::clamp(gy, 0, h.h1 - 1)};
}
inline void to_global(const Heads& h, const Pointer& p, int& gx, int& gy) {
    gx = (p.head == 0 ? 0 : h.w0) + std::clamp(p.x, 0, (p.head == 0 ? h.w0 : h.w1) - 1);
    gy = std::clamp(p.y, 0, (p.head == 0 ? h.h0 : h.h1) - 1);
}

// QMP absolute axis range.
inline constexpr int kAbsMax = 0x7FFF;
struct Abs { int head = 0; int x = 0, y = 0; };

// Strategy "per-head": input-send-event with head=N, axes normalised to that head only.
inline Abs abs_per_head(const Heads& h, const Pointer& p) {
    const int w = p.head == 0 ? h.w0 : h.w1, ht = p.head == 0 ? h.h0 : h.h1;
    auto n = [](int v, int size) { return size <= 1 ? 0 : static_cast<int>(static_cast<int64_t>(std::clamp(v, 0, size - 1)) * kAbsMax / (size - 1)); };
    return {p.head, n(p.x, w), n(p.y, ht)};
}
// Strategy "global": always head 0, axes normalised over the union rectangle (what a single tablet spanning
// both displays would report). Y is scaled by the taller head.
inline Abs abs_global(const Heads& h, const Pointer& p) {
    int gx, gy; to_global(h, p, gx, gy);
    auto n = [](int v, int size) { return size <= 1 ? 0 : static_cast<int>(static_cast<int64_t>(std::clamp(v, 0, size - 1)) * kAbsMax / (size - 1)); };
    return {0, n(gx, total_width(h)), n(gy, total_height(h))};
}

// Window (client rect of the head's Desktop window, scaled by `scale` guest px per window px) -> head-local pixel.
inline Pointer window_to_head(int head, int wx, int wy, int client_w, int client_h, const Heads& h) {
    const int w = head == 0 ? h.w0 : h.w1, ht = head == 0 ? h.h0 : h.h1;
    auto m = [](int v, int from, int to) { return from <= 1 ? 0 : static_cast<int>(static_cast<int64_t>(std::clamp(v, 0, from - 1)) * (to - 1) / (from - 1)); };
    return {head, m(wx, client_w, w), m(wy, client_h, ht)};
}

// ---------------------------------------------------------------- resolution per head

struct HeadSize { int w = 0, h = 0; };
// Head 0 keeps vm.toml's resolution (display.resolution). Head 1 follows `s` or head 0's size.
inline Heads heads_for(const Settings& s, int head0_w, int head0_h) {
    Heads h; h.w0 = head0_w; h.h0 = head0_h;
    h.w1 = s.width > 0 ? s.width : head0_w; h.h1 = s.height > 0 ? s.height : head0_h;
    return h;
}

}  // namespace wsm::runtime::sd
