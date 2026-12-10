#include "wsm/window_sync.hpp"
#include <iostream>

#define CHECK(x) do { if (!(x)) { std::cerr << "window_sync test failed at " << __LINE__ << ": " #x "\n"; return 1; } } while (0)
using namespace wsm::sync;

// A fake Mac window: an edge drag moves the edge to where the pointer was released, but never
// below `min` or above `max` size (the app's limits) and never off the screen.
struct FakeMac {
    Rect r; int min_w = 0, min_h = 0, max_w = 100000, max_h = 100000; int sw = 1920, sh = 1080;
    double accuracy = 1.0;   // fraction of the requested distance that really happens
    void drag(const EdgeMove& m) {
        const int d = static_cast<int>((m.to - m.from) * accuracy);
        int l = r.x, t = r.y, rr = r.right(), b = r.bottom();
        switch (m.edge) { case Edge::Left: l += d; break; case Edge::Top: t += d; break; case Edge::Right: rr += d; break; case Edge::Bottom: b += d; break; }
        l = std::max(l, 0); t = std::max(t, 0); rr = std::min(rr, sw); b = std::min(b, sh);
        int w = std::clamp(rr - l, min_w, max_w), h = std::clamp(b - t, min_h, max_h);
        if (m.edge == Edge::Left) l = rr - w; else rr = l + w;   // the opposite edge stays
        if (m.edge == Edge::Top) t = b - h; else b = t + h;
        r = {l, t, w, h};
    }
};
static Rect run(FakeMac& mac, Rect target, SizeLimits* lim = nullptr, int* rounds = nullptr, int max_rounds = 10) {
    EdgePlanner p(target, 2, max_rounds);
    while (auto m = p.next(mac.r)) mac.drag(*m);
    if (lim) p.learn_limits(mac.r, *lim);
    if (rounds) *rounds = p.rounds();
    return mac.r;
}


// ---- regression: the Windows <-> Mac size negotiation against a fake Mac that clamps and rounds
// (the "magnify / maximize, then back to normal size keeps jittering" bug of window mode).
struct FakeGuest {
    int max_w = 1920, max_h = 1050;   // the Mac screen below the menu bar
    int min_w = 400, min_h = 300;
    int step = 8;                     // the app sizes in steps (a terminal's cells, rounding)
    int latency_ms = 150;             // PLACE -> the window list reports the new frame
    int w = 1200, h = 800;
    int64_t due = -1; int want_w = 0, want_h = 0;
    void ask(int aw, int ah, int64_t now) { want_w = aw; want_h = ah; due = now + latency_ms; }
    void tick(int64_t now) {
        if (due < 0 || now < due) return;
        due = -1;
        w = std::clamp(want_w, min_w, max_w) / step * step;
        h = std::clamp(want_h, min_h, max_h) / step * step;
    }
};
struct FakeWindows {
    float k = 1.25f;                  // Windows display scale: sizes go through pixels and back
    int w = 1200, h = 800;            // client, runtime points
    bool zoomed = false;
    int64_t sized_ms = -100000;
    bool letterbox = false;
    int resizes = 0;                  // times the Windows window was resized to follow the Mac
    int px(int pt) const { return static_cast<int>(std::lround(pt * k)); }
    int pt(int p) const { return static_cast<int>(std::lround(p / k)); }
};
// Runs `ms` of 50 ms window-list ticks; returns the number of asks sent to the Mac.
static int negotiate(SizeSync& sync, FakeGuest& mac, FakeWindows& win, int64_t& t, int64_t ms) {
    int asks = 0;
    for (const int64_t end = t + ms; t < end; t += 50) {
        mac.tick(t);
        MacReport r;
        r.mac_w = mac.w; r.mac_h = mac.h; r.win_w = win.w; r.win_h = win.h;
        r.zoomed = win.zoomed; r.now_ms = t; r.windows_size_ms = win.sized_ms;
        const auto o = reconcile_mac_report(sync, r, win.letterbox);
        win.letterbox = o.letterbox;
        if (o.ask_mac) { mac.ask(o.ask_w, o.ask_h, t); ++asks; }
        if (o.apply_windows) { win.w = win.pt(win.px(mac.w)); win.h = win.pt(win.px(mac.h)); ++win.resizes; }
    }
    return asks;
}
// The user (or Snap, Maximize, Magnifier's docking) gives the Windows window a size: WM_SIZE.
static int user_sizes(SizeSync& sync, FakeGuest& mac, FakeWindows& win, int64_t t, int w, int h, bool zoomed) {
    win.w = w; win.h = h; win.zoomed = zoomed; win.sized_ms = t;
    const auto d = sync.windows_changed(w, h, t, mac.w, mac.h);
    if (d.act) mac.ask(d.w, d.h, t);
    return d.act ? 1 : 0;
}

