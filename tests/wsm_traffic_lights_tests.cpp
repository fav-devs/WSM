// Traffic lights in window mode (docs/window-mode-path.md Q3): hit-testing from AX rects, the action -> command mapping,
// the CHROME / WINBTN protocol (fed with what the guest's own C formatter writes) and the rasteriser.
#include "wsm/traffic_lights.hpp"
#include "wsm/winshot_protocol.hpp"

extern "C" {
#include "../src/wsm-guest-agent/common/wsm_chrome.h"
}

#include <cmath>
#include <iostream>

using namespace wsm;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// macOS 26 as measured on the live guest: 16x16 buttons, 23 points apart, at (8,8) (Terminal) or (18,18) (Safari).
static lights::Lights at(int ox, int oy, bool active = true) {
    lights::Lights l; l.valid = true; l.active = active;
    for (int i = 0; i < 3; ++i) l.r[i] = {ox + 23 * i, oy, 16, 16};
    return l;
}

int main() {
    using lights::Light;
    // ---- hit-testing ----
    const auto t = at(8, 8);
    CHECK(lights::hit(t, 16, 16) == lights::kClose);
    CHECK(lights::hit(t, 39, 16) == lights::kMin);
    CHECK(lights::hit(t, 62, 16) == lights::kZoom);
    CHECK(lights::hit(t, 16, 40) == lights::kNone);          // below
    CHECK(lights::hit(t, 100, 16) == lights::kNone);         // right of the group
    CHECK(lights::hit(t, 0, 0) == lights::kNone);            // the window corner
    CHECK(lights::hit(t, 5, 16) == lights::kClose);          // grown by 3 points around the disc
    CHECK(lights::hit(t, 26, 16) == lights::kClose && lights::hit(t, 29, 16) == lights::kMin && lights::hit(t, 27, 16) == lights::kNone);   // 1 point of gap
    const auto s = at(18, 18);                               // Safari's inset
    CHECK(lights::hit(s, 26, 26) == lights::kClose && lights::hit(s, 8, 8) == lights::kNone);
    // no AX buttons / partial / bad rects: nothing is intercepted
    lights::Lights none;
    CHECK(lights::hit(none, 16, 16) == lights::kNone);
    auto partial = t; partial.r[2] = {0, 0, 0, 0};
    CHECK(!lights::complete(partial) && lights::hit(partial, 16, 16) == lights::kNone);
    auto huge = t; huge.r[1].w = 500;
    CHECK(!lights::complete(huge));
    auto inval = t; inval.valid = false;
    CHECK(lights::hit(inval, 16, 16) == lights::kNone);
    // an unfocused window is hit-tested the same (still clickable)
    CHECK(lights::hit(at(8, 8, false), 39, 16) == lights::kMin);
    CHECK(at(8, 8) == at(8, 8) && !(at(8, 8) == at(8, 8, false)) && !(at(8, 8) == at(9, 8)));

    // ---- action -> command ----
    CHECK(lights::command_for(lights::kClose, 283) == "WINBTN 283 close");
    CHECK(lights::command_for(lights::kMin, 39) == "WINBTN 39 min");
    CHECK(lights::command_for(lights::kZoom, 39).empty());   // green stays Windows' maximize
    CHECK(lights::command_for(lights::kNone, 39).empty() && lights::command_for(lights::kClose, 0).empty());
    CHECK(lights::restore_command(7) == "WINBTN 7 restore" && lights::restore_command(0).empty());
    CHECK(runtime::winshot::winbtn_command(5, "close") == "WINBTN 5 close");
    CHECK(runtime::winshot::winbtn_command(5, "restore") == "WINBTN 5 restore");
    CHECK(runtime::winshot::winbtn_command(5, "fullscreen").empty() && runtime::winshot::winbtn_command(0, "min").empty());
    CHECK(runtime::winshot::chrome_command(12) == "CHROME 12" && runtime::winshot::chrome_command(0).empty());

    // ---- protocol: the guest's formatter -> the host's parser ----
    {
        wsm_chrome_rect r[3] = {{1, 8, 8, 16, 16}, {1, 31, 8, 16, 16}, {1, 54, 8, 16, 16}};
        char buf[200];
        CHECK(wsm_chrome_format(buf, sizeof buf, 283, 1, r) > 0);
        CHECK(std::string(buf) == "CHROME 283 active=1 close=8,8,16,16 min=31,8,16,16 zoom=54,8,16,16");
        const auto p = runtime::winshot::parse_chrome_reply(buf);
        CHECK(p.kind == runtime::winshot::ChromeReply::State && p.wid == 283 && p.active);
        CHECK(p.present[0] && p.present[1] && p.present[2] && p.rect[1][0] == 31 && p.rect[2][3] == 16);
        r[2].present = 0; r[0].x = -3;
        CHECK(wsm_chrome_format(buf, sizeof buf, 9, 0, r) > 0);
        const auto q = runtime::winshot::parse_chrome_reply(buf);
        CHECK(q.kind == runtime::winshot::ChromeReply::State && !q.active && !q.present[2] && q.rect[0][0] == -3);
        CHECK(wsm_chrome_format(buf, 20, 9, 0, r) < 0);   // does not fit: refused, not truncated
    }
    {
        using runtime::winshot::parse_chrome_reply; using runtime::winshot::ChromeReply;
        const auto e = parse_chrome_reply("ERR chrome 999999 no such window");
        CHECK(e.kind == ChromeReply::Error && e.wid == 999999 && e.why == "no such window");
        CHECK(parse_chrome_reply("ERR chrome bad arguments").kind == ChromeReply::None);
        CHECK(parse_chrome_reply("CHROME 1 active=2 close=- min=- zoom=-").kind == ChromeReply::None);
        CHECK(parse_chrome_reply("CHROME 1 active=1 close=1,2,3 min=- zoom=-").kind == ChromeReply::None);
        CHECK(parse_chrome_reply("CHROME 1 active=1 close=- min=- zoom=-").kind == ChromeReply::State);
        CHECK(parse_chrome_reply("WINSTATE 1 fullscreen=0 minimized=0 role=x modal=0").kind == ChromeReply::None);
        using runtime::winshot::parse_winbtn_reply; using runtime::winshot::WinbtnReply;
        const auto ok = parse_winbtn_reply("WINBTN 283 min OK");
        CHECK(ok.kind == WinbtnReply::Done && ok.wid == 283 && ok.what == "min");
        const auto er = parse_winbtn_reply("ERR winbtn 285 close no such window");
        CHECK(er.kind == WinbtnReply::Error && er.wid == 285 && er.what == "close" && er.why == "no such window");
        CHECK(parse_winbtn_reply("ERR winbtn bad arguments").kind == WinbtnReply::None);
        CHECK(parse_winbtn_reply("WINBTN 1 min").kind == WinbtnReply::None);
        // guest arguments
        const char* a[2] = {"283", "restore"};
        unsigned long w = 0; int b = -1;
        CHECK(wsm_chrome_parse_winbtn(a, 2, &w, &b) == 0 && w == 283 && b == WSM_BTN_RESTORE);
        const char* bad[2] = {"283", "fullscreen"};
        CHECK(wsm_chrome_parse_winbtn(bad, 2, &w, &b) != 0);
        const char* zero[2] = {"0", "min"};
        CHECK(wsm_chrome_parse_winbtn(zero, 2, &w, &b) != 0);
        // an older helper
        CHECK(runtime::winshot::unknown_command_reply("ERR unknown command: CHROME", "CHROME"));
        CHECK(runtime::winshot::hello_winbtn("HELLO v3 perm=granted backend=sckstream ax=granted lz4 canvas=1 winbtn=1"));
        CHECK(!runtime::winshot::hello_winbtn("HELLO v3 perm=granted backend=sckstream ax=granted lz4 canvas=1"));
        CHECK(!runtime::winshot::hello_winbtn("HELLO v3 xwinbtn=1"));
    }

    // ---- rasteriser ----
    {
        const auto l = at(8, 8);
        const auto box = lights::bounds(l);
        CHECK(box.x == 7 && box.y == 7 && box.w == 64 && box.h == 18);
        for (double sc : {1.0, 1.5, 2.0}) {
            const int w = static_cast<int>(std::ceil(box.w * sc)) + 1, h = static_cast<int>(std::ceil(box.h * sc)) + 1;
            std::vector<uint32_t> px;
            CHECK(lights::render(px, w, h, box, sc, l, {}));
            auto at_pt = [&](double x, double y) { return px[static_cast<size_t>((y - box.y) * sc) * w + static_cast<size_t>((x - box.x) * sc)]; };
            // centres are opaque in the three colours; the gap between discs and the surround stay transparent
            CHECK(at_pt(16, 16) == 0xFFFF5F57u && at_pt(39, 16) == 0xFFFEBC2Eu && at_pt(62, 16) == 0xFF28C840u);
            CHECK(at_pt(27.5, 16) == 0u && px[0] == 0u);
            // inactive: all grey
            std::vector<uint32_t> g;
            CHECK(lights::render(g, w, h, box, sc, at(8, 8, false), {}));
            auto gat = [&](double x, double y) { return g[static_cast<size_t>((y - box.y) * sc) * w + static_cast<size_t>((x - box.x) * sc)]; };
            CHECK(gat(16, 16) == 0xFFC8C8C8u && gat(39, 16) == 0xFFC8C8C8u && gat(62, 16) == 0xFFC8C8C8u);
            // hover: the glyphs (x, -, +) darken pixels of each disc, so the picture differs; the plain centre of x/+ stays disc-like
            std::vector<uint32_t> hv;
            CHECK(lights::render(hv, w, h, box, sc, l, {true, lights::kNone}));
            CHECK(hv != px);
            int changed[3] = {0, 0, 0};
            for (size_t i = 0; i < px.size(); ++i) {
                if (hv[i] == px[i]) continue;
                const int x = static_cast<int>(i % w), y = static_cast<int>(i / w); (void)y;
                const double pt = box.x + x / sc;
                changed[pt < 27.5 ? 0 : pt < 50.5 ? 1 : 2]++;
            }
            CHECK(changed[0] > 4 && changed[1] > 4 && changed[2] > 4);
            // an inactive window under the pointer is coloured with glyphs (as on macOS)
            std::vector<uint32_t> ih;
            CHECK(lights::render(ih, w, h, box, sc, at(8, 8, false), {true, lights::kNone}));
            CHECK(ih != g);
            // pressed: a darker disc
            std::vector<uint32_t> pr;
            CHECK(lights::render(pr, w, h, box, sc, l, {false, lights::kClose}));
            CHECK(pr != px);
        }
        std::vector<uint32_t> px;
        CHECK(!lights::render(px, 10, 10, box, 1.0, none, {}) && px.size() == 100 && px[0] == 0);
    }
    if (!failures) std::cout << "traffic lights: ok\n";
    return failures ? 1 : 0;
}
