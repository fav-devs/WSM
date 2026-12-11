// Step B canvas display (docs/canvas-display.md): the pure logic. Layout (no overlap, inside, gap, stable, overflow),
// placement clamps, crops, the tablet mapping per display, classification (canvas vs fallback), the state machine, the
// planner against a simulated guest, settings and QMP texts, the WARP/DISPLAYS/WINSTATE/FULLSCREEN parsers (fed with
// what the guest's own C formatter writes) and the input queue's warp marker.
#include "wsm/canvas_api.hpp"
#include "wsm/canvas_layout.hpp"
#include "wsm/canvas_state.hpp"
#include "wsm/input_batches.hpp"
#include "wsm/winshot_protocol.hpp"

extern "C" {
#include "../src/wsm-guest-agent/common/wsm_canvas.h"
}

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <random>

using namespace wsm::runtime;
using namespace wsm::runtime::canvas;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// The measured arrangement: display 0 2560x1440 main, display 1 2560x1440 at (2560,0), both 1x.
static std::vector<Display> two() {
    return {{836014528u, {0, 0, 2560, 1440}, 1.0, true}, {836014529u, {2560, 0, 2560, 1440}, 1.0, false}};
}

static void test_rects_and_displays() {
    CHECK(overlaps({0, 0, 10, 10}, {9, 9, 5, 5}));
    CHECK(!overlaps({0, 0, 10, 10}, {10, 0, 5, 5}));                 // touching is not overlapping
    CHECK(overlaps({0, 0, 10, 10}, {10, 0, 5, 5}, 1));               // but closer than a gap of 1
    CHECK(!overlaps({0, 0, 10, 10}, {58, 0, 5, 5}, 48));             // exactly the gap apart: fine
    CHECK(overlaps({0, 0, 10, 10}, {57, 0, 5, 5}, 48));
    CHECK(!overlaps({0, 0, 0, 10}, {0, 0, 5, 5}));                   // empty never overlaps
    CHECK(contains({0, 0, 100, 100}, {0, 0, 100, 100}) && !contains({0, 0, 100, 100}, {1, 0, 100, 100}));
    auto ds = two();
    CHECK(display_of(ds, 0, 0) == 0 && display_of(ds, 2559, 1439) == 0 && display_of(ds, 2560, 0) == 1 && display_of(ds, 5119, 1439) == 1);
    CHECK(display_of(ds, 5120, 0) == -1 && display_of(ds, -1, 0) == -1);
    CHECK(main_index(ds) == 0 && canvas_index(ds) == 1);
    std::vector<Display> one{ds[0]};
    CHECK(canvas_index(one) == -1);
    std::vector<Display> swapped{ds[1], ds[0]};                       // order in the list does not matter
    CHECK(canvas_index(swapped) == 0);
    std::vector<Display> left{ds[0], {7, {-1920, 0, 1920, 1080}, 1.0, false}};   // not right of main: still the other one
    CHECK(canvas_index(left) == 1);
    const Rect v = visible_area(ds[1]);
    CHECK(v == (Rect{2560, 31, 2560, 1409}));                         // the measured AX limits: y >= 31, 2560x1409
}

static void test_clamp() {
    const Rect v = visible_area(two()[1]);
    CHECK(clamp_place({3000, 0, 800, 600}, v) == (Rect{3000, 31, 800, 600}));          // y clamps to the menu bar
    CHECK(clamp_place({2560, 40, 3000, 1500}, v) == (Rect{2560, 31, 2560, 1409}));     // larger than the display: 2560x1409
    CHECK(clamp_place({5000, 1300, 400, 300}, v) == (Rect{4720, 1140, 400, 300}));     // kept wholly inside
    CHECK(clamp_place({100, 100, 400, 300}, v).x == 2560);                             // not left of the canvas
}

static void test_crop() {
    auto ds = two();
    Crop c = crop_in_frame({2580, 40, 900, 700}, ds[1], 2560, 1440);
    CHECK(c.ok && c.x == 20 && c.y == 40 && c.w == 900 && c.h == 700);                // measured: (2580,40) at fb (20,40)
    CHECK(!crop_in_frame({2580, 40, 900, 700}, ds[1], 1920, 1080).ok);                // stretched frame (other mode): refuse
    CHECK(!crop_in_frame({2000, 40, 900, 700}, ds[1], 2560, 1440).ok);                // straddles displays
    CHECK(!crop_in_frame({100, 40, 900, 700}, ds[1], 2560, 1440).ok);                 // on display 0
    Display hi{9, {2560, 0, 1280, 720}, 2.0, false};
    c = crop_in_frame({2600, 100, 300, 200}, hi, 2560, 1440);
    CHECK(c.ok && c.x == 80 && c.y == 200 && c.w == 600 && c.h == 400);               // HiDPI: pixels = points * 2
    CHECK(frame_matches(ds[1], 2561, 1440) && !frame_matches(ds[1], 2563, 1440) && !frame_matches(ds[1], 0, 0));
}

