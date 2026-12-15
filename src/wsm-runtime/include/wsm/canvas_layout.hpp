#pragma once
// Step B "canvas display" (docs/step-b-canvas-display.md, docs/canvas-display.md): the pure geometry, no OS calls.
// Unit tested by tests/wsm_canvas_tests.cpp (clang++/g++ -std=c++20 on Linux, CMake on Windows).
//
// The Mac arranges the windows WSM streams on a hidden second display (head 1, "the canvas"), side by side so none
// overlaps another; the host reads head 1's framebuffer and crops each window by its geometry. This header holds:
//   - rectangles, displays (as the helper's DISPLAYS reply gives them) and which display a point is on;
//   - the canvas area (display 1 below its menu bar) and the clamps macOS applies to an Accessibility placement;
//   - the crop of a window out of a head's framebuffer (rejects a frame whose size does not match the display);
//   - the absolute pointer value over the display the guest cursor is on (the usb-tablet maps 0..32767 over it);
//   - which windows go to the canvas and which stay on display 0 with the existing winshot / crop path;
//   - the layout engine: stable, non-overlapping placement with a gap, everything inside the canvas.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wsm::runtime::canvas {

// ---------------------------------------------------------------- rectangles

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    int right() const { return x + w; }      // exclusive
    int bottom() const { return y + h; }     // exclusive
    bool empty() const { return w <= 0 || h <= 0; }
    bool operator==(const Rect&) const = default;
};

inline bool contains(const Rect& outer, const Rect& in) {
    return !in.empty() && in.x >= outer.x && in.y >= outer.y && in.right() <= outer.right() && in.bottom() <= outer.bottom();
}
inline bool contains_point(const Rect& r, int px, int py) { return px >= r.x && py >= r.y && px < r.right() && py < r.bottom(); }
// a and b closer than `gap` on both axes (gap 0: they share pixels).
inline bool overlaps(const Rect& a, const Rect& b, int gap = 0) {
    if (a.empty() || b.empty()) return false;
    return a.x < b.right() + gap && b.x < a.right() + gap && a.y < b.bottom() + gap && b.y < a.bottom() + gap;
}
// Same frame within `tol` points per edge (AX and CGWindowList round differently; Terminal snaps to cells).
inline bool nearly_equal(const Rect& a, const Rect& b, int tol = 1) {
    return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.w - b.w) <= tol && std::abs(a.h - b.h) <= tol;
}
inline bool same_origin(const Rect& a, const Rect& b, int tol = 1) { return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol; }

// ---------------------------------------------------------------- displays

// One display as the helper reports it (DISPLAYS): global CoreGraphics points, top-left origin.
struct Display {
    uint32_t id = 0;
    Rect bounds;
    double scale = 1.0;      // framebuffer pixels per point (1 on the vGPU today: no HiDPI modes)
    bool main = false;
    bool operator==(const Display&) const = default;
};

// Index of the display whose bounds contain the point, -1 when none does.
inline int display_of(const std::vector<Display>& ds, int gx, int gy) {
    for (size_t i = 0; i < ds.size(); ++i)
        if (contains_point(ds[i].bounds, gx, gy)) return static_cast<int>(i);
    return -1;
}
inline int main_index(const std::vector<Display>& ds) {
    for (size_t i = 0; i < ds.size(); ++i) if (ds[i].main) return static_cast<int>(i);
    return ds.empty() ? -1 : 0;
}
// The canvas: the display right of the main one with tops aligned (where macOS put display 1 after the plug), else
// the first display that is not the main one. -1 when there is only one display.
inline int canvas_index(const std::vector<Display>& ds) {
    const int m = main_index(ds);
    if (m < 0 || ds.size() < 2) return -1;
    // Reims displays are numbered main id + head (836014528 + N, measured): head 1 is the canvas wherever macOS put it. Another
    // head plugged by the multi-display Desktop mode can sit right of the main display instead (docs/multi-display.md).
    for (size_t i = 0; i < ds.size(); ++i)
        if (static_cast<int>(i) != m && ds[i].id == ds[static_cast<size_t>(m)].id + 1) return static_cast<int>(i);
    const Rect& mb = ds[static_cast<size_t>(m)].bounds;
    for (size_t i = 0; i < ds.size(); ++i)
        if (static_cast<int>(i) != m && ds[i].bounds.x == mb.right() && ds[i].bounds.y == mb.y) return static_cast<int>(i);
    for (size_t i = 0; i < ds.size(); ++i) {   // never the multi-display heads (main + 2, main + 3)
        const auto off = ds[i].id - ds[static_cast<size_t>(m)].id;
        if (static_cast<int>(i) != m && off != 2 && off != 3) return static_cast<int>(i);
    }
    return -1;
}

