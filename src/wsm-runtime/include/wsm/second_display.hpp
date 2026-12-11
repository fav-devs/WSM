#pragma once
// Real extra Mac displays for Desktop mode (docs/multi-display.md): the pure logic, no OS calls, unit tested by
// wsm_second_display_tests. Restored from the "second Mac display" feature (docs/second-display.md) and rebuilt for N monitors.
//
// Head plan of reims-graphics-pci (always created with displays=4,connected=1 by reims-ctl):
//   head 0   the main screen        VNC :15 (-vnc 127.0.0.1:15,display=gfx)
//   head 1   the canvas of window mode (canvas_state.hpp)       VNC :16 (head=1)
//   head 2   extra display 1 (Windows monitor 2 of 3)           VNC :17 (head=2)
//   head 3   extra display 2 (Windows monitor 3 of 3)           VNC :18 (head=3)
// The VNC servers of heads 2 and 3 exist only when the setting wants them, and only from the next VM start (like the canvas).
// The sizes of all four heads are one device property, `resolution=W0xH0,W1xH1,W2xH2,W3xH3`, fixed at VM start.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "wsm/canvas_state.hpp"
#include "wsm/guest_display.hpp"
#include "wsm/mini_json.hpp"

namespace wsm::runtime::sd {

inline constexpr int kFirstHead = 2;              // head 2 = extra display 1
inline constexpr int kMaxExtra = 2;               // heads 2 and 3: exactly what the device has left
inline constexpr int kHeads = 4;                  // displays= of the device
inline constexpr int kMinDim = 640, kMaxDim = 8192;
inline int vnc_port(int head) { return 5915 + head; }                 // -vnc 127.0.0.1:(port-5900)
inline int head_of_extra(int i) { return kFirstHead + i; }            // extra display 0 -> head 2

enum class Mode { Off, Auto, On };
inline const char* mode_name(Mode m) { return m == Mode::On ? "on" : m == Mode::Auto ? "auto" : "off"; }
inline bool parse_mode(const std::string& s, Mode& m) {
    if (s == "off") m = Mode::Off; else if (s == "auto") m = Mode::Auto; else if (s == "on") m = Mode::On; else return false;
    return true;
}

struct Extra {
    int monitor = -1;           // Windows monitor index (EnumDisplayMonitors order); -1 = the next free one in index order
    int width = 0, height = 0;  // pixels of this Mac display; 0 = match the Windows monitor it is shown on
    bool operator==(const Extra&) const = default;
};
struct Settings {
    Mode mode = Mode::Off;
    int count = 1;              // 1..2 extra displays (more would need more heads than the device has)
    int main_monitor = 0;       // Windows monitor for head 0 (index order: monitor 0 = head 0, then heads 2, 3 on the next ones); -1 = where Desktop mode opens
    Extra extra[kMaxExtra];
    bool enabled() const { return mode != Mode::Off; }
    bool operator==(const Settings&) const = default;
};

inline int clamp_dim(int v) { return v <= 0 ? 0 : std::clamp(v, kMinDim, kMaxDim); }

inline std::string to_json(const Settings& s) {
    std::string j = std::string("{\"mode\":\"") + mode_name(s.mode) + "\",\"count\":" + std::to_string(s.count) +
                    ",\"main_monitor\":" + std::to_string(s.main_monitor) + ",\"displays\":[";
    for (int i = 0; i < kMaxExtra; ++i)
        j += std::string(i ? "," : "") + "{\"monitor\":" + std::to_string(s.extra[i].monitor) + ",\"width\":" + std::to_string(s.extra[i].width) +
             ",\"height\":" + std::to_string(s.extra[i].height) + "}";
    return j + "]}";
}

// Any subset of the fields. The old {"enabled":true} of the first version still works (true = auto). A size needs both
// numbers, else it is dropped (0x0 = the monitor's own size). `err` says what was wrong.
inline bool from_json(const std::string& text, const Settings& base, Settings& out, std::string* err = nullptr) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return fail("body must be a JSON object");
    Settings s = base;
    if (const mj::Value* m = v.get("mode")) {
        if (m->t == mj::Value::T::Bool) s.mode = m->b ? Mode::Auto : Mode::Off;
        else if (!m->is_str() || !parse_mode(m->s, s.mode)) return fail("mode must be off, auto or on");
    } else if (const mj::Value* e = v.get("enabled"); e && e->t == mj::Value::T::Bool) s.mode = e->b ? Mode::Auto : Mode::Off;
    if (v.get("count")) s.count = static_cast<int>(std::clamp(v.num("count", s.count), 1.0, static_cast<double>(kMaxExtra)));
    if (v.get("main_monitor")) s.main_monitor = static_cast<int>(std::clamp(v.num("main_monitor", s.main_monitor), -1.0, 15.0));
    if (const mj::Value* d = v.get("displays")) {
        if (!d->is_arr()) return fail("displays must be an array");
        for (size_t i = 0; i < d->a.size() && i < static_cast<size_t>(kMaxExtra); ++i) {
            const mj::Value& e = d->a[i];
            if (!e.is_obj()) return fail("displays[] entries must be objects");
            Extra& x = s.extra[i];
            x.monitor = static_cast<int>(std::clamp(e.num("monitor", x.monitor), -1.0, 15.0));
            x.width = clamp_dim(static_cast<int>(e.num("width", x.width)));
            x.height = clamp_dim(static_cast<int>(e.num("height", x.height)));
            if ((x.width == 0) != (x.height == 0)) x.width = x.height = 0;
        }
    }
    out = s;
    return true;
}

