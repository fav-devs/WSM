#pragma once
// Which streamed Mac window a new one belongs to, so that on Windows it becomes an owned window: always in
// front of its parent, no taskbar button of its own, minimized and restored with it, and moved with it.
// macOS ties sheets, dialogs and panels to their window (Xcode Settings > Apple Accounts > sign in); as
// unrelated top-level Windows windows they fell behind their parent and cluttered the taskbar.
// Pure (no OS calls), tested in tests/wsm_window_owner_tests.cpp.
//
// Decided once, when the window first appears (its parent was there before it):
//   - menus, popovers and other non-app layers: never owned (they are menu windows already)
//   - a floating or modal panel (window layer 1..19: inspectors, password and sign-in panels): owned by the
//     app's normal window under its centre, else by the app's frontmost normal window
//   - a normal-layer window: owned only if it looks like a sheet or dialog of another window of the app:
//     it lies inside that window, is clearly smaller, and is centred on it horizontally. A new document
//     window (cascaded, about the same size) stays a window of its own.
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace wsm::runtime::owner {

struct Win {
    uint32_t wid = 0;
    uint32_t pid = 0;
    int layer = 0;                  // macOS window layer (0 normal, 3 floating, 8 modal panel, ...)
    int x = 0, y = 0, w = 0, h = 0; // runtime screen points
    int z = 0;                      // stacking order (higher = in front)
    bool menu = false;              // shown as a menu (toolbar popup, menu bar menu)
    uint32_t owner = 0;             // its own owner, if any
};

inline bool app_layer(int layer) { return layer >= 0 && layer < 20; }

// 0 = not owned.
inline uint32_t pick(const Win& c, const std::vector<Win>& others) {
    if (!app_layer(c.layer) || c.menu || c.w <= 0 || c.h <= 0) return 0;
    const int cx = c.x + c.w / 2, cy = c.y + c.h / 2;
    const long long carea = 1ll * c.w * c.h;
    const Win* best = nullptr;
    bool best_under = false;
    for (const Win& o : others) {
        if (o.wid == c.wid || o.pid != c.pid || o.layer != 0 || o.menu || o.owner == c.wid || o.w <= 0 || o.h <= 0) continue;
        const bool under = cx >= o.x && cx < o.x + o.w && cy >= o.y && cy < o.y + o.h;
        if (c.layer == 0) {
            constexpr int kSlack = 4;
            const bool inside = c.x >= o.x - kSlack && c.y >= o.y - kSlack && c.x + c.w <= o.x + o.w + kSlack &&
                                c.y + c.h <= o.y + o.h + kSlack;
            const bool smaller = carea * 10 <= 1ll * o.w * o.h * 7 && c.w < o.w;   // at most 70% of its area
            const int ocx = o.x + o.w / 2;
            const bool centred = std::abs(cx - ocx) <= (o.w / 10 > 24 ? o.w / 10 : 24);
            if (!(inside && smaller && centred)) continue;
            if (!best || o.z > best->z) best = &o;     // nested: the frontmost (innermost) one
        } else {
            // Panels: the window under its centre wins over the frontmost one elsewhere.
            if (!best || (under && !best_under) || (under == best_under && o.z > best->z)) { best = &o; best_under = under; }
        }
    }
    return best ? best->wid : 0;
}

// An owned window that blocks its owner, as on the Mac: a sheet or dialog (normal layer) or a modal panel
// (layer 8, kCGModalPanelWindowLevel). Floating panels and utility windows (inspectors, palettes) do not.
// On Windows a click on the owner then flashes this window and gives it the focus.
inline bool modal(const Win& c, uint32_t owner_wid) {
    return owner_wid != 0 && !c.menu && (c.layer == 0 || c.layer == 8);
}

// A window that appeared without an owner is looked at again for this long: a sheet's window can be
// reported a list before its parent (windows are listed by id, not by age).
constexpr int64_t kLateOwnerMs = 3000;

} // namespace wsm::runtime::owner
