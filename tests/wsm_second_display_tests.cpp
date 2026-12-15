#include "wsm/second_display.hpp"
#include <iostream>
using namespace wsm::runtime::sd;
namespace gd = wsm::runtime::gd;
namespace cv = wsm::runtime::canvas;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    // ---- settings
    Settings s; CHECK(!s.enabled() && extra_args(s).empty() && s.count == 1);
    Settings t; std::string err;
    CHECK(from_json("{\"mode\":\"on\",\"count\":2,\"main_monitor\":1,\"displays\":[{\"monitor\":2,\"width\":1920,\"height\":1080},{\"width\":100,\"height\":99999}]}", s, t, &err));
    CHECK(t.mode == Mode::On && t.count == 2 && t.main_monitor == 1 && t.extra[0].monitor == 2 && t.extra[0].width == 1920 && t.extra[0].height == 1080);
    CHECK(t.extra[1].width == 640 && t.extra[1].height == 8192);
    CHECK(from_json("{\"displays\":[{\"width\":1280}]}", s, t) && t.extra[0].width == 0 && t.extra[0].height == 0);   // one without the other is dropped
    CHECK(from_json("{\"count\":9}", s, t) && t.count == 2); CHECK(from_json("{\"count\":0}", s, t) && t.count == 1);
    CHECK(from_json("{\"enabled\":true}", s, t) && t.mode == Mode::Auto);                                          // the first version's switch
    CHECK(from_json("{\"mode\":false}", s, t) && t.mode == Mode::Off);
    CHECK(!from_json("{\"mode\":\"sometimes\"}", s, t, &err) && !err.empty()); CHECK(!from_json("x", s, t)); CHECK(!from_json("{\"displays\":3}", s, t));
    Settings u; CHECK(from_json(to_json(t), s, u) && u == t);
    t = Settings{}; CHECK(from_json(to_json(t), s, u) && u == t);

    // ---- QEMU arguments: only heads 2 and 3, never head 1 (the canvas owns it)
    t = Settings{}; t.mode = Mode::Auto; t.count = 1;
    CHECK(extra_args(t) == "-vnc 127.0.0.1:17,display=gfx,head=2");
    t.count = 2; CHECK(extra_args(t) == "-vnc 127.0.0.1:17,display=gfx,head=2 -vnc 127.0.0.1:18,display=gfx,head=3");
    CHECK(vnc_port(2) == 5917 && vnc_port(3) == 5918 && head_of_extra(0) == 2 && head_of_extra(1) == 3);
    const std::string base = "-vnc 127.0.0.1:15,display=gfx -vnc 127.0.0.1:16,display=gfx,head=1";
    CHECK(args_need_update(base, t) && !args_need_update(base + " " + extra_args(t), t));
    CHECK(!args_need_update(base, Settings{}) && args_need_update(base + " " + extra_args(t), Settings{}));
    t.count = 1; CHECK(args_need_update(base + " -vnc 127.0.0.1:18,display=gfx,head=3", t) && !args_need_update(base + " " + extra_args(t), t));
    CHECK(!args_present(base, 2) && args_present(base + " " + extra_args(t), 2));   // head=1 is not head=2

    // ---- monitors -> heads (the owner's three monitors)
    std::vector<Rect> three = {{0, 0, 2560, 1440, true}, {2560, 0, 1920, 1080, false}, {4480, 0, 1920, 1080, false}};
    t = Settings{}; t.mode = Mode::On; t.count = 2;
    auto a = assign(three, -1, t); CHECK(a.main == 0 && a.monitors == std::vector<int>({1, 2}));     // the default: the primary monitor (0 here) = head 0, then 1 -> head 2, 2 -> head 3
    a = assign(three, 1, t); CHECK(a.main == 1 && a.monitors == std::vector<int>({0, 2}));            // the request named monitor 1: the others follow in order
    t.main_monitor = 2; a = assign(three, -1, t); CHECK(a.main == 2 && a.monitors == std::vector<int>({0, 1}));
    a = assign(three, 1, t); CHECK(a.main == 1);                                                      // an explicit request wins over the setting
    t.main_monitor = -1; t.extra[0].monitor = 2; a = assign(three, 0, t); CHECK(a.monitors == std::vector<int>({2, 1}));   // explicit first, auto takes the rest
    t.extra[0].monitor = 0; a = assign(three, 0, t); CHECK(a.monitors == std::vector<int>({1, 2}));       // head 0's monitor is never reused
    t.extra[0].monitor = 9; a = assign(three, 0, t); CHECK(a.monitors == std::vector<int>({1, 2}));       // invalid index: automatic
    std::vector<Rect> two(three.begin(), three.begin() + 2);
    a = assign(two, -1, t); CHECK(a.monitors == std::vector<int>({1}));                                   // fewer monitors than extra displays
    std::vector<Rect> one(three.begin(), three.begin() + 1);
    a = assign(one, -1, t); CHECK(a.main == 0 && a.monitors.empty());
    CHECK(assign({}, -1, t).main == -1);
    std::vector<Rect> prim = {{0, 0, 1920, 1080, false}, {1920, 0, 1920, 1080, true}};
    Settings ps; a = assign(prim, -1, ps); CHECK(a.main == 1 && a.monitors == std::vector<int>({0}));

    // The owner's PC enumerates its monitors as right 1080p, left 1080p, primary 1440p: head 0 is the primary, the others follow by index.
    std::vector<Rect> owner = {{2560, 360, 1920, 1080, false}, {-1920, -173, 1920, 1080, false}, {0, 0, 2560, 1440, true}};
    t = Settings{}; t.mode = Mode::On; t.count = 2; a = assign(owner, -1, t);
    CHECK(a.main == 2 && a.monitors == std::vector<int>({0, 1}));
    auto op = arrange(owner, a, {2560, 1440}, {{1920, 1080}, {1920, 1080}});          // head 3 (left monitor), head 0, head 2 (right monitor)
    CHECK(op.size() == 3 && op[0].head == 3 && op[0].x == -1920 && op[0].y == -173 + 0 && op[1].head == 0 && op[1].x == 0 && op[2].head == 2 && op[2].x == 2560 && op[2].y == 360);

    // ---- sizes
    std::vector<gd::Monitor> gm = {{2560, 1440, 1.0f, true}, {1920, 1080, 1.0f, false}, {3840, 2160, 1.5f, false}};
    Settings z; z.mode = Mode::On;
    auto sz = size_for(z, 0, 1, gm, {1280, 720}); CHECK(sz.w == 1920 && sz.h == 1080);                   // the monitor's pixels
    sz = size_for(z, 0, 2, gm, {1280, 720}); CHECK(sz.w == 2560 && sz.h == 1440);                        // 150 %: its size in points
    sz = size_for(z, 0, 7, gm, {1280, 720}); CHECK(sz.w == 1280 && sz.h == 720);                         // no such monitor: fallback
    z.extra[0].width = 2562; z.extra[0].height = 1442; sz = size_for(z, 0, 1, gm, {1, 1}); CHECK(sz.w == 2562 && sz.h == 1442);
    z.extra[0].width = 3000; z.extra[0].height = 1700; sz = size_for(z, 0, 1, gm, {1, 1}); CHECK(sz.w == 3000);  // even sizes kept
    gd::Choice h0{2560, 1440, ""}; Size ex[2] = {{1920, 1080}, {1920, 1200}};
    CHECK(resolution_value(h0, ex, 2) == "2560x1440,2560x1440,1920x1080,1920x1200");
    CHECK(resolution_value(h0, ex, 1) == "2560x1440,2560x1440,1920x1080,1920x1080");                    // four values, always (the device refuses another count)
    CHECK(resolution_value(gd::Choice{}, ex, 1) == "1920x1080,1920x1080,1920x1080,1920x1080");         // device default head 0
    CHECK(resolution_arg("1x2") == "-global reims-graphics-pci.resolution=1x2");
    CHECK(current_resolution("\"-global\",\n\"reims-graphics-pci.resolution=2560x1440,2560x1440,1920x1080,1920x1080\",\n\"-device\"") == "2560x1440,2560x1440,1920x1080,1920x1080");
    CHECK(current_resolution("-global reims-graphics-pci.resolution=2560x1440 -device x") == "2560x1440");
    CHECK(current_resolution("-vnc x").empty());

    // ---- arrangement mirrors the Windows layout
    std::vector<Size> es = {{1920, 1080}, {1920, 1080}};
    t = Settings{}; t.count = 2; a = assign(three, 0, t);
    auto pl = arrange(three, a, {2560, 1440}, es);
    CHECK(pl.size() == 3 && pl[0].head == 0 && pl[0].x == 0 && pl[0].y == 0);
    CHECK(pl[1].head == 2 && pl[1].x == 2560 && pl[1].y == 0 && pl[2].head == 3 && pl[2].x == 4480 && pl[2].y == 0);
    // Windows: left monitor is the extra one, main in the middle, with a vertical offset of 300 for the right one
    std::vector<Rect> odd = {{0, 100, 1920, 1080, false}, {1920, 0, 2560, 1440, true}, {4480, 300, 1920, 1080, false}};
    t.main_monitor = 1; a = assign(odd, -1, t);                                                          // extras: monitors 0 and 2
    pl = arrange(odd, a, {2560, 1440}, es);
    CHECK(pl.size() == 3 && pl[0].head == 2 && pl[0].x == -1920 && pl[0].y == 100 && pl[1].head == 0 && pl[1].x == 0 && pl[1].y == 0);
    CHECK(pl[2].head == 3 && pl[2].x == 2560 && pl[2].y == 300);
    std::vector<Rect> far = {{0, 0, 2560, 1440, true}, {2560, 5000, 1920, 1080, false}};                // detached vertically: kept touching
    t.main_monitor = -1; t.count = 1; a = assign(far, 0, t);
    pl = arrange(far, a, {2560, 1440}, {{1920, 1080}});
    CHECK(pl[1].y == 1440 - 120 && pl[1].x == 2560);

    // ---- pointer routing over the helper's DISPLAYS (ids are main + head; macOS may reorder the positions)
    auto D = [](uint32_t id, int x, int y, int w, int h, bool main) { cv::Display d; d.id = id; d.bounds = {x, y, w, h}; d.main = main; return d; };
    std::vector<cv::Display> ds = {D(836014528, 0, 0, 2560, 1440, true), D(836014529, 5120, 0, 2560, 1440, false), D(836014530, 2560, 0, 1920, 1080, false)};
    CHECK(display_of_head(ds, 0) == 0 && display_of_head(ds, 1) == 1 && display_of_head(ds, 2) == 2 && display_of_head(ds, 3) == -1);
    int gx = 0, gy = 0;
    CHECK(global_point(ds, 2, 0, 0, gx, gy) && gx == 2560 && gy == 0);
    CHECK(global_point(ds, 2, 32767, 32767, gx, gy) && gx == 2560 + 1919 && gy == 1079);
    CHECK(global_point(ds, 2, 16384, 16384, gx, gy) && gx == 2560 + 960 && gy == 540);
    CHECK(!global_point(ds, 3, 0, 0, gx, gy));
    // the tracker warps only when the head changes, and the value on the display matches the picture position
    cv::PointerTracker pt;
    global_point(ds, 2, 16384, 16384, gx, gy);
    auto st = pt.to(ds, gx, gy); CHECK(st.warp && st.display == 2 && std::abs(st.ax - 16384) <= 40);
    global_point(ds, 2, 100, 100, gx, gy); st = pt.to(ds, gx, gy); CHECK(!st.warp);
    global_point(ds, 0, 100, 100, gx, gy); st = pt.to(ds, gx, gy); CHECK(st.warp && st.display == 0);

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "multi display logic (settings, heads 2/3 args, monitor assignment, sizes, arrangement, pointer routing) verified.\n";
}