static void test_abs() {
    CHECK(abs_value(148, 2560) == 1900);                                 // measured: 1900 -> pixel 148.4
    CHECK(abs_value(0, 2560) == 6 && abs_value(2559, 2560) == 32761);
    for (int size : {1280, 1920, 2560, 3840}) {
        for (int px = 0; px < size; ++px) {
            const int v = abs_value(px, size);
            if (v < 0 || v > kAbsMax || v * static_cast<long>(size) / 32768 != px) { CHECK(false); std::cerr << size << " " << px << "\n"; break; }
        }
    }
    CHECK(abs_value(-5, 2560) == 0 && abs_value(99999, 2560) == kAbsMax && abs_value(5, 0) == 0);
    auto ds = two();
    AbsPoint a = abs_for(ds, 2560 + 148, 303);
    CHECK(a.display == 1 && a.x == 1900 && a.y == abs_value(303, 1440));
    a = abs_for(ds, 1280, 720);
    CHECK(a.display == 0 && a.x == abs_value(1280, 2560));
    a = abs_for(ds, 9000, -50);                                          // off every display: the nearest one, clamped
    CHECK(a.display == 1 && a.x == abs_value(2559, 2560) && a.y == abs_value(0, 1440));
    CHECK(abs_for({}, 1, 1).display == -1);
}

static WinFacts win(uint32_t wid, uint32_t pid, Rect r, bool known = true) {
    WinFacts w;
    w.wid = wid; w.pid = pid; w.r = r; w.owner = "App" + std::to_string(pid); w.bundle = "com.example.app" + std::to_string(pid);
    w.state_known = known; w.role = "AXStandardWindow";
    return w;
}

static void test_classify() {
    const Rect area = visible_area(two()[1]);
    WinFacts w = win(10, 1, {100, 100, 800, 600});
    CHECK(classify(w, area).route == Route::Canvas);
    auto fb = [&](WinFacts x) { return classify(x, area).route == Route::Fallback; };
    { auto x = w; x.layer = 101; CHECK(fb(x)); }                       // menus, popups
    { auto x = w; x.layer = 3; CHECK(fb(x)); }                         // floating panels
    { auto x = w; x.popup = true; CHECK(fb(x)); }
    { auto x = w; x.owner_wid = 9; CHECK(fb(x)); }                     // sheet / dialog of another window
    { auto x = w; x.host_fullscreen = true; CHECK(fb(x)); }
    { auto x = w; x.state_known = false; CHECK(fb(x)); }              // not before WINSTATE answered
    { auto x = w; x.fullscreen = true; CHECK(fb(x)); }
    { auto x = w; x.minimized = true; CHECK(fb(x)); }
    { auto x = w; x.modal = true; CHECK(fb(x)); }
    { auto x = w; x.role = "AXDialog"; CHECK(fb(x)); }
    { auto x = w; x.role = "AXSystemDialog"; CHECK(fb(x)); }
    { auto x = w; x.r.w = 2561; CHECK(fb(x)); }                       // larger than the canvas
    { auto x = w; x.r.h = 1410; CHECK(fb(x)); }
    { auto x = w; x.r = {0, 0, 2560, 1409}; CHECK(!fb(x)); }          // exactly the canvas: fine
    { auto x = w; x.r = {0, 0, 66, 20}; CHECK(fb(x)); }               // ScreenCaptureKit chip
    { auto x = w; x.owner = "Dock"; CHECK(fb(x)); }
    { auto x = w; x.owner = "UserNotificationCenter"; CHECK(fb(x)); } // permission prompts stay on display 0
    CHECK(!classify(w, area).why.size());
    { auto x = w; x.minimized = true; CHECK(classify(x, area).why == "minimized"); }
}

static void test_layout_basic() {
    const Rect area{2560, 31, 2560, 1409};
    std::vector<Item> items{{1, 800, 600}, {2, 800, 600}, {3, 800, 600}, {4, 1200, 700}};
    Layout l = layout(area, 48, items, {});
    CHECK(l.unplaced.empty() && l.slots.size() == 4 && layout_valid(l, area, 48));
    CHECK(l.slots[1] == (Rect{2560, 31, 800, 600}));                   // top-left first
    CHECK(l.slots[2] == (Rect{2560 + 848, 31, 800, 600}));             // then to its right, one gap apart
    CHECK(l.slots[3] == (Rect{2560 + 1696, 31, 800, 600}));
    CHECK(l.slots[4].y == 31 + 648 && l.slots[4].x == 2560);           // next row
    // Stable: same input, current = the slots -> identical.
    Layout again = layout(area, 48, items, l.slots);
    CHECK(again.slots == l.slots);
    // Window 2 grows into window 3: 1 and 3 keep their places, 2 moves to a free spot.
    std::vector<Item> grown{{1, 800, 600}, {2, 1000, 600}, {3, 800, 600}, {4, 1200, 700}};
    Layout g = layout(area, 48, grown, l.slots);
    CHECK(layout_valid(g, area, 48) && g.unplaced.empty());
    CHECK(g.slots[1] == l.slots[1] && g.slots[3] == l.slots[3] && g.slots[4] == l.slots[4]);
    CHECK(!(g.slots[2] == l.slots[2]) && g.slots[2].w == 1000);
    // Shrinking keeps the place.
    std::vector<Item> shrunk{{1, 600, 400}, {2, 800, 600}, {3, 800, 600}, {4, 1200, 700}};
    Layout s = layout(area, 48, shrunk, l.slots);
    CHECK(s.slots[1] == (Rect{2560, 31, 600, 400}) && s.slots[2] == l.slots[2]);
    // A closed window frees its slot for the next new one.
    std::map<uint32_t, Rect> cur = l.slots; cur.erase(1);
    Layout n = layout(area, 48, {{2, 800, 600}, {3, 800, 600}, {4, 1200, 700}, {5, 700, 500}}, cur);
    CHECK(n.slots[5] == (Rect{2560, 31, 700, 500}) && layout_valid(n, area, 48));
}