inline constexpr int kMenuBar = 31;      // display 1's menu bar (points): AX clamps y to it (measured: 31 on macOS 26)
inline constexpr int kGap = 48;          // between windows: covers the shadows (20-40 px at the sides, ~44 below)

// Where windows may be placed on a display: its bounds below the menu bar.
inline Rect visible_area(const Display& d, int menubar = kMenuBar) {
    return {d.bounds.x, d.bounds.y + menubar, d.bounds.w, std::max(0, d.bounds.h - menubar)};
}

// What macOS does with an Accessibility placement on that display (measured, section 2 of the step B doc): the size is
// clamped to the visible area, y to the menu bar, and the window kept inside. Asking for the clamped frame means the
// PLACED reply equals the request unless the app itself refuses a size.
inline Rect clamp_place(Rect r, const Rect& visible) {
    if (visible.empty()) return r;
    r.w = std::clamp(r.w, 1, visible.w);
    r.h = std::clamp(r.h, 1, visible.h);
    r.x = std::clamp(r.x, visible.x, visible.right() - r.w);
    r.y = std::clamp(r.y, visible.y, visible.bottom() - r.h);
    return r;
}

// ---------------------------------------------------------------- cropping

// The head's framebuffer must show the display 1:1 at its scale: a smaller guest mode on a live canvas is stretched by
// the device to the configured size (section 1 of the step B doc), and the crop would then be wrong.
inline bool frame_matches(const Display& d, int fb_w, int fb_h) {
    const long ew = std::lround(d.bounds.w * d.scale), eh = std::lround(d.bounds.h * d.scale);
    return fb_w > 0 && fb_h > 0 && std::abs(fb_w - ew) <= 1 && std::abs(fb_h - eh) <= 1;
}

struct Crop { int x = 0, y = 0, w = 0, h = 0; bool ok = false; };

// The window (global points) as a rectangle of the head's framebuffer. Not ok when the frame does not match the display
// or the window is not wholly on it (a window straddling two displays is not the canvas's).
inline Crop crop_in_frame(const Rect& win, const Display& d, int fb_w, int fb_h) {
    Crop c;
    if (!frame_matches(d, fb_w, fb_h) || !contains(d.bounds, win)) return c;
    const double s = d.scale;
    c.x = static_cast<int>(std::lround((win.x - d.bounds.x) * s));
    c.y = static_cast<int>(std::lround((win.y - d.bounds.y) * s));
    c.w = static_cast<int>(std::lround(win.w * s));
    c.h = static_cast<int>(std::lround(win.h * s));
    c.w = std::min(c.w, fb_w - c.x);
    c.h = std::min(c.h, fb_h - c.y);
    c.ok = c.x >= 0 && c.y >= 0 && c.w > 0 && c.h > 0;
    return c;
}

// ---------------------------------------------------------------- pointer

inline constexpr int kAbsMax = 32767;

// usb-tablet value for pixel `px` of a display `size` pixels (points) wide: macOS maps 0..32767 over the display the
// cursor is on, pixel = v * size / 32768 (measured: 16383 on 2560 -> 1279.9, 1900 -> 148.4). The centre of pixel px
// maps back to px.
inline int abs_value(int px, int size) {
    if (size <= 0) return 0;
    const double v = std::floor((px + 0.5) * 32768.0 / size);
    return static_cast<int>(std::clamp(v, 0.0, static_cast<double>(kAbsMax)));
}

struct AbsPoint { int display = -1; int x = 0, y = 0; };

