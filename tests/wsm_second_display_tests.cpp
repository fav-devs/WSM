#include "wsm/second_display.hpp"
#include <iostream>
using namespace wsm::runtime::sd;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    Settings s; CHECK(!s.enabled && extra_args(s).empty());
    Settings t;
    CHECK(from_json("{\"enabled\":true,\"monitor\":2,\"width\":100,\"height\":99999}", s, t));
    CHECK(t.enabled && t.monitor == 2 && t.width == 640 && t.height == 8192);
    CHECK(from_json("{\"width\":1280}", s, t) && t.width == 0 && t.height == 0);          // one without the other is dropped
    CHECK(from_json("{\"monitor\":99}", s, t) && t.monitor == 15); CHECK(!from_json("x", s, t));
    Settings u; CHECK(from_json(to_json(t), s, u) && u == t);
    t.enabled = true;
    CHECK(extra_args(t) == "-global reims-graphics-pci.displays=2 -vnc 127.0.0.1:16,display=gfx,head=1");
    CHECK(args_need_update("-vnc 127.0.0.1:15,display=gfx", t) && !args_need_update("-vnc 127.0.0.1:15,display=gfx", s));
    CHECK(args_need_update(extra_args(t), s) && !args_need_update(extra_args(t), t));

    std::vector<Rect> one = {{0, 0, 1920, 1080, true}};
    CHECK(pick_monitor(one, 0, -1) == -1);
    std::vector<Rect> three = {{0, 0, 1920, 1080, true}, {1920, 0, 2560, 1440, false}, {-1920, 0, 1920, 1080, false}};
    CHECK(pick_monitor(three, 0, -1) == 1);                  // to the right of head 0
    CHECK(pick_monitor(three, 1, -1) == 0 || pick_monitor(three, 1, -1) == 2);   // nothing to the right: another one
    CHECK(pick_monitor(three, 0, 2) == 2); CHECK(pick_monitor(three, 0, 0) == 1);   // explicit wins unless it is head 0's monitor
    CHECK(pick_monitor(three, 0, 7) == 1);

    Heads h; h.w0 = 1920; h.h0 = 1080; h.w1 = 1280; h.h1 = 720;
    CHECK(total_width(h) == 3200 && total_height(h) == 1080);
    auto p = head_at_global(h, 1919, 5); CHECK(p.head == 0 && p.x == 1919);
    p = head_at_global(h, 1920, 5); CHECK(p.head == 1 && p.x == 0 && p.y == 5);
    p = head_at_global(h, 99999, 99999); CHECK(p.head == 1 && p.x == 1279 && p.y == 719);
    p = head_at_global(h, -5, -5); CHECK(p.head == 0 && p.x == 0 && p.y == 0);
    int gx, gy; to_global(h, {1, 10, 20}, gx, gy); CHECK(gx == 1930 && gy == 20);
    auto a = abs_per_head(h, {1, 1279, 719}); CHECK(a.head == 1 && a.x == kAbsMax && a.y == kAbsMax);
    a = abs_per_head(h, {0, 0, 0}); CHECK(a.head == 0 && a.x == 0 && a.y == 0);
    a = abs_global(h, {1, 0, 0}); CHECK(a.head == 0 && a.x == 1920 * kAbsMax / 3199);
    a = abs_global(h, {1, 1279, 0}); CHECK(a.x == kAbsMax);
    auto w = window_to_head(1, 639, 359, 1280, 720, h); CHECK(w.head == 1 && w.x == 639 * 1279 / 1279 && w.y == 359);
    w = window_to_head(0, 959, 539, 1920 / 2, 1080 / 2, h); CHECK(w.x == 959 * 1919 / 959 || w.x == 1919);
    auto hs = heads_for(Settings{true, -1, 0, 0}, 2560, 1440); CHECK(hs.w1 == 2560 && hs.h1 == 1440);
    hs = heads_for(Settings{true, -1, 1280, 720}, 2560, 1440); CHECK(hs.w1 == 1280 && hs.w0 == 2560);

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "second display logic (settings, args, monitor pick, pointer routing) verified.\n";
}