static void test_layout_overflow_and_limits() {
    const Rect area{2560, 31, 2560, 1409};
    Layout l = layout(area, 48, {{1, 2560, 1409}, {2, 100, 100}}, {});
    CHECK(l.slots.count(1) && l.unplaced.size() == 1 && l.unplaced[0] == 2);   // canvas full
    l = layout(area, 48, {{1, 2561, 100}, {2, 100, 1410}, {3, 0, 10}}, {});
    CHECK(l.slots.empty() && l.unplaced.size() == 3);                  // too big / empty: never placed
    // A current frame outside the canvas (the window is still on display 0) is ignored.
    l = layout(area, 48, {{1, 400, 300}}, {{1, {100, 100, 400, 300}}});
    CHECK(l.slots[1] == (Rect{2560, 31, 400, 300}));
    // A current frame overlapping a window kept before it: the later one moves.
    l = layout(area, 48, {{1, 400, 300}, {2, 400, 300}}, {{1, {3000, 100, 400, 300}}, {2, {3029, 129, 400, 300}}});
    CHECK(l.slots[1] == (Rect{3000, 100, 400, 300}) && !(l.slots[2] == (Rect{3029, 129, 400, 300})) && layout_valid(l, area, 48));
}

static void test_layout_random() {
    std::mt19937 rng(12345);
    const Rect area{2560, 31, 2560, 1409};
    for (int round = 0; round < 400; ++round) {
        std::uniform_int_distribution<int> n(1, 14), w(60, 1400), h(60, 900), gap(8, 80);
        const int g = gap(rng);
        std::vector<Item> items;
        const int count = n(rng);
        for (int i = 0; i < count; ++i) items.push_back({static_cast<uint32_t>(i + 1), w(rng), h(rng)});
        Layout l = layout(area, g, items, {});
        CHECK(layout_valid(l, area, g));
        CHECK(l.slots.size() + l.unplaced.size() == items.size());
        // Random resizes: kept windows stay put, everything still valid.
        for (auto& it : items) if (rng() % 3 == 0) { it.w = w(rng); it.h = h(rng); }
        Layout l2 = layout(area, g, items, l.slots);
        CHECK(layout_valid(l2, area, g) && l2.slots.size() + l2.unplaced.size() == items.size());
        // Stability: a second pass with no change moves no placed window (one that did not fit may fit now).
        Layout l3 = layout(area, g, items, l2.slots);
        bool kept = true;
        for (const auto& [wid, r] : l2.slots) kept &= l3.slots.count(wid) && l3.slots[wid] == r;
        CHECK(kept && layout_valid(l3, area, g));
    }
}

static void test_settings_and_args() {
    Settings s;
    CHECK(s.mode == Mode::Auto && extra_args(s) == "-vnc 127.0.0.1:16,display=gfx,head=1");
    Settings t;
    CHECK(from_json("{\"mode\":\"auto\"}", s, t) && t.mode == Mode::Auto && t.source == SourceKind::Auto);
    CHECK(extra_args(t) == "-vnc 127.0.0.1:16,display=gfx,head=1");
    CHECK(from_json("{\"source\":\"screendump\"}", t, t) && t.mode == Mode::Auto && extra_args(t).empty());
    CHECK(from_json("{\"mode\":true}", s, t) && t.mode == Mode::On);
    CHECK(from_json("{\"mode\":false}", t, t) && t.mode == Mode::Off);
    CHECK(!from_json("{\"mode\":\"maybe\"}", s, t) && !from_json("{\"source\":\"x\"}", s, t) && !from_json("nope", s, t));
    CHECK(from_json("{\"gap\":5000}", s, t) && t.gap == 200);
    Settings u;
    CHECK(from_json(to_json(t), Settings{}, u) && u == t);
    CHECK(parse_mode("on") == Mode::On && !parse_mode("") && parse_source("vnc") == SourceKind::Vnc);
    CHECK(choose_source(SourceKind::Auto, true, 0) == SourceKind::Vnc);
    CHECK(choose_source(SourceKind::Auto, false, 0) == SourceKind::Screendump);
    CHECK(choose_source(SourceKind::Auto, true, 3) == SourceKind::Screendump);
    CHECK(choose_source(SourceKind::Vnc, false, 9) == SourceKind::Vnc);
}

static void test_qmp_texts() {
    CHECK(qom_get_cmd("connected") == "{\"execute\":\"qom-get\",\"arguments\":{\"path\":\"/machine/peripheral/gfx\",\"property\":\"connected\"}}");
    CHECK(qom_set_connected_cmd(3) == "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"/machine/peripheral/gfx\",\"property\":\"connected\",\"value\":3}}");
    CHECK(plug_mask(1) == 3 && plug_mask(0) == 3 && plug_mask(5) == 7 && unplug_mask(3) == 1 && unplug_mask(7) == 5 && unplug_mask(0) == 1);
    CHECK(head_connected(3) && !head_connected(5) && head_connected(4, 2));
    long v = 0; bool b = false;
    CHECK(parse_return_int("{\"return\": 3}", v) && v == 3);
    CHECK(!parse_return_int("{\"error\": {\"class\": \"GenericError\"}}", v));
    CHECK(parse_return_bool("{\"return\": true}", b) && b);
    CHECK(!parse_return_bool("{\"return\": 1}", b));
    CHECK(screendump_cmd("C:\\WSM\\cache\\tmp\\h1.ppm", 1) ==
          "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"C:/WSM/cache/tmp/h1.ppm\",\"device\":\"gfx\",\"head\":1,\"format\":\"ppm\"}}");
}