// ---------------------------------------------------------------- Windows monitors -> heads

struct Rect { int x = 0, y = 0, w = 0, h = 0; bool primary = false; };

struct Assignment {
    int main = -1;                      // Windows monitor of head 0
    std::vector<int> monitors;          // Windows monitor of extra display 0, 1 (heads 2, 3); fewer than count when monitors run out
};
// head 0: the settings' main_monitor, else `opened_on` (the monitor the Desktop window opens on), else the primary one.
// Extra displays: their own monitor when valid and free, else the lowest free index. With one monitor: no extras.
inline Assignment assign(const std::vector<Rect>& mons, int opened_on, const Settings& s) {
    Assignment a;
    const int n = static_cast<int>(mons.size());
    if (n == 0) return a;
    auto ok = [&](int i) { return i >= 0 && i < n; };
    a.main = ok(s.main_monitor) ? s.main_monitor : ok(opened_on) ? opened_on : 0;
    if (!ok(s.main_monitor) && !ok(opened_on))
        for (int i = 0; i < n; ++i) if (mons[static_cast<size_t>(i)].primary) { a.main = i; break; }
    std::vector<bool> used(static_cast<size_t>(n), false);
    used[static_cast<size_t>(a.main)] = true;
    const int want = std::clamp(s.count, 1, kMaxExtra);
    std::vector<int> pick(static_cast<size_t>(want), -1);
    for (int i = 0; i < want; ++i) {                      // explicit choices first, so an automatic one never takes them
        const int m = s.extra[i].monitor;
        if (ok(m) && !used[static_cast<size_t>(m)]) { pick[static_cast<size_t>(i)] = m; used[static_cast<size_t>(m)] = true; }
    }
    for (int i = 0; i < want; ++i) {
        if (pick[static_cast<size_t>(i)] < 0)
            for (int m = 0; m < n; ++m) if (!used[static_cast<size_t>(m)]) { pick[static_cast<size_t>(i)] = m; used[static_cast<size_t>(m)] = true; break; }
        if (pick[static_cast<size_t>(i)] >= 0) a.monitors.push_back(pick[static_cast<size_t>(i)]);
        else break;
    }
    return a;
}

// ---------------------------------------------------------------- sizes and QEMU arguments

struct Size { int w = 0, h = 0; };
// The Mac display for extra display i: the settings' size, else what the Mac-display rule (Settings > Mac display, "auto")
// gives for the Windows monitor it is shown on, else `fallback`.
inline Size size_for(const Settings& s, int i, int monitor, const std::vector<gd::Monitor>& mons, Size fallback) {
    if (s.extra[i].width > 0 && s.extra[i].height > 0) return {gd::fit_dim(s.extra[i].width, kMinDim), gd::fit_dim(s.extra[i].height, kMinDim)};
    if (monitor >= 0 && monitor < static_cast<int>(mons.size())) {
        const gd::Choice c = gd::resolve(gd::Settings{}, {mons[static_cast<size_t>(monitor)]});
        if (c.width > 0 && c.height > 0) return {c.width, c.height};
    }
    return fallback;
}

// QEMU arguments appended to the VM's extra args when the setting wants them; empty when off.
inline std::string extra_args(const Settings& s) {
    if (!s.enabled()) return {};
    std::string a;
    for (int i = 0; i < std::clamp(s.count, 1, kMaxExtra); ++i) {
        const int head = head_of_extra(i);
        a += std::string(i ? " " : "") + "-vnc 127.0.0.1:" + std::to_string(vnc_port(head) - 5900) + ",display=gfx,head=" + std::to_string(head);
    }
    return a;
}
// vm.toml already carries / lacks those servers (the check runtime_host does before rewriting the extra args).
inline bool args_present(const std::string& all, int head) { return all.find("head=" + std::to_string(head)) != std::string::npos; }
inline bool args_need_update(const std::string& all, const Settings& s) {
    for (int i = 0; i < kMaxExtra; ++i) {
        const bool want = s.enabled() && i < std::clamp(s.count, 1, kMaxExtra);
        if (args_present(all, head_of_extra(i)) != want) return true;
    }
    return false;
}