int main() {
    // --- size reconciliation
    int w = 0, h = 0;
    SizeLimits lim; lim.min_w = 400; lim.min_h = 300; lim.max_w = 1600; lim.max_h = 900;
    reconcile_size(2560, 1440, lim, 1920, 1050, w, h); CHECK(w == 1600 && h == 900);
    reconcile_size(100, 100, lim, 1920, 1050, w, h); CHECK(w == 400 && h == 300);
    reconcile_size(1200, 800, SizeLimits{}, 1920, 1050, w, h); CHECK(w == 1200 && h == 800);
    reconcile_size(3000, 2000, SizeLimits{}, 1920, 1050, w, h); CHECK(w == 1920 && h == 1050);
    CHECK(sizes_match(1000, 700, 1002, 698) && !sizes_match(1000, 700, 1010, 700));

    // --- edge planner converges, one edge per round, growing edges first
    {
        FakeMac mac{{268, 31, 1384, 1049}};
        EdgePlanner p({0, 31, 1920, 1049});
        auto m = p.next(mac.r); CHECK(m && m->edge == Edge::Left && m->from == 268 && m->to == 0);
    }
    {   // the real bug: window 1235x940 at the top-left must fill 1920x1050 below the menu bar
        FakeMac mac{{0, 31, 1235, 940}}; int rounds = 0;
        Rect r = run(mac, {0, 31, 1920, 1049}, nullptr, &rounds);
        CHECK(r == (Rect{0, 31, 1920, 1049}) && rounds <= 4);
    }
    {   // inaccurate drags (animation, partial moves) are corrected by later rounds
        FakeMac mac{{300, 200, 800, 600}}; mac.accuracy = 0.7;
        Rect r = run(mac, {0, 31, 1920, 1049}, nullptr, nullptr, 40);
        CHECK(sizes_match(r.w, r.h, 1920, 1049, 4) && std::abs(r.x) <= 2 && std::abs(r.y - 31) <= 2);
    }
    {   // shrinking back (restore from fullscreen)
        FakeMac mac{{0, 31, 1920, 1049}};
        Rect r = run(mac, {61, 50, 1235, 940});
        CHECK(r == (Rect{61, 50, 1235, 940}));
    }
    {   // nothing to do: no drag at all (no stray press on the window edge)
        EdgePlanner p({10, 10, 500, 400}); CHECK(!p.next({10, 11, 501, 399}));
    }
    // --- min/max handling: stops, learns the limit, does not loop forever
    {
        FakeMac mac{{100, 100, 1000, 700}}; mac.min_w = 640; mac.min_h = 480;
        SizeLimits learned; int rounds = 0;
        Rect r = run(mac, {100, 100, 300, 200}, &learned, &rounds);
        CHECK(r.w == 640 && r.h == 480 && rounds <= 10);
        CHECK(learned.min_w == 640 && learned.min_h == 480 && learned.max_w == INT_MAX);
        // max: a fixed-size window never grows
        FakeMac fixed{{100, 100, 500, 400}}; fixed.min_w = fixed.max_w = 500; fixed.min_h = fixed.max_h = 400;
        SizeLimits l2; r = run(fixed, {0, 31, 1920, 1049}, &l2);
        CHECK(r.w == 500 && r.h == 400 && l2.max_w == 500 && l2.max_h == 400);
        auto t = track_limits(l2, 1.5f); CHECK(t.max_w == 750 && t.max_h == 600 && t.min_w == 0);
    }
    {   // the guard bound: a window that never reacts costs at most max_rounds drags
        EdgePlanner p({0, 0, 1000, 1000}, 2, 6); int n = 0; Rect dead{200, 200, 400, 400};
        while (p.next(dead)) ++n;
        CHECK(n <= 6 && n >= 2);
    }

    // --- loop guard
    {
        SizeSync s;   // Windows snaps to 1920x1050; Mac still 1235x940
        auto d = s.windows_changed(1920, 1050, 1000, 1235, 940); CHECK(d.act && d.w == 1920 && d.h == 1050);
        // the Mac reports its intermediate sizes while resizing: Windows wins, but the same ask is not repeated at once
        d = s.mac_changed(1500, 940, 1100, true, 1920, 1050); CHECK(!d.act);
        d = s.windows_changed(1920, 1050, 1150, 1500, 940); CHECK(!d.act);
        // still short after the Mac had time: asked again (bounded by the caller's hold time)
        d = s.mac_changed(1500, 940, 2400, true, 1920, 1050); CHECK(d.act && d.w == 1920 && d.h == 1050);
        d = s.mac_changed(1920, 1050, 1300, true, 1920, 1050); CHECK(!d.act);   // agreement
    }
    {   // Mac zooms by itself while the Windows window is free: the Windows window follows
        SizeSync s;
        auto d = s.mac_changed(1600, 900, 5000, false, 1235, 940); CHECK(d.act && d.w == 1600 && d.h == 900);
        // the Windows window then reports the size we just gave it: echo, no resize of the Mac
        d = s.windows_changed(1600, 900, 5100, 1500, 880); CHECK(!d.act);   // (mac stale) within echo window
    }
    {   // Mac refuses: that size is not asked for again, however long it waits; another size is
        SizeSync s;
        auto d = s.windows_changed(2000, 1200, 0, 1400, 900); CHECK(d.act);
        s.mac_refused(2000, 1200, 2000);
        d = s.windows_changed(2000, 1200, 4000, 1400, 900); CHECK(!d.act);
        d = s.windows_changed(2000, 1200, 60000, 1400, 900); CHECK(!d.act);   // (used to re-ask after 5 s: jitter)
        d = s.windows_changed(1300, 800, 61000, 1400, 900); CHECK(d.act && d.w == 1300);
    }
    {   // the same target is asked at most kMaxAsks times, even without an explicit refusal
        SizeSync s;
        int asks = 0;
        for (int64_t t = 0; t < 30000; t += 100)
            if (s.mac_changed(1920, 1050, t, true, 2560, 1392).act) ++asks;
        CHECK(asks == SizeSync::kMaxAsks);
        CHECK(s.gave_up(2560, 1392));
    }
    {   // oscillation (Windows says A, Mac says B, ...) ends with Windows winning for a while
        SizeSync s; int64_t t = 0; bool won = false;
        for (int i = 0; i < 12 && !won; ++i, t += 300) {
            s.windows_changed(1900 + (i & 1) * 40, 1000, t, 1400, 900);
            s.mac_changed(1300 + (i & 1) * 40, 800, t + 150, false, 1900, 1000);
            won = s.windows_wins(t + 200);
        }
        CHECK(won);
        auto d = s.mac_changed(1250, 700, t + 400, false, 1800, 1000);   // during the hold the Mac is asked, not the Windows window
        CHECK(d.act && d.w == 1800 && d.h == 1000);
    }

    // --- letterbox placement (Mac window smaller than the Windows one)
    {
        auto p = centered_placement(1920, 1080, 1420, 1080); CHECK(p.x == 250 && p.y == 0 && p.w == 1420 && p.h == 1080);
        p = centered_placement(1000, 800, 1000, 600); CHECK(p.x == 0 && p.y == 100 && p.w == 1000 && p.h == 600);
        p = centered_placement(800, 600, 1600, 600); CHECK(p.w == 800 && p.h == 300 && p.y == 150);   // bigger: shrunk, not cropped
        p = centered_placement(0, 600, 100, 100); CHECK(p.w == 0);
    }
    // --- negotiation regression (fake guest that clamps to its screen and rounds to 8 pt)
    {
        SizeSync sync; FakeGuest mac; FakeWindows win; int64_t t = 0;
        CHECK(negotiate(sync, mac, win, t, 1000) == 0);                          // settled: nothing to do
        // Maximize on a 2560x1440 monitor: bigger than the Mac screen. Bounded asks, then letterbox.
        int asks = user_sizes(sync, mac, win, t, 2048, 1114, true);              // 2560x1392 px at 125 %
        asks += negotiate(sync, mac, win, t, 20000);
        CHECK(asks <= SizeSync::kMaxAsks);
        CHECK(mac.w == 1920 && mac.h == 1048);                                   // what the Mac could do
        CHECK(win.letterbox && win.resizes == 0);                               // Windows stays maximized
        const int asks_late = negotiate(sync, mac, win, t, 30000);              // no re-asking, ever (was: every ~5 s)
        CHECK(asks_late == 0);
        // Back to a normal size: the new size is asked, the Mac rounds it, Windows follows once, then quiet.
        asks = user_sizes(sync, mac, win, t, 1205, 803, false);
        asks += negotiate(sync, mac, win, t, 10000);
        CHECK(asks >= 1 && asks <= SizeSync::kMaxAsks);
        CHECK(mac.w == 1200 && mac.h == 800);
        CHECK(sizes_match(win.w, win.h, mac.w, mac.h, 1) && !win.letterbox);
        CHECK(win.resizes <= 1);
        const int resizes = win.resizes;
        CHECK(negotiate(sync, mac, win, t, 20000) == 0 && win.resizes == resizes);   // stable: no jitter
    }
    {   // a Mac that answers late (2 s): still at most kMaxAsks for one size
        SizeSync sync; FakeGuest mac; mac.latency_ms = 2000; FakeWindows win; win.k = 1.5f; int64_t t = 0;
        int asks = user_sizes(sync, mac, win, t, 1500, 900, false);
        asks += negotiate(sync, mac, win, t, 20000);
        CHECK(asks <= SizeSync::kMaxAsks);
        CHECK(mac.w == 1496 && mac.h == 896);
        CHECK(sizes_match(win.w, win.h, mac.w, mac.h, 1));
        CHECK(negotiate(sync, mac, win, t, 20000) == 0);
    }
    {   // a DPI change only rescales pixels: the size in points is the same, so nothing is asked
        SizeSync sync; FakeGuest mac; FakeWindows win; int64_t t = 0;
        negotiate(sync, mac, win, t, 1000);
        win.k = 2.0f;
        const int w = win.pt(win.px(mac.w)), h = win.pt(win.px(mac.h));
        CHECK(!sync.windows_changed(w, h, t, mac.w, mac.h).act);
        CHECK(negotiate(sync, mac, win, t, 5000) == 0 && win.resizes == 0);
    }
    std::cout << "window sync tests passed\n";
    return 0;
}