static void test_machine() {
    Machine m(Mode::Auto);
    Facts f;
    int64_t t = 1000;
    CHECK(m.step(t, f) == Action::None && m.state() == State::Off);
    f.want = true;
    CHECK(m.step(t, f) == Action::None && m.state() == State::Off);          // helper not ready
    f.helper_ok = true;
    CHECK(m.step(t, f) == Action::Plug && m.state() == State::Plugging);
    m.plugged(true, t);
    CHECK(m.freeze_until() == t + Machine::kFreezeMs);
    CHECK(m.step(t += 100, f) == Action::AskDisplays && m.state() == State::WaitDisplays);
    CHECK(m.step(t += 100, f) == Action::None);
    CHECK(m.step(t += 500, f) == Action::AskDisplays);
    f.geometry_ok = true;
    CHECK(m.step(t += 100, f) == Action::None && m.state() == State::WaitDisplays);   // no frame yet
    f.frame_ok = true;
    CHECK(m.step(t += 100, f) == Action::None && m.state() == State::Ready);
    f.source_failures = 3;
    CHECK(m.step(t += 100, f) == Action::Teardown && m.state() == State::Degraded);
    m.plugged(false, t);
    CHECK(m.step(t += 40000, f) == Action::None && m.state() == State::Degraded);   // auto: stays off
    f.want = false;
    CHECK(m.step(t += 100, f) == Action::None && m.state() == State::Off);
    // On: retries after 30 s.
    Machine on(Mode::On);
    Facts g; g.want = true; g.helper_ok = true;
    CHECK(on.step(0, g) == Action::Plug);
    g.plug_failed = true; g.plug_error = "display-changes is false";
    CHECK(on.step(10, g) == Action::None && on.state() == State::Degraded && on.why().find("display-changes") != std::string::npos);
    g.plug_failed = false;
    CHECK(on.step(20000, g) == Action::None && on.state() == State::Degraded);
    CHECK(on.step(31000, g) == Action::None && on.state() == State::Off);
    CHECK(on.step(31100, g) == Action::Plug);
    // Display never appears: degraded after the wait, with a teardown of the plug.
    on.plugged(true, 31100);
    CHECK(on.step(31200, g) == Action::AskDisplays);
    int64_t tt = 31200;
    Action last = Action::None;
    while (on.state() == State::WaitDisplays && tt < 50000) last = on.step(tt += 250, g);
    CHECK(on.state() == State::Degraded && last == Action::Teardown && tt - 31200 <= Machine::kDisplayWaitMs + 500);
    // Leaving window mode while ready: teardown, then off.
    Machine r(Mode::Auto);
    Facts h; h.want = h.helper_ok = h.geometry_ok = h.frame_ok = true;
    r.step(0, h); r.plugged(true, 0); r.step(1, h); r.step(2, h);
    CHECK(r.state() == State::Ready);
    h.want = false;
    CHECK(r.step(3, h) == Action::Teardown && r.state() == State::Off);
    r.plugged(false, 3);
    CHECK(r.step(4, h) == Action::None);
    // Helper lost while ready.
    Machine q(Mode::Auto);
    Facts k; k.want = k.helper_ok = k.geometry_ok = k.frame_ok = true;
    q.step(0, k); q.plugged(true, 0); q.step(1, k); q.step(2, k);
    k.helper_ok = false;
    CHECK(q.step(3, k) == Action::Teardown && q.state() == State::Off);       // not degraded: waits for the helper
    q.plugged(false, 3);
    CHECK(q.step(4, k) == Action::None && q.state() == State::Off);
    k.helper_ok = true;                                                       // back (the guest restarted)
    CHECK(q.step(5000, k) == Action::None && q.state() == State::Off);        // not at once: no plug/unplug flapping
    CHECK(q.step(3 + Machine::kReplugMs, k) == Action::Plug);
    // A degraded machine starts again after reset (window mode restarted, setting changed).
    Machine d(Mode::Auto);
    Facts e; e.want = e.helper_ok = true;
    d.step(0, e); e.plug_failed = true;
    d.step(1, e);
    CHECK(d.state() == State::Degraded);
    d.reset(2);
    CHECK(d.state() == State::Off);
    e.plug_failed = false;
    CHECK(d.step(3, e) == Action::Plug);
}

// A simulated guest for the planner: windows move where they are placed (minus the app limits it models).
struct FakeMac {
    std::map<uint32_t, WinFacts> wins;
    std::map<uint32_t, int> fixed_w;          // the app refuses other widths (System Settings: 723)
    int places = 0;
    bool apply(const Move& mv, Rect& actual) {
        auto it = wins.find(mv.wid);
        if (it == wins.end()) return false;
        if (mv.kind == Move::ExitFullscreen) { it->second.r = {200, 200, 800, 600}; return true; }
        ++places;
        Rect r = mv.to;
        if (auto f = fixed_w.find(mv.wid); f != fixed_w.end()) r.w = f->second;
        r = clamp_place(r, mv.to.x >= 2560 ? Rect{2560, 31, 2560, 1409} : Rect{0, 31, 2560, 1409});
        it->second.r = r;
        actual = r;
        return true;
    }
    std::vector<WinFacts> list() const { std::vector<WinFacts> v; for (auto& [k, w] : wins) v.push_back(w); return v; }
};

static Planner::Inputs inputs() {
    Planner::Inputs in;
    in.area = {2560, 31, 2560, 1409}; in.home = {0, 31, 2560, 1409}; in.canvas_bounds = {2560, 0, 2560, 1440}; in.gap = 48;
    return in;
}

static void run(Planner& p, FakeMac& mac, int64_t& t, int lists, const Planner::Inputs& in, int* moves_out = nullptr) {
    for (int i = 0; i < lists; ++i) {
        t += 100;
        for (const Move& mv : p.plan(t, mac.list(), in)) {
            Rect actual;
            const bool ok = mac.apply(mv, actual);
            p.placed(mv.wid, mv, ok, actual, t);
            if (moves_out) ++*moves_out;
        }
    }
}