// A global point -> the display it is on and the tablet values for it there. A point on no display is clamped onto
// the nearest display (by horizontal then vertical distance); display = -1 only without displays.
inline AbsPoint abs_for(const std::vector<Display>& ds, int gx, int gy) {
    AbsPoint a;
    if (ds.empty()) return a;
    int i = display_of(ds, gx, gy);
    if (i < 0) {
        long best = -1;
        for (size_t k = 0; k < ds.size(); ++k) {
            const Rect& b = ds[k].bounds;
            const long dx = gx < b.x ? b.x - gx : gx >= b.right() ? gx - b.right() + 1 : 0;
            const long dy = gy < b.y ? b.y - gy : gy >= b.bottom() ? gy - b.bottom() + 1 : 0;
            const long d = dx * dx + dy * dy;
            if (best < 0 || d < best) { best = d; i = static_cast<int>(k); }
        }
    }
    const Rect& b = ds[static_cast<size_t>(i)].bounds;
    a.display = i;
    a.x = abs_value(std::clamp(gx, b.x, b.right() - 1) - b.x, b.w);
    a.y = abs_value(std::clamp(gy, b.y, b.bottom() - 1) - b.y, b.h);
    return a;
}

// ---------------------------------------------------------------- classification

// What the host knows about a guest window (the reporter's W line, plus the helper's WINSTATE when asked).
struct WinFacts {
    uint32_t wid = 0, pid = 0;
    int layer = 0;
    Rect r;                          // global points (CGWindowList bounds)
    std::string owner, bundle;
    uint32_t owner_wid = 0;          // a sheet / dialog / panel of another window (window_owner.hpp)
    bool popup = false;              // shown as a menu (toolbar popup, menu bar child)
    bool host_fullscreen = false;    // in WSM's fullscreen (filled display 0 on purpose)
    // WINSTATE (guest Accessibility)
    bool state_known = false;
    bool fullscreen = false, minimized = false, modal = false;
    std::string role;                // AXSubrole: AXStandardWindow, AXDialog, AXFloatingWindow, AXSystemDialog ...
};

enum class Route { Canvas, Fallback };
struct Verdict { Route route = Route::Fallback; std::string why; };

// Processes whose windows never go to the canvas (system UI, permission prompts: they appear centred on display 0).
inline bool skipped_owner(const std::string& owner, const std::string& bundle) {
    static const char* const owners[] = {"Dock", "Window Server", "WindowManager", "Control Center", "Notification Center",
                                         "Spotlight", "loginwindow", "SystemUIServer", "UserNotificationCenter",
                                         "CoreServicesUIAgent", "SecurityAgent", "coreautha", "universalAccessAuthWarn",
                                         "talagent", "ScreenSaverEngine"};
    for (const char* o : owners) if (owner == o) return true;
    return bundle == "com.apple.dock" || bundle == "com.apple.systemuiserver" || bundle == "com.apple.controlcenter" ||
           bundle == "com.apple.notificationcenterui" || bundle == "com.apple.loginwindow";
}

// Canvas: an ordinary top-level app window (layer 0, AXStandardWindow, not fullscreen, not minimized, not modal) that
// fits the canvas. Everything else stays where macOS put it and uses the existing path: menus and popups (they open
// near their parent, on whichever display it is), sheets/dialogs/panels of another window, fullscreen windows (they
// take over the whole Space of display 1 and hide every other canvas window), windows larger than the canvas, system UI.
inline Verdict classify(const WinFacts& w, const Rect& canvas_area) {
    auto fb = [](const char* why) { return Verdict{Route::Fallback, why}; };
    if (w.layer != 0) return fb("layer is not 0 (menu, popup, panel)");
    if (w.popup) return fb("shown as a menu");
    if (w.owner_wid) return fb("belongs to another window (sheet, dialog)");
    if (w.host_fullscreen) return fb("in WSM fullscreen");
    if (skipped_owner(w.owner, w.bundle)) return fb("system window");
    if (w.r.w < 40 || w.r.h < 40) return fb("too small (chip, helper window)");
    if (w.r.w > canvas_area.w || w.r.h > canvas_area.h) return fb("larger than the canvas");
    if (!w.state_known) return fb("window state not known yet (WINSTATE)");
    if (w.fullscreen) return fb("macOS fullscreen");
    if (w.minimized) return fb("minimized");
    if (w.modal) return fb("modal");
    if (w.role != "AXStandardWindow") return fb("not a standard window");
    return {Route::Canvas, {}};
}

