// `wsm sim` on Windows (src/wsm-runtime/include/wsm/sim_cli.hpp): the command line, the command sent to the Mac
// (run for real through /bin/sh where there is one), the desktop counters and the fps numbers. Pure: runs anywhere.
#include "wsm/sim_cli.hpp"
#include <cmath>
#include <iostream>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif
using namespace wsm::runtime;
using namespace wsm::runtime::simcli;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) < eps; }
static bool ok(std::vector<std::string> a, Plan& p, bool pipe = false) { std::string e; return parse(a, pipe, p, e); }
static std::string bad(std::vector<std::string> a, bool pipe = false) {
    Plan p;
    std::string e;
    return parse(a, pipe, p, e) ? std::string() : e;
}

int main() {
    Plan p;
    // Passed through as they are.
    CHECK(ok({"list"}, p) && p.kind == Kind::Remote && p.args == std::vector<std::string>({"list"}));
    CHECK(ok({"list", "--json"}, p) && p.args.size() == 2);
    CHECK(ok({"tap", "120", "300.5"}, p) && p.args == std::vector<std::string>({"tap", "120", "300.5"}) && p.summary == "tap 120 300.5");
    CHECK(ok({"tap", "120", "300", "--ms", "800", "--device", "iPhone 16 Pro"}, p) && p.args.size() == 7);
    CHECK(ok({"tap", "--device", "iPhone 16 Pro", "120", "300"}, p));   // the device's name is not a coordinate
    CHECK(ok({"swipe", "200", "700", "200", "200", "--ms", "400"}, p));
    CHECK(ok({"scroll", "down", "--repeat", "5"}, p));
    CHECK(ok({"boot", "iPhone 16 Pro"}, p));
    CHECK(ok({"boot", "--device", "ABC", "--no-open"}, p));
    CHECK(ok({"home", "-d", "ABC"}, p));
    CHECK(ok({"geometry", "--json", "--title-bar", "52"}, p));

    // Usage errors caught on Windows.
    CHECK(bad({}).find("usage: wsm sim") != std::string::npos);
    CHECK(bad({"help"}).find("wsm sim fps") != std::string::npos);
    CHECK(bad({"dance"}).find("unknown command dance") != std::string::npos);
    CHECK(bad({"tap", "120"}).find("usage: wsm sim tap") != std::string::npos);
    CHECK(bad({"tap", "120", "abc"}).find("not a coordinate: abc") != std::string::npos);
    CHECK(bad({"tap", "120", "-5"}).find("not a coordinate: -5") != std::string::npos);
    CHECK(bad({"tap", "1", "2", "3"}).find("usage") != std::string::npos);
    CHECK(bad({"tap", "1", "2", "--ms"}).find("--ms needs a value") != std::string::npos);
    CHECK(!bad({"swipe", "1", "2", "3"}).empty());
    CHECK(!bad({"scroll", "sideways"}).empty());
    CHECK(!bad({"scroll"}).empty());
    CHECK(!bad({"boot"}).empty());
    CHECK(!bad({"boot", "A", "B"}).empty());
    CHECK(!bad({"boot", "A", "--device", "B"}).empty());
    CHECK(bad({"home", "now"}).find("unexpected now") != std::string::npos);

    // type: the text as an argument, or from a pipe; never logged.
    CHECK(ok({"type", "hunter2"}, p) && !p.read_stdin && p.args == std::vector<std::string>({"type", "hunter2"}) && p.summary == "type 7 bytes");
    CHECK(bad({"type"}).find("pipe the text in") != std::string::npos);
    CHECK(ok({"type"}, p, true) && p.read_stdin && p.args == std::vector<std::string>({"type", "--stdin"}) && p.summary == "type (stdin)");
    CHECK(ok({"type", "--stdin"}, p, true) && p.read_stdin && p.args.size() == 2);
    CHECK(ok({"type", "--", "-5 degrees"}, p) && p.args.back() == "-5 degrees" && !p.read_stdin);
    CHECK(!bad({"type", "two", "words"}).empty());

    // screenshot: base64 from the Mac, the file on Windows.
    CHECK(ok({"screenshot"}, p) && p.kind == Kind::Screenshot && p.out_file.empty() && p.args == std::vector<std::string>({"screenshot", "--base64"}));
    CHECK(ok({"screenshot", "--out", "C:\\shots\\a.png", "-d", "X"}, p) && p.out_file == "C:\\shots\\a.png" &&
          p.args == std::vector<std::string>({"screenshot", "--base64", "-d", "X"}));
    CHECK(ok({"screenshot", "-o", "a.png", "--base64"}, p) && p.out_file == "a.png" && p.args.size() == 2);

    // Gesture options pass through; their values are not coordinates.
    CHECK(ok({"scroll", "down", "--hz", "display", "--ease", "fling"}, p) && p.args.size() == 6);
    CHECK(ok({"swipe", "1", "2", "3", "4", "--hz", "240", "--ease", "in-out", "--no-move"}, p) && p.args.size() == 10);
    CHECK(ok({"tap", "1", "2", "--retry"}, p) && p.args.back() == "--retry");

    // fps, the default method: the Simulator window, counted on the Mac (`wsmg sim fps`).
    CHECK(ok({"fps"}, p) && p.kind == Kind::Remote && p.method == "window" && p.args == std::vector<std::string>({"fps"}) && p.seconds == 5);
    CHECK(ok({"fps", "--scroll", "left", "--hz", "display", "--seconds", "25", "--json", "-d", "X"}, p) && p.kind == Kind::Remote &&
          p.scroll == "left" && p.seconds == 25 && p.json &&
          p.args == std::vector<std::string>({"fps", "--scroll", "left", "--hz", "display", "--seconds", "25", "--json", "-d", "X"}));
    CHECK(ok({"fps", "--method", "window", "--scroll", "down"}, p) && p.args == std::vector<std::string>({"fps", "--scroll", "down"}));
    CHECK(p.summary == "fps 5 s (window) scrolling down");
    CHECK(ok({"fps", "--capture", "window-server"}, p) && p.kind == Kind::Remote && p.args == std::vector<std::string>({"fps", "--capture", "window-server"}));
    CHECK(ok({"fps", "--capture", "window-poll", "--scroll", "down", "--one-way"}, p) && p.kind == Kind::Remote &&
          p.args == std::vector<std::string>({"fps", "--capture", "window-poll", "--scroll", "down", "--one-way"}));
    CHECK(ok({"scroll", "down", "--seconds", "8", "--bounce"}, p) && p.args.size() == 5);
    CHECK(bad({"fps", "--seconds", "26"}).find("1..25") != std::string::npos);
    CHECK(bad({"fps", "--interval", "100"}).find("--method mirror") != std::string::npos);
    CHECK(!bad({"fps", "--scroll", "sideways"}).empty());
    CHECK(!bad({"fps", "extra"}).empty());
    CHECK(!bad({"fps", "--method", "host"}).empty());
    CHECK(!bad({"fps", "--method"}).empty());

    // fps --method mirror: the Windows desktop mirror's counters.
    CHECK(ok({"fps", "--method", "mirror"}, p) && p.kind == Kind::Fps && p.method == "mirror" && p.seconds == 5 && p.interval_ms == 250 &&
          p.scroll.empty() && !p.json);
    CHECK(ok({"fps", "--method", "mirror", "--seconds", "10", "--interval", "100", "--json", "--scroll", "down", "--device", "iPhone 15"}, p) &&
          p.seconds == 10 && p.interval_ms == 100 && p.json && p.scroll == "down" && p.device == "iPhone 15");
    CHECK(!bad({"fps", "--method", "mirror", "--seconds", "0"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--seconds", "301"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--interval", "10"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--seconds", "1", "--interval", "2000"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--scroll", "left"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--hz", "120"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--capture", "sck"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "--scroll", "down", "--one-way"}).empty());
    CHECK(!bad({"fps", "--method", "mirror", "extra"}).empty());
    CHECK(ok({"fps", "--seconds", "9", "--method", "mirror", "--scroll", "down", "-d", "X"}, p) && p.kind == Kind::Fps);
    {
        const auto s = scroll_args(p);
        CHECK(s == std::vector<std::string>({"scroll", "down", "--seconds", "11", "--bounce", "--ready", "--ms", "250", "--pause", "100", "--device", "X"}));
        CHECK(is_scroll_ready_line("wsm-sim: scrolling") && is_scroll_ready_line("wsm-sim: scrolling\r"));
        CHECK(!is_scroll_ready_line("{\"ok\":true}") && !is_scroll_ready_line("wsm-sim: scrolling more"));
    }

    // The command for the Mac, and what the Mac's shell makes of it.
    CHECK(remote_command({"tap", "120", "300", "--device", "iPhone 16 Pro"}) == "\"$HOME/bin/wsmg\" sim tap 120 300 --device 'iPhone 16 Pro'");
    CHECK(remote_command({"type", "it's $HOME `x`"}) == "\"$HOME/bin/wsmg\" sim type 'it'\\''s $HOME `x`'");
#if !defined(_WIN32)
    {
        // A fake wsmg that prints its arguments one per line, through a real /bin/sh -c.
        char tmpl[] = "/tmp/wsm-sim-cli.XXXXXX";
        const char* home = mkdtemp(tmpl);
        CHECK(home != nullptr);
        if (home) {
            const std::string h = home;
            CHECK(std::system(("mkdir -p '" + h + "/bin' && printf '#!/bin/sh\\nfor a in \"$@\"; do echo \"[$a]\"; done\\n' > '" + h +
                         "/bin/wsmg' && chmod 755 '" + h + "/bin/wsmg'").c_str()) == 0);
            const std::string cmd = "HOME='" + h + "' /bin/sh -c " + macshell::sh_quote(remote_command({"type", "it's $HOME `x`", "--device", "A B"}));
            std::string out;
            if (FILE* f = popen(cmd.c_str(), "r")) {
                char buf[256];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
                pclose(f);
            }
            CHECK(out == "[sim]\n[type]\n[it's $HOME `x`]\n[--device]\n[A B]\n");
            CHECK(std::system(("rm -rf '" + h + "'").c_str()) == 0);
        }
    }
#endif

    // The desktop's counters.
    {
        bool active = false;
        Sample s;
        CHECK(parse_desktop("{\"active\":true,\"frames_rendered\":1234,\"uploads\":1400,\"gpu\":\"WARP\"}", active, s) && active && s.frames == 1234 &&
              s.uploads == 1400);
        CHECK(parse_desktop("{\"ok\":true,\"state\":{\"active\":false,\"frames_rendered\":5,\"uploads\":6}}", active, s) && !active && s.frames == 5);
        CHECK(!parse_desktop("{\"active\":true}", active, s));
        CHECK(!parse_desktop("nope", active, s));
    }

    // fps: 60 fps for 2 s, then idle (a cursor blink) for 1 s.
    {
        std::vector<Sample> v;
        uint64_t f = 1000, u = 2000;
        for (int i = 0; i <= 12; ++i) {
            if (i > 0 && i <= 8) { f += 15; u += 15; }       // 250 ms at 60 fps
            if (i == 10) { f += 1; u += 1; }                   // a blink
            v.push_back({i * 250.0, f, u});
        }
        const FpsStats r = fps_stats(v);
        CHECK(r.ok && r.intervals == 12 && r.moving_intervals == 8);
        CHECK(near(r.seconds, 3) && r.frames == 121 && near(r.fps, 121.0 / 3));
        CHECK(near(r.moving_seconds, 2) && near(r.moving_fps, 60) && near(r.min_moving_fps, 60) && near(r.max_fps, 60));
        CHECK(near(r.idle_seconds, 1) && near(r.idle_fraction, 1.0 / 3) && r.state == "mixed");
        const std::string t = fps_text(r);
        CHECK(t.find("fps 40.3 over 3.0 s (121 frames") != std::string::npos);
        CHECK(t.find("moving 2.0 s (67%): 60.0 fps (min 60.0, max 60.0)") != std::string::npos);
        CHECK(t.find("idle 1.0 s (33%)") != std::string::npos && t.find("state: mixed") != std::string::npos);
        const std::string j = fps_json(r, 250);
        mj::Value jv;
        CHECK(mj::parse(j, jv) && jv.is_obj() && near(jv.num("moving_fps", 0), 60) && jv.str("state") == "mixed" && near(jv.num("interval_ms", 0), 250) &&
              jv.str("method") == "mirror");
        CHECK(t.rfind("method: WSM's desktop mirror", 0) == 0 && t.find("not the Simulator window") != std::string::npos);
    }
    // All idle; all moving with a slow stretch; a counter reset skipped.
    {
        std::vector<Sample> idle{{0, 10, 10}, {500, 10, 10}, {1000, 11, 11}};
        const FpsStats r = fps_stats(idle);
        CHECK(r.ok && r.state == "idle" && r.moving_intervals == 0 && near(r.moving_fps, 0) && fps_text(r).find("did not change") != std::string::npos);

        std::vector<Sample> mv{{0, 0, 0}, {1000, 60, 60}, {2000, 90, 95}, {3000, 150, 160}};
        const FpsStats m = fps_stats(mv);
        CHECK(m.ok && m.state == "moving" && near(m.min_moving_fps, 30) && near(m.max_fps, 60) && near(m.moving_fps, 50) && near(m.uploads_per_s, 160.0 / 3));

        std::vector<Sample> reset{{0, 500, 500}, {1000, 560, 560}, {2000, 3, 3}, {3000, 63, 63}};
        const FpsStats z = fps_stats(reset);
        CHECK(z.ok && z.intervals == 2 && near(z.seconds, 2) && near(z.fps, 60));

        CHECK(!fps_stats({}).ok && !fps_stats({{0, 1, 1}}).ok);
        CHECK(!fps_stats({{0, 5, 5}, {0, 6, 6}}).ok);   // no time passed
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_sim_cli_tests: ok\n";
    return 0;
}