static void test_planner() {
    Planner p;
    FakeMac mac;
    auto in = inputs();
    mac.wins[1] = win(1, 100, {100, 100, 800, 600}, false);
    mac.wins[2] = win(2, 200, {300, 200, 1000, 700}, false);
    mac.wins[3] = win(3, 300, {50, 60, 400, 300}, false); mac.wins[3].layer = 101;    // a menu: never asked about, never placed
    int64_t t = 0;
    // Nothing moves before WINSTATE is known.
    CHECK(p.plan(t, mac.list(), in).empty());
    auto need = p.need_state(mac.list());
    CHECK(need.size() == 2 && need[0] == 1 && need[1] == 2);
    for (uint32_t w : need) p.set_state(w, {false, false, false, "AXStandardWindow"});
    int moves = 0;
    run(p, mac, t, 6, in, &moves);
    CHECK(moves == 2);
    CHECK(mac.wins[1].r == (Rect{2560, 31, 800, 600}) && mac.wins[2].r == (Rect{2560 + 848, 31, 1000, 700}));
    CHECK(mac.wins[3].r == (Rect{50, 60, 400, 300}));
    CHECK(p.assigned(1) && p.assigned(2) && !p.assigned(3) && p.clean(1) && p.clean(2));
    // Steady state: nothing more is asked over many lists.
    moves = 0; run(p, mac, t, 50, in, &moves);
    CHECK(moves == 0);
    // The app grows window 1 into window 2: 1 moves away (2 keeps its place), never an overlap after settling.
    mac.wins[1].r.w = 1200;
    run(p, mac, t, 6, in);
    CHECK(mac.wins[2].r == (Rect{2560 + 848, 31, 1000, 700}));
    CHECK(!overlaps(mac.wins[1].r, mac.wins[2].r, 48) && contains(in.area, mac.wins[1].r));
    // A new window of app 100 cascades onto window 2 (macOS opens it on display 1): window 2 is not clean meanwhile.
    mac.wins[4] = win(4, 100, {mac.wins[2].r.x + 29, mac.wins[2].r.y + 29, 600, 400}, false);
    p.plan(t += 100, mac.list(), in);
    CHECK(!p.clean(2));
    p.set_state(4, {false, false, false, "AXStandardWindow"});
    run(p, mac, t, 6, in);
    CHECK(p.clean(2) && p.clean(4) && !overlaps(mac.wins[4].r, mac.wins[2].r, 48));
    // A busy pointer moves nothing.
    auto busy = in; busy.pointer_busy = true;
    mac.wins[5] = win(5, 500, {10, 40, 300, 300}); p.set_state(5, {false, false, false, "AXStandardWindow"});
    moves = 0; run(p, mac, t, 3, busy, &moves);
    CHECK(moves == 0);
    run(p, mac, t, 3, in);
    CHECK(contains(in.area, mac.wins[5].r));
    // Closed: its memory and slot go.
    mac.wins.erase(5);
    run(p, mac, t, 2, in);
    CHECK(!p.assigned(5));
    // macOS fullscreen on the canvas: FULLSCREEN 0 first (the fake brings it back to display 0), not a home move.
    p.set_state(2, {true, false, false, "AXStandardWindow"});
    std::vector<Move> mv = p.plan(t += 100, mac.list(), in);
    bool exit_fs = false;
    for (auto& m : mv) exit_fs |= m.kind == Move::ExitFullscreen && m.wid == 2;
    CHECK(exit_fs && !p.assigned(2));
    // A window that becomes too big for the canvas goes home (its first frame, on display 0).
    p.set_state(2, {false, false, false, "AXStandardWindow"});
    run(p, mac, t, 4, in);
    mac.wins[4].r = {2560, 31, 2600, 1000};    // the app made it wider than the canvas (it now runs off its right edge)
    mv = p.plan(t += 2000, mac.list(), in);
    bool home = false;
    for (auto& m : mv) if (m.wid == 4 && m.kind == Move::Home) { home = true; CHECK(m.to.x + m.to.w <= 2560); }
    CHECK(home && !p.assigned(4));
    // WSM's own fullscreen (green button / F11): WSM moves the window to display 0 itself; no home move meanwhile.
    run(p, mac, t, 6, in);
    CHECK(p.assigned(1) && contains(in.area, mac.wins[1].r));
    mac.wins[1].host_fullscreen = true;
    mv = p.plan(t += 2000, mac.list(), in);
    for (auto& m : mv) CHECK(m.wid != 1);
    CHECK(!p.assigned(1));
}

// Safari opens on the canvas display while the canvas is full: it must not stay there covering the windows that fit.
static void test_planner_full_canvas() {
    Planner p;
    FakeMac mac;
    auto in = inputs();
    mac.wins[1] = win(1, 100, {2560, 31, 723, 625});
    mac.wins[2] = win(2, 200, {3331, 31, 1700, 1000});
    mac.wins[3] = win(3, 300, {2560 + 100, 800, 1500, 600});       // does not fit beside the others: no slot
    for (uint32_t w : {1u, 2u, 3u}) p.set_state(w, {false, false, false, "AXStandardWindow"});
    int64_t t = 0;
    run(p, mac, t, 12, in);
    CHECK(p.assigned(1) && p.assigned(2) && !p.assigned(3));
    CHECK(!overlaps(mac.wins[3].r, in.canvas_bounds));              // sent to display 0
    CHECK(p.clean(1) && p.clean(2));
    // Steady: no flapping once it is home.
    int moves = 0; run(p, mac, t, 30, in, &moves);
    CHECK(moves == 0);
    // Room again (window 2 closes): it takes the free slot.
    mac.wins.erase(2);
    run(p, mac, t, 12, in);
    CHECK(p.assigned(3) && contains(in.area, mac.wins[3].r));
}

