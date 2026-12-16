// Resize grips, cursors, request coalescing and statistics for streamed Mac windows (window_resize.hpp).
#include "wsm/window_resize.hpp"

#include <cstdio>
#include <iostream>

using namespace wsm::resize;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
    // ---- bands
    {
        const Bands b1 = bands_for_scale(1.0f);
        CHECK(b1.edge == 6 && b1.top == 4 && b1.corner == 16);
        const Bands b15 = bands_for_scale(1.5f);
        CHECK(b15.edge == 9 && b15.top == 6 && b15.corner == 24);
        const Bands low = bands_for_scale(0.5f);      // never thinner than at 100 %
        CHECK(low.edge == 6);
    }
    // ---- hit testing on an 800 x 600 window at 100 %
    {
        const Bands b = bands_for_scale(1.0f);
        const int w = 800, h = 600;
        CHECK(hit_test(w, h, 400, 300, b) == kNone);       // middle
        CHECK(hit_test(w, h, 0, 300, b) == kLeft);
        CHECK(hit_test(w, h, 5, 300, b) == kLeft);
        CHECK(hit_test(w, h, 6, 300, b) == kNone);         // just past the 6 px band
        CHECK(hit_test(w, h, 799, 300, b) == kRight);
        CHECK(hit_test(w, h, 794, 300, b) == kRight);
        CHECK(hit_test(w, h, 793, 300, b) == kNone);
        CHECK(hit_test(w, h, 400, 0, b) == kTop);
        CHECK(hit_test(w, h, 400, 3, b) == kTop);
        CHECK(hit_test(w, h, 400, 4, b) == kNone);         // the title bar starts right below the 4 px top band
        CHECK(hit_test(w, h, 400, 599, b) == kBottom);
        CHECK(hit_test(w, h, 400, 594, b) == kBottom);
        // corners reach 16 px along each edge
        CHECK(hit_test(w, h, 0, 0, b) == kTopLeft);
        CHECK(hit_test(w, h, 15, 0, b) == kTopLeft);
        CHECK(hit_test(w, h, 16, 0, b) == kTop);
        CHECK(hit_test(w, h, 0, 15, b) == kTopLeft);
        CHECK(hit_test(w, h, 0, 16, b) == kLeft);
        CHECK(hit_test(w, h, 799, 0, b) == kTopRight);
        CHECK(hit_test(w, h, 799, 10, b) == kTopRight);
        CHECK(hit_test(w, h, 0, 599, b) == kBottomLeft);
        CHECK(hit_test(w, h, 10, 599, b) == kBottomLeft);
        CHECK(hit_test(w, h, 799, 599, b) == kBottomRight);
        CHECK(hit_test(w, h, 784, 599, b) == kBottomRight);
        CHECK(hit_test(w, h, 783, 599, b) == kBottom);
        CHECK(hit_test(w, h, 799, 584, b) == kBottomRight);
        CHECK(hit_test(w, h, 799, 583, b) == kRight);
        // a point inside the corner square but on no band is not a grip
        CHECK(hit_test(w, h, 10, 10, b) == kNone);
        // outside the window
        CHECK(hit_test(w, h, -1, 10, b) == kNone && hit_test(w, h, 800, 10, b) == kNone && hit_test(w, h, 10, 600, b) == kNone);
        CHECK(hit_test(0, 0, 0, 0, b) == kNone);
    }
    // ---- tiny windows keep a usable middle
    {
        const Bands b = bands_for_scale(2.0f);              // 12 / 8 / 32
        CHECK(hit_test(30, 30, 15, 15, b) == kNone);
        CHECK(hit_test(30, 30, 0, 15, b) == kLeft);
        CHECK(hit_test(30, 30, 29, 29, b) == kBottomRight);
        int none = 0;
        for (int y = 0; y < 30; ++y)
            for (int x = 0; x < 30; ++x) none += hit_test(30, 30, x, y, b) == kNone;
        CHECK(none >= 100);                                 // at least a third of each side is not a band
        CHECK(hit_test(2, 2, 0, 0, b) == kTopLeft);        // degenerate but defined
    }
    // ---- cursors and sizing edges
    {
        CHECK(cursor_for(kLeft) == Cursor::SizeWE && cursor_for(kRight) == Cursor::SizeWE);
        CHECK(cursor_for(kTop) == Cursor::SizeNS && cursor_for(kBottom) == Cursor::SizeNS);
        CHECK(cursor_for(kTopLeft) == Cursor::SizeNWSE && cursor_for(kBottomRight) == Cursor::SizeNWSE);
        CHECK(cursor_for(kTopRight) == Cursor::SizeNESW && cursor_for(kBottomLeft) == Cursor::SizeNESW);
        CHECK(cursor_for(kNone) == Cursor::Default && cursor_for(2 /*HTCAPTION*/) == Cursor::Default);
        // WMSZ_LEFT 1 .. WMSZ_BOTTOMRIGHT 8
        CHECK(sizing_edge(kLeft) == 1 && sizing_edge(kRight) == 2 && sizing_edge(kTop) == 3);
        CHECK(sizing_edge(kTopLeft) == 4 && sizing_edge(kTopRight) == 5 && sizing_edge(kBottom) == 6);
        CHECK(sizing_edge(kBottomLeft) == 7 && sizing_edge(kBottomRight) == 8);
        CHECK(sizing_edge(kNone) == 0 && sizing_edge(2) == 0 && sizing_edge(18) == 0);
    }
    // ---- latest-only: never a queue
    {
        LatestOnly<int> q;
        CHECK(!q.busy());
        CHECK(q.submit(1));                 // sent at once
        CHECK(q.busy());
        CHECK(!q.submit(2));                // waits
        CHECK(!q.submit(3));                // replaces 2
        CHECK(!q.submit(4));                // replaces 3
        CHECK(q.dropped() == 2);
        auto n = q.done();                  // 1 finished: 4 goes
        CHECK(n && *n == 4 && q.busy());
        CHECK(!q.done());                   // 4 finished: idle
        CHECK(!q.busy());
        CHECK(q.submit(5));
        CHECK(q.sent() == 3);
        // 60 sizes during a drag while the Mac takes 5 of them: at most one waits at any time.
        LatestOnly<int> d;
        int sent = 0, in_flight = 0;
        for (int i = 0; i < 60; ++i) {
            if (d.submit(i)) { ++sent; ++in_flight; }
            if (i % 12 == 11) { auto x = d.done(); if (x) ++sent; else --in_flight; }
        }
        while (d.done()) ++sent;
        CHECK(sent == d.sent() && d.sent() + d.dropped() == 60 && d.sent() <= 7);
    }
    // ---- round trip
    {
        RoundTrip rt(3, 3000);
        rt.asked(800, 600, 0);
        rt.asked(800, 600, 10);             // the same size again: one request
        CHECK(rt.waiting() == 1);
        rt.asked(820, 610, 40);
        rt.asked(840, 620, 80);
        CHECK(rt.waiting() == 3);
        CHECK(!rt.shown(500, 500, 90));     // unrelated frame
        auto ms = rt.shown(822, 611, 150);  // answers 820x610 (within 3 px) and the older one
        CHECK(ms && *ms == 110.0);
        CHECK(rt.waiting() == 1);
        ms = rt.shown(840, 620, 200);
        CHECK(ms && *ms == 120.0 && rt.waiting() == 0);
        rt.asked(1000, 700, 1000);
        CHECK(!rt.shown(1000, 700, 5000));  // refused / given up after 3 s
        CHECK(rt.waiting() == 0);
    }
    // ---- stages and the log line
    {
        Stage s;
        CHECK(s.summary("x").empty() && s.avg() == 0 && s.p95() == 0);
        for (int i = 1; i <= 100; ++i) s.add(i);
        s.add(-1);                          // ignored
        CHECK(s.count() == 100);
        CHECK(s.avg() == 50.5 && s.max() == 100);
        CHECK(s.p50() >= 50 && s.p50() <= 51);
        CHECK(s.p95() >= 94 && s.p95() <= 96);

        WindowStats w;
        CHECK(slowest_stage(w).empty());
        w.frames = 60; w.bytes = 60ull * 1000 * 1000; w.wire_bytes = 12ull * 1000 * 1000;
        w.capture.add(8); w.transfer.add(25); w.transfer.add(35); w.present.add(3); w.prepare.add(4);
        w.round_trip.add(180);
        w.resize_asks = 5; w.resize_dropped = 40;
        const std::string line = format_stats(42, w, 2.0);
        CHECK(line.find("wid 42 fps 30.0 MB/s 30.0 (wire 6.0)") == 0);
        CHECK(line.find("capture 8.0/8.0/8.0 ms (1)") != std::string::npos);
        CHECK(line.find("transfer 30.0/") != std::string::npos);
        CHECK(line.find("resize-rt 180.0/") != std::string::npos);
        CHECK(line.find("resize asks 5 coalesced 40") != std::string::npos);
        CHECK(line.find("encode") == std::string::npos);    // nothing measured: left out
        CHECK(slowest_stage(w) == "transfer");              // round trip is not a stage of the frame pipeline
        w.clear();
        CHECK(w.frames == 0 && w.transfer.count() == 0);
    }
    // ---- drag guard: the Mac's button is always let go
    {
        DragGuard g;
        CHECK(g.check(1000, true, false) == DragRelease::None);              // nothing active
        g.begin(7, 1000);
        CHECK(g.check(1100, true, true) == DragRelease::None);
        CHECK(g.check(60000, true, true) == DragRelease::None);               // held still: fine
        CHECK(g.check(1100, false, true) == DragRelease::WindowGone);
        CHECK(g.check(1200, true, false) == DragRelease::None);               // button up but just now
        CHECK(g.check(1500, true, false) == DragRelease::ButtonUp);
        g.touch(1450);
        CHECK(g.check(1500, true, false) == DragRelease::None);               // a step just arrived
        CHECK(g.check(1000 + DragGuard::kMaxDragMs + 1, true, true) == DragRelease::TooLong);
        g.end();
        CHECK(!g.active && g.check(999999, false, false) == DragRelease::None);
    }
    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::cout << "window resize tests passed\n";
    return 0;
}
