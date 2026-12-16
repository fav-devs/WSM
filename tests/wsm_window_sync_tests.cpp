#include "wsm/window_sync.hpp"
#include "wsm/window_viewport.hpp"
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

// ---- the compositor as it really runs: the runtime reports a Mac frame only when it changes, and a
// timer (kSizeRecheckTimer, 250 ms) calls reconcile_mac_report again while needs_recheck says so.
// The Mac is an app with a fixed aspect ratio (iOS Simulator): it takes the largest frame of its shape
// that fits the size asked, and never more than the Mac screen's height.
struct AspectMac {
    double aspect = 616.0 / 1391.0;   // width / height
    int max_h = 1391;                 // the Mac screen below the menu bar
    int w = 400, h = 903;
    int latency_ms = 150;
    int64_t due = -1; int want_w = 0, want_h = 0;
    bool fixed_aspect = true;         // false: an ordinary app (TextEdit) that takes the size asked
    void ask(int aw, int ah, int64_t now) { want_w = aw; want_h = ah; due = now + latency_ms; }
    bool tick(int64_t now) {          // true when the frame changed (the runtime reports it)
        if (due < 0 || now < due) return false;
        due = -1;
        int nw = want_w, nh = std::min(want_h, max_h);
        if (fixed_aspect) {
            nh = std::min(nh, static_cast<int>(want_w / aspect));
            nw = static_cast<int>(nh * aspect);
        }
        const bool changed = nw != w || nh != h;
        w = nw; h = nh;
        return changed;
    }
};
struct Compositor {
    SizeSync sync;
    int w = 400, h = 903;             // Windows client, runtime points
    bool zoomed = false;
    int64_t sized_ms = -100000;
    int64_t mac_size_ms = MacReport::kNoReport;
    bool letterbox = false, armed = false;
    int asks = 0, reports = 0, rechecks = 0, resizes = 0;
    SizeLimits limits;
    int64_t letterbox_at = -1;
    MacReport report(const AspectMac& mac, int64_t t) const {
        MacReport r;
        r.mac_w = mac.w; r.mac_h = mac.h; r.win_w = w; r.win_h = h; r.zoomed = zoomed;
        r.now_ms = t; r.windows_size_ms = sized_ms; r.mac_size_ms = mac_size_ms;
        return r;
    }
    void evaluate(AspectMac& mac, int64_t t) {
        const auto o = reconcile_mac_report(sync, report(mac, t), letterbox);
        if (o.letterbox && !letterbox) letterbox_at = t;
        letterbox = o.letterbox;
        if (o.learned.any()) limits = o.learned;
        if (o.ask_mac) { mac.ask(o.ask_w, o.ask_h, t); ++asks; }
        if (o.apply_windows) { w = mac.w; h = mac.h; ++resizes; }
        armed = armed || needs_recheck(report(mac, t), letterbox);
    }
    // Snap / maximize / restore: WM_SIZE (windows_sized arms the timer).
    void user_sizes(AspectMac& mac, int64_t t, int nw, int nh, bool z) {
        w = nw; h = nh; zoomed = z; sized_ms = t; armed = true;
        const auto d = sync.windows_changed(nw, nh, t, mac.w, mac.h);
        if (d.act) { mac.ask(d.w, d.h, t); ++asks; }
    }
    void run(AspectMac& mac, int64_t& t, int64_t ms) {
        for (const int64_t end = t + ms; t < end; t += 50) {
            if (mac.tick(t)) { mac_size_ms = t; ++reports; evaluate(mac, t); }   // a window-list update
            if (armed && t % 250 == 0) {                                          // WM_TIMER
                bool pending = false;
                if (needs_recheck(report(mac, t), letterbox)) { ++rechecks; evaluate(mac, t); pending = needs_recheck(report(mac, t), letterbox); }
                armed = pending;
            }
        }
    }
};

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
    // --- snapping an app with a fixed aspect ratio (iOS Simulator): letterboxed, not stuck at the left
    {   // Win+Left: 1280x1392. The Mac answers once with 616x1391 and reports nothing more.
        AspectMac mac; Compositor c; int64_t t = 0;
        c.run(mac, t, 1000);
        c.user_sizes(mac, t, 1280, 1392, true);
        const int64_t snapped = t;
        c.run(mac, t, 20000);
        CHECK(mac.w == 616 && mac.h == 1391);
        CHECK(c.reports == 1);                                   // the runtime said it once
        CHECK(c.letterbox);                                      // ... and it is letterboxed anyway
        CHECK(c.letterbox_at >= 0 && c.letterbox_at - snapped < 1000);   // as soon as the answer settled, not after 2.5 s
        CHECK(c.asks == 1);                                      // asking again would change nothing
        CHECK(c.w == 1280 && c.h == 1392 && c.resizes == 0);     // Windows keeps the snapped size
        CHECK(!c.limits.any());                                  // no "maximum width 616" learned from an aspect lock
        CHECK(!c.armed);                                         // the timer stopped
        // Unsnap: Windows puts the old size back, the Mac follows, the letterbox goes.
        c.user_sizes(mac, t, 400, 903, false);
        c.run(mac, t, 10000);
        CHECK(sizes_match(mac.w, mac.h, 400, 903, 1));          // its shape rounds 400 to 399
        CHECK(!c.letterbox && sizes_match(c.w, c.h, mac.w, mac.h, 1));
        CHECK(!c.armed);
    }
    {   // The Mac window already had the shape it ends with (no report at all after the snap): the
        // deadline path, driven by the timer alone, still letterboxes it.
        AspectMac mac; mac.w = 616; mac.h = 1391; Compositor c; c.w = 616; c.h = 1391; int64_t t = 0;
        c.run(mac, t, 1000);
        c.user_sizes(mac, t, 1280, 1392, true);
        const int64_t snapped = t;
        c.run(mac, t, 20000);
        CHECK(c.reports == 0);
        CHECK(c.letterbox);
        CHECK(c.letterbox_at - snapped >= 2500 && c.letterbox_at - snapped < 5000);
        CHECK(c.asks <= SizeSync::kMaxAsks);
        CHECK(!c.armed);
    }
    {   // Without the timer (the old compositor: only window-list updates) it never letterboxed.
        AspectMac mac; Compositor c; int64_t t = 0;
        c.user_sizes(mac, t, 1280, 1392, true);
        auto updates_only = [&](int64_t ms) {
            for (const int64_t end = t + ms; t < end; t += 50)
                if (mac.tick(t)) { c.mac_size_ms = MacReport::kNoReport; ++c.reports; c.evaluate(mac, t); }   // and no settle time known
        };
        updates_only(3000);
        CHECK(needs_recheck(c.report(mac, t), c.letterbox));       // past the deadline, still pending: what the timer is for
        updates_only(20000);
        CHECK(c.reports == 1 && !c.letterbox);
        CHECK(!needs_recheck(c.report(mac, t), c.letterbox));      // and the timer gives up after kRecheckForMs
    }
    {   // An ordinary app (TextEdit) snapped: it takes the size, no letterbox, nothing left pending.
        AspectMac mac; mac.fixed_aspect = false; mac.w = 600; mac.h = 500; Compositor c; c.w = 600; c.h = 500; int64_t t = 0;
        c.user_sizes(mac, t, 1280, 1392, true);
        c.run(mac, t, 10000);
        CHECK(mac.w == 1280 && mac.h == 1391);   // its screen's height
        CHECK(sizes_match(mac.w, mac.h, c.w, c.h, 1) && !c.letterbox);
        CHECK(!c.armed);
    }
    {   // one_side_short: one dimension short and the other the same (within 3 points)
        MacReport r; r.win_w = 1280; r.win_h = 1392;
        r.mac_w = 616; r.mac_h = 1391; CHECK(one_side_short(r));
        r.mac_w = 1280; r.mac_h = 700; CHECK(one_side_short(r));
        r.mac_w = 1000; r.mac_h = 1000; CHECK(!one_side_short(r));   // both short: a size limit, not a shape
        r.mac_w = 1400; r.mac_h = 1392; CHECK(!one_side_short(r));   // bigger
    }
    {   // Pointer in a letterboxed window: the picture's own coordinates, offset by the black bars.
        // 1280x1392 px client at 100 %, Mac window 616x1391 points: centred at x = 332, y = 0.5.
        const auto p = centered_placement(1280, 1392, 616, 1391);
        CHECK(p.x == 332 && p.w == 616 && p.h == 1391);
        const wsm::compositor::WindowViewport v{p.x, p.y, p.w, p.h};
        int x = 332, y = 10; CHECK(viewport_point(v, 616, 1391, x, y) && x == 0 && y == 9);
        x = 332 + 615; y = 1390; CHECK(viewport_point(v, 616, 1391, x, y) && x == 615);
        x = 100; y = 700; CHECK(!viewport_point(v, 616, 1391, x, y));          // on the black bar: not the Mac's
        // 150 % (runtime points x 1.5): map_point's source size is the view divided by the scale.
        const auto q = centered_placement(1920, 2088, 924, 2086);              // 616x1391 pt drawn at 1.5
        const wsm::compositor::WindowViewport w{q.x, q.y, q.w, q.h};
        x = static_cast<int>(q.x) + 300; y = static_cast<int>(q.y) + 1500; CHECK(viewport_point(w, 616, 1391, x, y) && x == 200 && y == 1000);
    }
    std::cout << "window sync tests passed\n";
    return 0;
}