static void test_planner_refusal_and_teardown() {
    Planner p;
    FakeMac mac;
    auto in = inputs();
    mac.wins[7] = win(7, 70, {100, 100, 723, 500});
    p.set_state(7, {false, false, false, "AXStandardWindow"});
    // An app that keeps the window off its slot (the fake clamps x somewhere else): after 3 refusals it stays put.
    int asked = 0;
    int64_t t = 0;
    for (int i = 0; i < 60; ++i) {
        t += 100;
        for (const Move& m : p.plan(t, mac.list(), in)) {
            ++asked;
            p.placed(m.wid, m, false, {}, t);
        }
    }
    CHECK(asked == 3 && !p.assigned(7) && p.why(7).find("refused") != std::string::npos);

    Planner q;
    FakeMac mac2;
    mac2.wins[1] = win(1, 1, {100, 120, 800, 600});
    mac2.wins[2] = win(2, 2, {2700, 300, 500, 400});         // born on the canvas (a new window opened there)
    q.set_state(1, {false, false, false, "AXStandardWindow"});
    q.set_state(2, {false, false, false, "AXStandardWindow"});
    int64_t t2 = 0;
    run(q, mac2, t2, 5, in);
    std::vector<Move> back = q.teardown(mac2.list(), in.canvas_bounds, in.home);
    CHECK(back.size() == 2);
    for (const Move& m : back) {
        CHECK(m.kind == Move::Home && contains(in.home, m.to));
        if (m.wid == 1) CHECK(m.to == (Rect{100, 120, 800, 600}));            // its first frame
        if (m.wid == 2) CHECK(m.to.x == 40 && m.to.y == 51 && m.to.w == 500);  // the home corner, same size
    }
    // moving() covers the time WSM moves a window (so the Windows window does not follow).
    Planner r;
    FakeMac mac3;
    mac3.wins[1] = win(1, 1, {100, 120, 800, 600});
    r.set_state(1, {false, false, false, "AXStandardWindow"});
    auto m = r.plan(1000, mac3.list(), in);
    CHECK(m.size() == 1 && r.moving(1, 1001) && r.moving(1, 3999) && !r.moving(1, 4001));
    Rect a; mac3.apply(m[0], a); r.placed(1, m[0], true, a, 1200);
    CHECK(r.moving(1, 2600) && !r.moving(1, 2701));
    // need_state skips menus, sheets and system UI; stops at max.
    std::vector<WinFacts> ws;
    for (uint32_t i = 1; i <= 10; ++i) ws.push_back(win(i + 100, i, {0, 0, 100, 100}, false));
    ws[0].layer = 25; ws[1].owner_wid = 3; ws[2].owner = "Dock";
    auto ns = Planner().need_state(ws, 4);
    CHECK(ns.size() == 4 && ns[0] == 104);
}

static void test_pointer_tracker() {
    PointerTracker p;
    auto ds = two();
    auto s = p.to(ds, 2600, 200);
    CHECK(s.warp && s.display == 1 && s.ax == abs_value(40, 2560) && s.nudge_x != s.ax);
    s = p.to(ds, 2700, 300);
    CHECK(!s.warp && s.display == 1);
    s = p.to(ds, 100, 100);
    CHECK(s.warp && s.display == 0);
    s = p.to(ds, 101, 100);
    CHECK(!s.warp);
    p.unknown();
    CHECK(p.to(ds, 101, 100).warp);
    CHECK(p.to(ds, 0, 0).nudge_x == abs_value(0, 2560) + 64);
}