// ---------------------------------------------------------------- layout

struct Item { uint32_t wid = 0; int w = 0, h = 0; };
struct Layout {
    std::map<uint32_t, Rect> slots;      // window -> its frame on the canvas (global points)
    std::vector<uint32_t> unplaced;      // did not fit: they stay on display 0 (fallback path)
};

namespace detail {
inline bool free_at(const Rect& r, const Rect& area, int gap, const std::vector<Rect>& taken) {
    if (!contains(area, r)) return false;
    for (const Rect& t : taken) if (overlaps(r, t, gap)) return false;
    return true;
}
}  // namespace detail

// Places `items` (in priority order: the first ones keep their slots first) inside `area`, `gap` points apart.
//   - stable: a window keeps its current frame (`current`: its position on the canvas now, with the size it had in its
//     slot) while that frame, at the item's size, is inside the area and clear of the windows kept before it; windows
//     whose size changed are considered after the unchanged ones;
//   - the others (new, grown into a neighbour, moved out) take the free spot nearest the top, then the left
//     (candidate corners next to the windows already placed: a skyline-style first fit);
//   - never overlapping, always inside; what does not fit is returned in `unplaced`.
// n is small (tens of windows): O(n^3) candidate checks are fine.
inline Layout layout(const Rect& area, int gap, const std::vector<Item>& items, const std::map<uint32_t, Rect>& current) {
    Layout out;
    std::vector<Rect> taken;
    std::vector<const Item*> later, resized;
    // Windows at their current size keep their places first; a window whose size changed (its `current` rect has the
    // old size) keeps its place only if it still fits after them: the one that grew moves, not its neighbour.
    auto keep = [&](const Item& it) {
        auto c = current.find(it.wid);
        if (c == current.end()) return false;
        const Rect r{c->second.x, c->second.y, it.w, it.h};
        if (!detail::free_at(r, area, gap, taken)) return false;
        out.slots[it.wid] = r;
        taken.push_back(r);
        return true;
    };
    for (const Item& it : items) {
        if (it.w <= 0 || it.h <= 0 || it.w > area.w || it.h > area.h) { out.unplaced.push_back(it.wid); continue; }
        auto c = current.find(it.wid);
        if (c != current.end() && (c->second.w != it.w || c->second.h != it.h)) { resized.push_back(&it); continue; }
        if (!keep(it)) later.push_back(&it);
    }
    for (const Item* it : resized) if (!keep(*it)) later.push_back(it);
    // Keep the caller's order among the windows to place (resized ones were appended after the others).
    std::stable_sort(later.begin(), later.end(), [](const Item* a, const Item* b) { return a < b; });
    // Twice: a window that did not fit may fit beside one placed after it (its corners are new candidates).
    std::vector<const Item*> left;
    for (int pass = 0; pass < 2; ++pass) {
      left.clear();
      for (const Item* it : later) {
        std::vector<std::pair<int, int>> cand{{area.x, area.y}};
        for (const Rect& t : taken) {
            cand.push_back({t.right() + gap, t.y});
            cand.push_back({t.x, t.bottom() + gap});
            cand.push_back({area.x, t.bottom() + gap});
            cand.push_back({t.right() + gap, area.y});
        }
        bool found = false;
        Rect best;
        for (const auto& [cx, cy] : cand) {
            const Rect r{cx, cy, it->w, it->h};
            if (!detail::free_at(r, area, gap, taken)) continue;
            if (!found || r.y < best.y || (r.y == best.y && r.x < best.x)) { best = r; found = true; }
        }
        if (!found) { left.push_back(it); continue; }
        out.slots[it->wid] = best;
        taken.push_back(best);
      }
      later.swap(left);
    }
    for (const Item* it : later) out.unplaced.push_back(it->wid);
    return out;
}

// No two slots overlap (with the gap) and all are inside the area: the invariant the tests check.
inline bool layout_valid(const Layout& l, const Rect& area, int gap) {
    std::vector<Rect> rs;
    for (const auto& [wid, r] : l.slots) {
        if (!contains(area, r)) return false;
        for (const Rect& o : rs) if (overlaps(r, o, gap)) return false;
        rs.push_back(r);
    }
    return true;
}

}  // namespace wsm::runtime::canvas
