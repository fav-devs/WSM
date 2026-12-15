// The Mac screen size for window mode (guest_display.hpp).
#include "wsm/guest_display.hpp"

#include <cstdio>
#include <iostream>

using namespace wsm::runtime::gd;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static Choice pick(const char* mode, std::vector<Monitor> mons, int w = 0, int h = 0) {
    Settings s; s.mode = mode; s.width = w; s.height = h;
    return resolve(s, mons);
}

int main() {
    const Monitor qhd100{2560, 1440, 1.0f, true};
    const Monitor fhd100{1920, 1080, 1.0f, false};
    // ---- auto
    {
        auto c = pick("auto", {qhd100});
        CHECK(c.width == 2560 && c.height == 1440);                       // the user's monitor: 1:1
        c = pick("auto", {fhd100, qhd100});
        CHECK(c.width == 2560 && c.height == 1440);                       // the largest monitor
        c = pick("auto", {{2560, 1440, 1.25f, true}});
        CHECK(c.width == 2048 && c.height == 1152);                       // points at 125 %
        c = pick("auto", {{3840, 2160, 1.5f, true}});
        CHECK(c.width == 2560 && c.height == 1440);
        c = pick("auto", {{3840, 2160, 2.0f, true}});
        CHECK(c.width == 3840 && c.height == 2160);                       // pixels at 200 %
        c = pick("auto", {{1366, 768, 1.0f, true}});
        CHECK(c.width == 1366 && c.height == 768);
        c = pick("auto", {});
        CHECK(c.width == 0 && c.height == 0);                             // no monitor: device default
        c = pick("auto", {{1280, 720, 1.5f, true}});
        CHECK(c.width >= kMinW && c.height >= kMinH && c.width % 2 == 0); // clamped and even
    }
    // ---- fixed and other modes
    {
        CHECK(pick("1080p", {qhd100}).width == 1920 && pick("1080p", {qhd100}).height == 1080);
        CHECK(pick("1440p", {}).width == 2560 && pick("1440p", {}).height == 1440);
        CHECK(pick("4k", {}).width == 3840 && pick("4k", {}).height == 2160);
        CHECK(pick("device", {qhd100}).width == 0);
        auto c = pick("hidpi", {qhd100});
        CHECK(c.width == 5120 && c.height == 2880);
        c = pick("hidpi", {{2560, 1440, 1.25f, true}});
        CHECK(c.width == 4096 && c.height == 2304);
        c = pick("custom", {}, 2301, 1201);
        CHECK(c.width == 2300 && c.height == 1200);                       // even
        c = pick("custom", {}, 20000, 100);
        CHECK(c.width == kMaxDim && c.height == kMinH);
        CHECK(pick("custom", {}, 0, 0).width == 0);
    }
    // ---- QEMU arguments
    {
        CHECK(extra_args(Choice{2560, 1440, ""}) == "-global reims-graphics-pci.resolution=2560x1440");
        CHECK(extra_args(Choice{0, 0, ""}).empty());
        int w = -1, h = -1;
        current_from_args("-device foo -global reims-graphics-pci.resolution=1920x1080 -m 8G", w, h);
        CHECK(w == 1920 && h == 1080);
        current_from_args("-device foo", w, h);
        CHECK(w == 0 && h == 0);
        current_from_args("-global reims-graphics-pci.resolution=19x", w, h);
        CHECK(w == 0 && h == 0);
        current_from_args("-global reims-graphics-pci.resolution=99999999x1", w, h);
        CHECK(w == 0 && h == 0);
        CHECK(args_need_update("-global reims-graphics-pci.resolution=1920x1080", Choice{2560, 1440, ""}));
        CHECK(!args_need_update("x -global reims-graphics-pci.resolution=2560x1440 y", Choice{2560, 1440, ""}));
        CHECK(!args_need_update("", Choice{0, 0, ""}));
        CHECK(args_need_update("-global reims-graphics-pci.resolution=1920x1080", Choice{0, 0, ""}));
    }
    // ---- JSON
    {
        Settings s;
        CHECK(from_json(R"({"mode":"1440p"})", Settings{}, s) && s.mode == "1440p" && s.width == 0);
        CHECK(from_json(R"({"mode":"custom","width":3000,"height":1600})", Settings{}, s) && s.width == 3000 && s.height == 1600);
        CHECK(from_json(R"({"mode":"auto","width":3000})", s, s) && s.mode == "auto" && s.width == 0);
        Settings keep = s;
        CHECK(!from_json(R"({"mode":"8k"})", Settings{}, keep) && keep == s);
        CHECK(!from_json("not json", Settings{}, keep));
        CHECK(!from_json("[1,2]", Settings{}, keep));
        Settings round;
        Settings custom{"custom", 2400, 1350};
        CHECK(from_json(to_json(custom), Settings{}, round) && round == custom);
        const std::string st = status_json(Settings{}, Choice{2560, 1440, "auto: the monitor's pixels (1:1)"}, 1920, 1080, {qhd100});
        CHECK(st.find("\"setting\":{\"mode\":\"auto\"") != std::string::npos);
        CHECK(st.find("\"resolved\":{\"width\":2560,\"height\":1440") != std::string::npos);
        CHECK(st.find("\"current\":{\"width\":1920,\"height\":1080}") != std::string::npos);
        CHECK(st.find("\"restart_required\":true") != std::string::npos);
        CHECK(st.find("{\"width\":2560,\"height\":1440,\"scale\":1.00,\"primary\":true}") != std::string::npos);
        CHECK(st.find("\"modes\":[\"auto\",\"device\",\"1080p\",\"1440p\",\"4k\",\"hidpi\",\"custom\"]") != std::string::npos);
        wsm::runtime::mj::Value v;
        CHECK(wsm::runtime::mj::parse(st, v) && v.is_obj());
        const std::string same = status_json(Settings{}, Choice{2560, 1440, ""}, 2560, 1440, {});
        CHECK(same.find("\"restart_required\":false") != std::string::npos);
    }
    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::cout << "guest display tests passed\n";
    return 0;
}