static void test_protocol() {
    using namespace wsm::runtime::winshot;
    CHECK(hello_canvas("HELLO v3 perm=granted backend=sckstream ax=granted lz4 canvas=1"));
    CHECK(hello_canvas("HELLO v3 perm=granted canvas=1 ax=granted"));
    CHECK(!hello_canvas("HELLO v3 perm=granted backend=sckstream ax=granted lz4"));
    CHECK(!hello_canvas("HELLO v3 canvas=10"));
    CHECK(warp_command(2600, 200) == "WARP 2600 200" && warp_command(-5, 0) == "WARP -5 0" && warp_command(40000, 0).empty());
    CHECK(winstate_command(64) == "WINSTATE 64" && winstate_command(0).empty());
    CHECK(fullscreen_command(64, false) == "FULLSCREEN 64 0");
    auto w = parse_warp_reply("WARPED 2600 200");
    CHECK(w.kind == WarpReply::Warped && w.x == 2600 && w.y == 200);
    CHECK(parse_warp_reply("WARPED 2600").kind == WarpReply::None && parse_warp_reply("WARPED 1 2 ").kind == WarpReply::None);
    CHECK(parse_warp_reply("ERR warp failed").kind == WarpReply::Error);
    CHECK(parse_warp_reply("ERR unknown command: WARP").kind == WarpReply::Error);
    CHECK(parse_warp_reply("ERR unknown command: WARPX").kind == WarpReply::None);
    CHECK(parse_warp_reply("PLACED 1 2 3 4 5").kind == WarpReply::None);
    {   // head 1 is main id + 1 wherever macOS puts it (a plugged head 2 can take the slot right of the main display)
        Display m; m.id = 100; m.bounds = {0, 0, 2560, 1440}; m.main = true;
        Display h1; h1.id = 101; h1.bounds = {5120, 0, 2560, 1440};
        Display h2; h2.id = 102; h2.bounds = {2560, 0, 1920, 1080};
        CHECK(canvas_index({m, h2, h1}) == 2 && canvas_index({m, h1, h2}) == 1);
        h1.id = 777;                                                                  // unknown numbering: the old rule (right of main, tops aligned)
        CHECK(canvas_index({m, h1, h2}) == 2);
    }
    // multi display: ARRANGE
    CHECK(hello_arrange("HELLO v3 perm=granted canvas=1 winbtn=1 arrange=1") && !hello_arrange("HELLO v3 canvas=1 winbtn=1") && !hello_arrange("HELLO arrange=10"));
    CHECK(arrange_command({{836014528, 0, 0}, {836014530, 2560, -30}}) == "ARRANGE 836014528,0,0;836014530,2560,-30");
    CHECK(arrange_command({}).empty() && arrange_command({{0, 1, 1}}).empty() && arrange_command({{5, 99999, 0}}).empty());
    CHECK(parse_arrange_reply("ARRANGED 3").kind == ArrangeReply::Arranged && parse_arrange_reply("ARRANGED 3").n == 3);
    CHECK(parse_arrange_reply("ARRANGED").kind == ArrangeReply::None && parse_arrange_reply("ARRANGED x").kind == ArrangeReply::None);
    CHECK(parse_arrange_reply("ERR arrange display 5 refused").kind == ArrangeReply::Error && parse_arrange_reply("ERR unknown command: ARRANGE").kind == ArrangeReply::Error);

    // DISPLAYS: the guest's formatter -> the host's parser.
    wsm_canvas_display gd[2] = {{836014528ul, 0, 0, 2560, 1440, 1.0, 1}, {4294967295ul, 2560, 0, 2560, 1440, 1.0, 0}};
    char buf[512];
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, gd, 2) > 0);
    CHECK(std::string(buf) == "DISPLAYS 2 836014528,0,0,2560,1440,1,1;4294967295,2560,0,2560,1440,1,0");
    std::vector<DisplayInfo> ds;
    CHECK(parse_displays_reply(buf, ds) && ds.size() == 2 && ds[0].main && !ds[1].main && ds[1].x == 2560 && ds[1].id == 4294967295u);
    gd[1].scale = 1.5; gd[1].x = -1920;
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, gd, 2) > 0 && parse_displays_reply(buf, ds) && ds[1].scale == 1.5 && ds[1].x == -1920);
    gd[1].scale = 0.75;
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, gd, 2) > 0 && parse_displays_reply(buf, ds) && ds[1].scale == 0.75);
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, gd, 0) > 0 && std::string(buf) == "DISPLAYS 0" && parse_displays_reply(buf, ds) && ds.empty());
    CHECK(wsm_canvas_format_displays(buf, 20, gd, 2) == -1);          // does not fit: nothing half-written is used
    CHECK(!parse_displays_reply("DISPLAYS 2 1,0,0,10,10,1,1", ds));    // count mismatch
    CHECK(!parse_displays_reply("DISPLAYS 1 1,0,0,10,10,1,2", ds));
    CHECK(!parse_displays_reply("DISPLAYS 1 1,0,0,0,10,1,1", ds));     // empty display
    CHECK(!parse_displays_reply("DISPLAYS 1 1,0,0,10,10,abc,1", ds));
    CHECK(!parse_displays_reply("DISPLAYS 1 1,0,0,10,10,1", ds));
    CHECK(!parse_displays_reply("DISPLAYS 1 1,0,0,10,10,1,1;", ds));
    CHECK(!parse_displays_reply("DISPLAYS 17", ds) && !parse_displays_reply("DISPLAYSX", ds));
    std::vector<Display> conv;
    CHECK(parse_displays_reply("DISPLAYS 2 836014528,0,0,2560,1440,1,1;836014529,2560,0,2560,1440,1,0", ds));
    for (auto& d : ds) conv.push_back({d.id, {d.x, d.y, d.w, d.h}, d.scale, d.main});
    CHECK(conv == two());

    // WINSTATE
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 64, 0, 0, "AXStandardWindow", 0) > 0);
    auto ws = parse_winstate_reply(buf);
    CHECK(ws.kind == WinStateReply::State && ws.wid == 64 && !ws.fullscreen && ws.role == "AXStandardWindow");
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 9, 1, 1, "AX Dialog\"; rm", 1) > 0);
    ws = parse_winstate_reply(buf);
    CHECK(ws.kind == WinStateReply::State && ws.fullscreen && ws.minimized && ws.modal && ws.role == "AXDialogrm");
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 9, 0, 0, nullptr, 0) > 0 && parse_winstate_reply(buf).role == "none");
    ws = parse_winstate_reply("ERR winstate 64 no such window");
    CHECK(ws.kind == WinStateReply::Error && ws.wid == 64 && ws.why == "no such window");
    CHECK(parse_winstate_reply("WINSTATE 64 fullscreen=2 minimized=0 role=X modal=0").kind == WinStateReply::None);
    CHECK(parse_winstate_reply("WINSTATE 64 fullscreen=0 minimized=0 modal=0").kind == WinStateReply::None);
    CHECK(parse_winstate_reply("WINSTATE 0 fullscreen=0 minimized=0 role=X modal=0").kind == WinStateReply::None);
    // FULLSCREEN
    auto fs = parse_fullscreen_reply("FULLSCREEN 64 0");
    CHECK(fs.kind == FullscreenReply::Done && fs.wid == 64 && !fs.on);
    CHECK(parse_fullscreen_reply("FULLSCREEN 64 2").kind == FullscreenReply::None);
    CHECK(parse_fullscreen_reply("ERR fullscreen 64 not found").kind == FullscreenReply::Error);

    // Guest argument parsers.
    long x = 0, y = 0; unsigned long wid = 0; int on = 0;
    const char* a1[2] = {"2600", "-31"};
    CHECK(wsm_canvas_parse_warp(a1, 2, &x, &y) == 0 && x == 2600 && y == -31);
    const char* a2[2] = {"99999", "0"};
    CHECK(wsm_canvas_parse_warp(a2, 2, &x, &y) == -1 && wsm_canvas_parse_warp(a1, 1, &x, &y) == -1);
    const char* a3[1] = {"64"};
    CHECK(wsm_canvas_parse_wid(a3, 1, &wid) == 0 && wid == 64);
    const char* a4[2] = {"64", "1"};
    CHECK(wsm_canvas_parse_fullscreen(a4, 2, &wid, &on) == 0 && on == 1);
    const char* a5[2] = {"64", "yes"};
    CHECK(wsm_canvas_parse_fullscreen(a5, 2, &wid, &on) == -1);
}

