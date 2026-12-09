#include "wsm/desktop_api.hpp"
#include "wsm/desktop_input.hpp"
#include "wsm/desktop_layout.hpp"

#include <cmath>
#include <iostream>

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
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "desktop mode: layout (fit/fill/integer/native, letterbox mapping), modifier/button/wheel mapping, hotkeys verified.\n";
}
