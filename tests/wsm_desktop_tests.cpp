#include "wsm/desktop_api.hpp"
#include "wsm/desktop_input.hpp"
#include "wsm/desktop_layout.hpp"

#include <cmath>
#include <iostream>
#include <vector>

using namespace wsm::runtime::desktop;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static bool near(float a, float b, float e = 0.51f) { return std::fabs(a - b) <= e; }

int main() {
    // ---- layout: 1920x1080 guest in various client areas
    { auto d = compute_dest(1920, 1080, 1920, 1080, ScaleMode::Fit); CHECK(d.x == 0 && d.y == 0 && d.w == 1920 && d.h == 1080); }
    { auto d = compute_dest(2560, 1440, 1920, 1080, ScaleMode::Fit); CHECK(d.x == 0 && d.y == 0 && near(d.w, 2560) && near(d.h, 1440)); }
    { auto d = compute_dest(1920, 1200, 1920, 1080, ScaleMode::Fit); CHECK(d.x == 0 && d.w == 1920 && d.h == 1080 && d.y == 60); }                 // 16:10 -> bars top/bottom
    { auto d = compute_dest(3440, 1440, 1920, 1080, ScaleMode::Fit); CHECK(near(d.h, 1440) && near(d.w, 2560) && d.x == 440 && d.y == 0); }         // 21:9 -> bars left/right
    { auto d = compute_dest(1280, 1024, 1920, 1080, ScaleMode::Fit); CHECK(near(d.w, 1280) && near(d.h, 720) && d.y == 152); }                      // 5:4
    { auto d = compute_dest(1920, 1200, 1920, 1080, ScaleMode::Fill); CHECK(near(d.h, 1200) && near(d.w, 2133.3f, 1.0f) && d.x < 0 && d.y == 0); }   // crop left/right
    { auto d = compute_dest(3840, 2160, 1920, 1080, ScaleMode::Integer); CHECK(d.w == 3840 && d.h == 2160 && d.x == 0 && d.y == 0); }                // exactly 2x
    { auto d = compute_dest(2560, 1440, 1920, 1080, ScaleMode::Integer); CHECK(d.w == 1920 && d.h == 1080 && d.x == 320 && d.y == 180); }           // 1x, centred
    { auto d = compute_dest(1280, 720, 1920, 1080, ScaleMode::Integer); CHECK(near(d.w, 1280) && near(d.h, 720)); }                                  // smaller: falls back to fit
    { auto d = compute_dest(2560, 1440, 1920, 1080, ScaleMode::Native); CHECK(d.w == 1920 && d.h == 1080 && d.x == 320 && d.y == 180); }
    { auto d = compute_dest(1366, 768, 1920, 1080, ScaleMode::Native); CHECK(d.w == 1920 && d.x < 0 && d.y < 0); }                                   // larger than client: cropped
    { auto d = compute_dest(0, 100, 1920, 1080, ScaleMode::Fit); CHECK(d.w == 0 && d.h == 0); }
    ScaleMode m; CHECK(parse_scale("fill", m) && m == ScaleMode::Fill); CHECK(!parse_scale("zoom", m));

    // ---- pointer mapping through the letterbox
    {
        auto d = compute_dest(1920, 1200, 1920, 1080, ScaleMode::Fit);          // bars 60 px top and bottom
        auto tl = map_pointer(d, 0, 60);   CHECK(tl.inside && tl.ax <= 9 && tl.ay <= 17);                  // first picture pixel
        auto br = map_pointer(d, 1919, 1139); CHECK(br.inside && br.ax >= kAbsMax - 9 && br.ay >= kAbsMax - 17);
        auto mid = map_pointer(d, 960, 600);  CHECK(mid.inside && std::abs(mid.ax - 16384) <= 10 && std::abs(mid.ay - 16384) <= 17);
        auto bar = map_pointer(d, 500, 10);   CHECK(!bar.inside && bar.ay == 0);                            // on the bar: clamped, not inside
        auto bar2 = map_pointer(d, 500, 1190); CHECK(!bar2.inside && bar2.ay == kAbsMax);
    }
    {
        auto d = compute_dest(3440, 1440, 1920, 1080, ScaleMode::Fit);         // pillarbox
        auto left = map_pointer(d, 100, 700); CHECK(!left.inside && left.ax == 0);
        auto in = map_pointer(d, 3440 / 2, 720); CHECK(in.inside && std::abs(in.ax - 16384) <= 10);
    }
    {
        auto d = compute_dest(1920, 1200, 1920, 1080, ScaleMode::Fill);        // cropped: the edge of the client is not the edge of the screen
        auto left = map_pointer(d, 0, 600); CHECK(left.inside && left.ax > 1000);
    }
    {
        auto d = compute_dest(3840, 2160, 1920, 1080, ScaleMode::Integer);     // 2x: client (3,3) is guest pixel (1,1)
        auto p = map_pointer(d, 3, 3); CHECK(p.inside && std::abs(p.ax - static_cast<int>(std::lround(1.75f / 1920 * kAbsMax))) <= 1);
    }

    // ---- modifiers
    CHECK(modifier_qcode(kVkLControl, ModifierMode::Windows) == "meta_l");
    CHECK(modifier_qcode(kVkRControl, ModifierMode::Windows) == "meta_r");
    CHECK(modifier_qcode(kVkLWin, ModifierMode::Windows) == "ctrl");
    CHECK(modifier_qcode(kVkLControl, ModifierMode::Mac) == "ctrl");
    CHECK(modifier_qcode(kVkLWin, ModifierMode::Mac) == "meta_l");
    CHECK(modifier_qcode(kVkRWin, ModifierMode::Mac) == "meta_r");
    CHECK(modifier_qcode(kVkMenu, ModifierMode::Windows) == "alt" && modifier_qcode(kVkRMenu, ModifierMode::Mac) == "alt_r");
    CHECK(modifier_qcode(kVkLShift, ModifierMode::Mac) == "shift" && modifier_qcode(kVkRShift, ModifierMode::Mac) == "shift_r");
    CHECK(modifier_qcode('A', ModifierMode::Windows).empty());
    ModifierMode mm; CHECK(parse_modifier_mode("mac", mm) && mm == ModifierMode::Mac); CHECK(!parse_modifier_mode("x", mm));

    // ---- events
    CHECK(key_event("a", true) == "E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"a\"}}}");
    CHECK(abs_event(1, 2).rfind("M{\"type\":\"abs\"", 0) == 0 && abs_event(1, 2).find("\"value\":2") != std::string::npos);
    CHECK(button_event(0, true).find("\"left\"") != std::string::npos);
    CHECK(button_event(1, false).find("\"right\"") != std::string::npos && button_event(1, false).find("\"down\":false") != std::string::npos);
    CHECK(button_event(2, true).find("\"middle\"") != std::string::npos);
    CHECK(button_event(3, true).find("\"side\"") != std::string::npos && button_event(4, true).find("\"extra\"") != std::string::npos);
    CHECK(button_event(5, true).empty());

    // ---- wheel
    {
        WheelAccumulator w;
        auto a = w.add(1.0f, 0);   CHECK(a.size() == 1 && a[0][0] == 'W' && a[0].find("wheel-up") != std::string::npos);
        auto b = w.add(-2.0f, 0);  CHECK(b.size() == 1 && b[0].find("wheel-down") != std::string::npos);
        int downs = 0; for (size_t at = b[0].find("\"down\":true"); at != std::string::npos; at = b[0].find("\"down\":true", at + 1)) ++downs;
        CHECK(downs == 2);
        auto c = w.add(0.4f, 0);   CHECK(c.empty());                       // precision touchpad: fractions accumulate
        auto d = w.add(0.4f, 0);   CHECK(d.empty());
        auto e = w.add(0.4f, 0);   CHECK(e.size() == 1);                   // 1.2 notches -> one, 0.2 left
        auto f = w.add(0, 1.0f);   CHECK(f.size() == 1 && f[0][0] == 'E' && f[0].find("wheel-right") != std::string::npos);
        auto g = w.add(0, -1.0f);  CHECK(g.size() == 1 && g[0].find("wheel-left") != std::string::npos);
    }


    // ---- filter choice (quality): whole-number ratios are pixel-exact, 1.33x upscales get a sharp kernel
    {
        auto d = compute_dest(2560, 1440, 1920, 1080, ScaleMode::Fit);
        CHECK(d.w == 2560 && d.h == 1440);                                    // whole pixels, no fractional edge
        CHECK(resolve_filter(Filter::Auto, d, 1920, 1080) == Filter::Bicubic);   // the owner's 1440p monitor
        auto d1 = compute_dest(1920, 1080, 1920, 1080, ScaleMode::Fit);
        CHECK(resolve_filter(Filter::Auto, d1, 1920, 1080) == Filter::Nearest);  // 1:1
        auto d2 = compute_dest(3840, 2160, 1920, 1080, ScaleMode::Fit);
        CHECK(resolve_filter(Filter::Auto, d2, 1920, 1080) == Filter::Nearest);  // 2x
        auto d3 = compute_dest(1280, 720, 1920, 1080, ScaleMode::Fit);
        CHECK(resolve_filter(Filter::Auto, d3, 1920, 1080) == Filter::Lanczos);  // downscale
        CHECK(resolve_filter(Filter::Bilinear, d, 1920, 1080) == Filter::Bilinear);   // explicit choice wins
        CHECK(resolve_filter(Filter::Auto, {}, 1920, 1080) == Filter::Bilinear);      // nothing to draw
        Filter f; CHECK(parse_filter("lanczos", f) && f == Filter::Lanczos && !parse_filter("sinc", f));
        CHECK(clamp_sharpen(2.0f) == 1.0f && clamp_sharpen(-1.0f) == 0.0f && clamp_sharpen(NAN) == 0.0f && clamp_sharpen(0.3f) == 0.3f);
    }
    // ---- monitor sets / span (the owner's three monitors)
    {
        std::vector<int> v; bool all = false;
        CHECK(parse_monitor_set("all", v, all) && all && v.empty());
        CHECK(parse_monitor_set("0,2", v, all) && !all && v.size() == 2 && v[0] == 0 && v[1] == 2);
        CHECK(parse_monitor_set("", v, all) && !all && v.empty());
        CHECK(!parse_monitor_set("0,", v, all) && !parse_monitor_set("a", v, all) && !parse_monitor_set(",1", v, all) && !parse_monitor_set("100", v, all));
        const std::vector<Rect> mons = {{0, 0, 2560, 1440}, {2560, 360, 1920, 1080}, {-1920, -173, 1920, 1080}};
        auto u = union_rect(mons);
        CHECK(u.x == -1920 && u.y == -173 && u.w == 6400 && u.h == 1613);
        auto u2 = union_rect({mons[0], mons[1]});
        CHECK(u2.x == 0 && u2.y == 0 && u2.w == 4480 && u2.h == 1440);
        CHECK(union_rect({}).w == 0);
        auto g = recommended_guest_size(2560, 1440); CHECK(g.w == 2560 && g.h == 1440);
        auto g2 = recommended_guest_size(2561, 1439); CHECK(g2.w == 2560 && g2.h == 1438);
        auto g3 = recommended_guest_size(99999, 10); CHECK(g3.w == 7680 && g3.h == 640);
    }
    // ---- fullscreen toolbar geometry and timing
    {
        for (int ui : {100, 125, 150, 200}) {
            auto l = toolbar_layout(2560, ui);
            CHECK(l.bar.x >= 0 && l.bar.x + l.bar.w <= 2560 && l.bar.y > 0);
            CHECK(std::abs((l.bar.x + l.bar.w / 2) - 1280) <= 1);              // centred
            for (int i = 0; i < kTbCount; ++i) {
                CHECK(l.btn[i].x >= 0 && l.btn[i].x + l.btn[i].w <= l.bar.w);   // inside the bar
                CHECK(l.btn[i].y >= 0 && l.btn[i].y + l.btn[i].h <= l.bar.h);
                if (i) CHECK(l.btn[i].x >= l.btn[i - 1].x + l.btn[i - 1].w);    // no overlap, in order
            }
        }
        auto l = toolbar_layout(2560, 100);
        CHECK(toolbar_hit(l, l.btn[3].x + 5, l.btn[3].y + 5) == 3 && toolbar_hit(l, -1, 0) == -1 && toolbar_hit(l, l.btn[0].x + 1, l.btn[0].y + l.btn[0].h + 1) == -1);
        CHECK(toolbar_focus_step(0, -1) == kTbCount - 1 && toolbar_focus_step(kTbCount - 1, 1) == 0 && toolbar_focus_step(2, 1) == 3);
        auto narrow = toolbar_layout(400, 100); CHECK(narrow.bar.w <= 400);

        ToolbarVisibility v;
        using In = ToolbarVisibility::In;
        CHECK(!v.update(In{1000, false, false, false}));
        CHECK(!v.update(In{1100, true, false, false}));                         // just arrived at the top edge
        CHECK(!v.update(In{1300, true, false, false}));                         // not long enough (menu bar sweep)
        CHECK(v.update(In{1500, true, false, false}));                          // rested 400 ms: shown
        CHECK(v.update(In{3000, false, false, false}));                         // 1.5 s after leaving: still there
        CHECK(!v.update(In{3600, false, false, false}));                        // > 2 s idle: hidden
        v.update(In{4000, true, false, false}); CHECK(v.update(In{4400, true, false, false}));
        CHECK(v.update(In{6000, false, true, false}) && v.update(In{9000, false, true, false}));   // hovering the bar keeps it
        CHECK(v.update(In{10000, false, false, false}) && !v.update(In{11100, false, false, false}));
        ToolbarVisibility k; k.show(1000, true);                                // keyboard-opened: stays until dismissed
        CHECK(k.visible() && k.keyboard() && k.update(In{60000, false, false, false}));
        k.hide(); CHECK(!k.visible() && !k.update(In{60001, false, false, false}));
        ToolbarVisibility c; c.update(In{1000, true, false, true}); CHECK(!c.update(In{2000, true, false, true}));   // dragging at the edge never opens it
    }

    // ---- hotkeys
    { auto h = parse_hotkey("Ctrl+Alt+M"); CHECK(h.valid && h.mods == 3 && h.vk == 'M'); }
    { auto h = parse_hotkey("ctrl+shift+f12"); CHECK(h.valid && h.mods == 6 && h.vk == 0x7B); }
    { auto h = parse_hotkey("Win+Alt+7"); CHECK(h.valid && h.mods == 9 && h.vk == '7'); }
    CHECK(!parse_hotkey("M").valid);                 // a bare key would steal typing
    CHECK(!parse_hotkey("Ctrl+Alt").valid);          // no key
    CHECK(!parse_hotkey("Ctrl+Banana").valid);
    CHECK(!parse_hotkey("").valid);

    // ---- API contract
    {
        Request r; std::string err;
        CHECK(parse_request("{}", r, err) && r.action == "open" && !r.monitor && r.scale == "fit" && r.borderless && r.modifiers == "windows");
        CHECK(parse_request("{\"action\":\"toggle\",\"monitor\":1,\"scale\":\"integer\",\"borderless\":false,\"modifiers\":\"mac\","
                            "\"capture_keys\":false,\"guest_cursor\":true,\"match_resolution\":true}", r, err));
        CHECK(r.action == "toggle" && r.monitor && *r.monitor == 1 && r.scale == "integer" && !r.borderless && r.modifiers == "mac" &&
              !r.capture_keys && r.guest_cursor && r.match_resolution);
        CHECK(parse_request("{ \"action\" : \"close\" , \"monitor\" : null }", r, err) && r.action == "close" && !r.monitor);
        CHECK(!parse_request("{\"action\":\"explode\"}", r, err) && !err.empty());
        CHECK(parse_request("{\"restart_for_profile\":true}", r, err) && r.restart_for_profile);
        CHECK(parse_request("{}", r, err) && !r.restart_for_profile);
        CHECK(!parse_request("{\"restart_for_profile\":1}", r, err));
        CHECK(!parse_request("{\"scale\":\"zoom\"}", r, err));
        CHECK(!parse_request("{\"modifiers\":\"dvorak\"}", r, err));
        CHECK(!parse_request("{\"borderless\":\"yes\"}", r, err));
        CHECK(!parse_request("{\"monitor\":-1}", r, err));
        CHECK(!parse_request("{\"monitor\":\"x\"}", r, err));
        CHECK(!parse_request("open", r, err));
        CHECK(parse_request("{}", r, err) && r.filter == "auto" && r.sharpen == 0.0 && r.span.empty() && r.toolbar);
        CHECK(parse_request("{\"filter\":\"lanczos\",\"sharpen\":0.25,\"span\":\"0,2\",\"toolbar\":false}", r, err) &&
              r.filter == "lanczos" && r.sharpen == 0.25 && r.span == "0,2" && !r.toolbar);
        CHECK(parse_request("{\"span\":\"all\"}", r, err) && r.span == "all");
        CHECK(!parse_request("{\"filter\":\"sinc\"}", r, err) && !parse_request("{\"sharpen\":2}", r, err) && !parse_request("{\"sharpen\":\"x\"}", r, err));
        CHECK(!parse_request("{\"span\":\"a,b\"}", r, err) && !parse_request("{\"toolbar\":1}", r, err));
        // Mac Mode: exclusive flag, defaulting off and tolerant of absence.
        CHECK(parse_request("{}", r, err) && !r.exclusive);
        CHECK(parse_request("{\"exclusive\":true}", r, err) && r.exclusive);
        CHECK(parse_request("{\"exclusive\":false}", r, err) && !r.exclusive);
        CHECK(!parse_request("{\"exclusive\":1}", r, err));
    }

    // ---- Mac Mode present plan (independent flip) and its label
    {
        // Independent flip only when everything lines up: Mac Mode asked, adapter supports tearing,
        // borderless-fullscreen, back buffer matches the output.
        auto p = plan_present(true, true, true, true);
        CHECK(p.flip_model && p.allow_tearing && p.sync_interval == 0);
        // Any missing precondition drops tearing (so we never pass an invalid flag to DXGI).
        CHECK(!plan_present(true, false, true, true).allow_tearing);   // adapter has no tearing support
        CHECK(!plan_present(true, true, false, true).allow_tearing);   // windowed, not fullscreen
        CHECK(!plan_present(true, true, true, false).allow_tearing);   // back buffer != output
        CHECK(!plan_present(false, true, true, true).allow_tearing);   // Mac Mode not asked
        // Even without tearing the path stays flip-model, interval 0.
        CHECK(plan_present(false, true, true, true).flip_model && plan_present(false, true, true, true).sync_interval == 0);

        CHECK(present_mode_label(false, true, false, true, true) == "flip-discard, composed (DWM)");
        CHECK(present_mode_label(true, true, true, true, true) == "flip-discard, independent-flip candidate (tearing)");
        CHECK(present_mode_label(true, true, false, true, true) == "flip-discard, flip candidate (no tearing support)");
        CHECK(present_mode_label(true, true, false, false, true) == "flip-discard, composed (preconditions unmet)");
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "desktop mode: layout (fit/fill/integer/native, letterbox mapping), modifier/button/wheel mapping, hotkeys verified.\n";
}