static void test_input_batches() {
    std::deque<std::string> q{"M{\"a\":1}", "M{\"a\":2}", "P2600 200 448 1400", "M{\"a\":3}", "E{\"b\":1}"};
    auto b = synchronized_input_batches(q);
    CHECK(b.size() == 3);
    CHECK(b[0] == "{\"a\":2}");                          // the move before the warp, on the old display
    CHECK(b[1] == "P2600 200 448 1400");                 // the warp, kept whole and in order
    CHECK(b[2] == "{\"a\":3},{\"b\":1}");
    int gx, gy, nx, ay;
    CHECK(parse_warp_item(b[1], gx, gy, nx, ay) && gx == 2600 && gy == 200 && nx == 448 && ay == 1400);
    CHECK(parse_warp_item("P-5 0 1 2", gx, gy, nx, ay) && gx == -5);
    CHECK(!parse_warp_item("P1 2 3", gx, gy, nx, ay) && !parse_warp_item("{\"x\":1}", gx, gy, nx, ay) && !parse_warp_item("P1 2 3 4 ", gx, gy, nx, ay));
    // No 'P' item: unchanged behaviour.
    std::deque<std::string> q2{"M{\"a\":1}", "E{\"b\":1}", "M{\"a\":2}"};
    auto b2 = synchronized_input_batches(q2);
    CHECK(b2.size() == 2 && b2[0] == "{\"a\":1},{\"b\":1}" && b2[1] == "{\"a\":2}");
}

static void test_api() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("wsm_canvas_api_" + std::to_string(std::random_device{}()));
    const std::string root = dir.string();
    int code = 0;
    std::string json;
    bool listening = false;
    auto vnc = [&] { return listening; };
    auto state = [] { return std::string("{\"state\":\"off\"}"); };
    CHECK(!handle_api("GET", "/api/settings/other", "", root, vnc, state, code, json));
    // No file: the default (auto); without the head-1 VNC server a restart is needed (screendumps meanwhile).
    CHECK(handle_api("GET", "/api/settings/canvas-display", "", root, vnc, state, code, json) && code == 200);
    CHECK(json.find("\"mode\":\"auto\"") != std::string::npos && json.find("\"restart_needed\":true") != std::string::npos);
    CHECK(json.find("\"state\":{\"state\":\"off\"}") != std::string::npos);
    // Auto without the head-1 VNC server: saved, restart needed (screendumps meanwhile).
    CHECK(handle_api("POST", "/api/settings/canvas-display", "{\"mode\":\"auto\"}", root, vnc, state, code, json) && code == 200);
    CHECK(load_settings(root).mode == Mode::Auto && json.find("\"restart_needed\":true") != std::string::npos);
    listening = true;
    CHECK(handle_api("GET", "/api/settings/canvas-display", "", root, vnc, state, code, json));
    CHECK(json.find("\"restart_needed\":false") != std::string::npos && json.find("\"vnc_head1\":true") != std::string::npos);
    // Partial update keeps the rest; screendump never needs a restart.
    listening = false;
    CHECK(handle_api("POST", "/api/settings/canvas-display", "{\"source\":\"screendump\",\"gap\":64}", root, vnc, state, code, json));
    const Settings s = load_settings(root);
    CHECK(s.mode == Mode::Auto && s.source == SourceKind::Screendump && s.gap == 64 && json.find("\"restart_needed\":false") != std::string::npos);
    // Bad values: 400, file unchanged.
    CHECK(handle_api("POST", "/api/settings/canvas-display", "{\"mode\":\"sometimes\"}", root, vnc, state, code, json) && code == 400);
    CHECK(load_settings(root) == s);
    CHECK(handle_api("DELETE", "/api/settings/canvas-display", "", root, vnc, state, code, json) && code == 405);
    // A broken file reads as the defaults.
    std::ofstream(settings_path(root), std::ios::trunc) << "{not json";
    CHECK(load_settings(root) == Settings{});
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int main() {
    test_rects_and_displays();
    test_clamp();
    test_crop();
    test_abs();
    test_classify();
    test_layout_basic();
    test_layout_overflow_and_limits();
    test_layout_random();
    test_settings_and_args();
    test_qmp_texts();
    test_machine();
    test_planner();
    test_planner_full_canvas();
    test_planner_refusal_and_teardown();
    test_pointer_tracker();
    test_protocol();
    test_input_batches();
    test_api();
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "canvas display: layout, clamps, crops, pointer mapping, classification, state machine, planner, protocol verified.\n";
}