// The device's one resolution property for all four heads: head 0 (the Mac display setting), head 1 (the canvas: the same
// size as head 0, as it was with the single value), heads 2 and 3. Unused heads repeat the last extra size.
inline std::string resolution_value(const gd::Choice& head0, const Size sz[kMaxExtra], int extras) {
    const Size h0{head0.width > 0 ? head0.width : gd::kDeviceW, head0.height > 0 ? head0.height : gd::kDeviceH};
    auto one = [](Size z) { return std::to_string(z.w) + "x" + std::to_string(z.h); };
    const Size e0 = sz[0], e1 = extras >= 2 ? sz[1] : sz[0];
    return one(h0) + "," + one(h0) + "," + one(e0) + "," + one(e1);
}
inline std::string resolution_arg(const std::string& value) { return "-global reims-graphics-pci.resolution=" + value; }
// What vm.toml's extra args ask for now ("" = none): the text after `reims-graphics-pci.resolution=` up to a space or quote.
inline std::string current_resolution(const std::string& all) {
    const std::string key = "reims-graphics-pci.resolution=";
    const size_t at = all.find(key);
    if (at == std::string::npos) return {};
    size_t e = at + key.size();                           // a list has commas inside the value
    while (e < all.size() && all[e] != '"' && all[e] != '\'' && all[e] != ' ' && all[e] != '\r' && all[e] != '\n') ++e;
    return all.substr(at + key.size(), e - at - key.size());
}

// ---------------------------------------------------------------- arrangement in macOS

// The Mac's arrangement that mirrors the Windows one, so the pointer crosses between screens where the screens are.
// Displays are chained flush left-to-right in the order of their Windows x; the main display stays at (0,0); vertical offsets
// follow the Windows offsets but always keep at least `overlap` points of shared edge (macOS refuses a detached display).
struct Placed { int head = 0; int x = 0, y = 0, w = 0, h = 0; };
inline std::vector<Placed> arrange(const std::vector<Rect>& mons, const Assignment& a, const Size head0, const std::vector<Size>& extra_sizes) {
    struct Item { int head; int monitor; Size sz; };
    std::vector<Item> items;
    items.push_back({0, a.main, head0});
    for (size_t i = 0; i < a.monitors.size() && i < extra_sizes.size(); ++i) items.push_back({head_of_extra(static_cast<int>(i)), a.monitors[i], extra_sizes[i]});
    auto mx = [&](const Item& it) { return mons[static_cast<size_t>(it.monitor)].x; };
    std::stable_sort(items.begin(), items.end(), [&](const Item& l, const Item& r) { return mx(l) < mx(r); });
    size_t m = 0;
    for (size_t i = 0; i < items.size(); ++i) if (items[i].head == 0) m = i;
    std::vector<Placed> out(items.size());
    const int main_y = mons[static_cast<size_t>(a.main)].y;
    constexpr int kOverlap = 120;
    out[m] = {0, 0, 0, items[m].sz.w, items[m].sz.h};
    auto vy = [&](const Item& it, const Placed& nb) {
        int y = mons[static_cast<size_t>(it.monitor)].y - main_y;
        return std::clamp(y, nb.y - it.sz.h + kOverlap, nb.y + nb.h - kOverlap);
    };
    for (size_t i = m + 1; i < items.size(); ++i) {                       // to the right of the main display
        const Placed& nb = out[i - 1];
        out[i] = {items[i].head, nb.x + nb.w, vy(items[i], nb), items[i].sz.w, items[i].sz.h};
    }
    for (size_t i = m; i-- > 0;) {                                        // to the left
        const Placed& nb = out[i + 1];
        Placed p{items[i].head, 0, vy(items[i], nb), items[i].sz.w, items[i].sz.h};
        p.x = nb.x - p.w;
        out[i] = p;
    }
    return out;
}

// ---------------------------------------------------------------- pointer routing

// The helper's DISPLAYS entry of head N: reims displays are numbered main id + head (836014528 + N measured).
inline int display_of_head(const std::vector<canvas::Display>& ds, int head) {
    const int m = canvas::main_index(ds);
    if (m < 0) return -1;
    const uint32_t want = ds[static_cast<size_t>(m)].id + static_cast<uint32_t>(head);
    for (size_t i = 0; i < ds.size(); ++i) if (ds[i].id == want) return static_cast<int>(i);
    return -1;
}
// A point of the picture of head N (tablet axes 0..32767 across the picture, what DesktopWindow reports) as a global Mac point.
inline bool global_point(const std::vector<canvas::Display>& ds, int head, int ax, int ay, int& gx, int& gy) {
    const int i = display_of_head(ds, head);
    if (i < 0) return false;
    const canvas::Rect& b = ds[static_cast<size_t>(i)].bounds;
    gx = b.x + std::clamp(static_cast<int>(static_cast<int64_t>(std::clamp(ax, 0, canvas::kAbsMax)) * b.w / 32768), 0, b.w - 1);
    gy = b.y + std::clamp(static_cast<int>(static_cast<int64_t>(std::clamp(ay, 0, canvas::kAbsMax)) * b.h / 32768), 0, b.h - 1);
    return true;
}

}  // namespace wsm::runtime::sd
