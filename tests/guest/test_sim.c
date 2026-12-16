// Unit tests: `wsm sim` guest side (common/wsm_sim.c): simctl's JSON, choosing the device, finding its
// Simulator window, device points -> screen points, scroll gestures and the command line.
// docs/ios-simulator.md.
//   test_sim
#define _POSIX_C_SOURCE 200809L
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_sim.h"
#include "../../src/wsm-guest-agent/common/wsm_motion.h"
#include <math.h>
#include <stdlib.h>

static int near(double a, double b) { return fabs(a - b) < 1e-6; }

// Trimmed from `xcrun simctl list devices -j` (Xcode 16).
static const char *kDevices =
    "{\"devices\":{"
    "\"com.apple.CoreSimulator.SimRuntime.iOS-17-5\":["
    "{\"udid\":\"11111111-1111-1111-1111-111111111111\",\"isAvailable\":true,\"deviceTypeIdentifier\":\"com.apple.CoreSimulator.SimDeviceType.iPhone-15\","
    "\"state\":\"Shutdown\",\"name\":\"iPhone 15\"},"
    "{\"udid\":\"22222222-2222-2222-2222-222222222222\",\"isAvailable\":true,\"deviceTypeIdentifier\":\"com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro\","
    "\"state\":\"Shutdown\",\"name\":\"iPhone 16 Pro\"}],"
    "\"com.apple.CoreSimulator.SimRuntime.iOS-18-2\":["
    "{\"udid\":\"33333333-3333-3333-3333-333333333333\",\"isAvailable\":true,\"deviceTypeIdentifier\":\"com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro\","
    "\"state\":\"Booted\",\"name\":\"iPhone 16 Pro\"},"
    "{\"udid\":\"44444444-4444-4444-4444-444444444444\",\"isAvailable\":true,\"deviceTypeIdentifier\":\"com.apple.CoreSimulator.SimDeviceType.iPad-Air-11-inch-M2\","
    "\"state\":\"Shutdown\",\"name\":\"iPad Air 11-inch (M2)\"},"
    "{\"udid\":\"55555555-5555-5555-5555-555555555555\",\"isAvailable\":false,\"deviceTypeIdentifier\":\"x\",\"state\":\"Shutdown\",\"name\":\"iPhone 15\"}],"
    "\"com.apple.CoreSimulator.SimRuntime.watchOS-11-0\":[]"
    "}}";

static void test_simctl(void) {
    char rt[64];
    CHECK(wsm_sim_runtime_name("com.apple.CoreSimulator.SimRuntime.iOS-18-2", rt, sizeof rt) == 0);
    CHECK_STR(rt, "iOS 18.2");
    CHECK(wsm_sim_runtime_name("com.apple.CoreSimulator.SimRuntime.xrOS-2-0", rt, sizeof rt) == 0);
    CHECK_STR(rt, "xrOS 2.0");
    CHECK(wsm_sim_runtime_name("com.apple.CoreSimulator.SimRuntime.iOS-26-0-1", rt, sizeof rt) == 0);
    CHECK_STR(rt, "iOS 26.0.1");
    CHECK(wsm_sim_runtime_name("nodots", rt, sizeof rt) == -1);
    CHECK(wsm_sim_runtime_name("a.iOS", rt, sizeof rt) == -1);

    wsm_sim_device *d = NULL;
    int n = wsm_sim_parse_devices(kDevices, strlen(kDevices), &d);
    CHECK_INT(n, 5);
    if (n == 5) {
        CHECK_STR(d[0].runtime, "iOS 17.5");
        CHECK_STR(d[2].name, "iPhone 16 Pro");
        CHECK_STR(d[2].state, "Booted");
        CHECK_STR(d[2].runtime, "iOS 18.2");
        CHECK_STR(d[2].type_id, "com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro");
        CHECK(d[2].available && !d[4].available);
    }
    free(d);
    CHECK(wsm_sim_parse_devices("{\"devices\":{}}", 14, &d) == 0 && !d);
    CHECK(wsm_sim_parse_devices("not json", 8, &d) == -1);
    CHECK(wsm_sim_parse_devices("{\"x\":1}", 7, &d) == -1);

    const char *types = "{\"devicetypes\":[{\"identifier\":\"com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro\","
                        "\"bundlePath\":\"/Library/Developer/CoreSimulator/Profiles/DeviceTypes/iPhone 16 Pro.simdevicetype\",\"name\":\"iPhone 16 Pro\"}]}";
    char path[300];
    CHECK(wsm_sim_devicetype_path(types, strlen(types), "com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro", path, sizeof path) == 0);
    CHECK_STR(path, "/Library/Developer/CoreSimulator/Profiles/DeviceTypes/iPhone 16 Pro.simdevicetype");
    CHECK(wsm_sim_devicetype_path(types, strlen(types), "nope", path, sizeof path) == -1);
    CHECK(wsm_sim_devicetype_path(types, strlen(types), "com.apple.CoreSimulator.SimDeviceType.iPhone-16-Pro", path, 10) == -1);

    double w, h;
    CHECK(wsm_sim_points(1206, 2622, 3, &w, &h) == 0 && near(w, 402) && near(h, 874));   // iPhone 16 Pro
    CHECK(wsm_sim_points(1640, 2360, 2, &w, &h) == 0 && near(w, 820) && near(h, 1180));  // iPad Air 11"
    CHECK(wsm_sim_points(1206, 2622, 0, &w, &h) == -1);
    CHECK(wsm_sim_points(0, 2622, 3, &w, &h) == -1);
}

static void test_pick(void) {
    wsm_sim_device *d = NULL;
    int n = wsm_sim_parse_devices(kDevices, strlen(kDevices), &d), code = 0;
    char err[600];
    // One booted device: no selector needed.
    CHECK(wsm_sim_pick(d, n, "", 1, &code, err, sizeof err) == 2);
    CHECK(wsm_sim_pick(d, n, NULL, 1, &code, err, sizeof err) == 2);
    // By UDID (any case), by name (the booted one of two).
    CHECK(wsm_sim_pick(d, n, "33333333-3333-3333-3333-333333333333", 1, &code, err, sizeof err) == 2);
    CHECK(wsm_sim_pick(d, n, "33333333-3333-3333-3333-333333333333", 0, &code, err, sizeof err) == 2);
    CHECK(wsm_sim_pick(d, n, "iphone 16 pro", 1, &code, err, sizeof err) == 2);
    // Not booted.
    CHECK(wsm_sim_pick(d, n, "11111111-1111-1111-1111-111111111111", 1, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_NOTFOUND &&
          strstr(err, "not booted") && strstr(err, "wsm sim boot 11111111"));
    CHECK(wsm_sim_pick(d, n, "iPhone 15", 1, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_NOTFOUND && strstr(err, "not booted"));
    // To boot: the available one (the unavailable twin is ignored).
    CHECK(wsm_sim_pick(d, n, "iPhone 15", 0, &code, err, sizeof err) == 0);
    CHECK(wsm_sim_pick(d, n, "iPad Air 11-inch (M2)", 0, &code, err, sizeof err) == 3);
    CHECK(wsm_sim_pick(d, n, "iPhone 99", 0, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_NOTFOUND && strstr(err, "iPhone 99"));
    CHECK(wsm_sim_pick(d, n, "", 0, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_USAGE);

    // Nothing booted.
    for (int i = 0; i < n; i++) strcpy(d[i].state, "Shutdown");
    CHECK(wsm_sim_pick(d, n, "", 1, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_NOTFOUND && strstr(err, "no simulator is booted"));
    // Booting a shared name: the newest runtime.
    CHECK(wsm_sim_pick(d, n, "iPhone 16 Pro", 0, &code, err, sizeof err) == 2);
    // Two booted: a selector is needed, and the message lists both.
    strcpy(d[0].state, "Booted");
    strcpy(d[2].state, "Booted");
    CHECK(wsm_sim_pick(d, n, "", 1, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_USAGE && strstr(err, "2 simulators are booted") &&
          strstr(err, "iPhone 15 (iOS 17.5, 11111111") && strstr(err, "iPhone 16 Pro (iOS 18.2, 33333333") && strstr(err, "--device"));
    CHECK(wsm_sim_pick(d, n, "iPhone 15", 1, &code, err, sizeof err) == 0);
    // Two booted with one name: only the UDID tells them apart.
    strcpy(d[1].state, "Booted");
    CHECK(wsm_sim_pick(d, n, "iPhone 16 Pro", 1, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_USAGE && strstr(err, "Use the UDID"));
    // Two shut down with one name and one runtime: ambiguous.
    for (int i = 0; i < n; i++) strcpy(d[i].state, "Shutdown");
    strcpy(d[1].runtime, "iOS 18.2");
    CHECK(wsm_sim_pick(d, n, "iPhone 16 Pro", 0, &code, err, sizeof err) == -1 && code == WSM_SIM_EXIT_USAGE);
    // 17.10 is newer than 17.9 (numbers, not text).
    strcpy(d[1].runtime, "iOS 17.10");
    strcpy(d[2].runtime, "iOS 17.9");
    CHECK(wsm_sim_pick(d, n, "iPhone 16 Pro", 0, &code, err, sizeof err) == 1);
    free(d);
}

static void test_windows(void) {
    CHECK(wsm_sim_title_matches("iPhone 16 Pro", "iPhone 16 Pro", "iOS 18.2", 0));
    CHECK(wsm_sim_title_matches("iPhone 16 Pro \xE2\x80\x93 iOS 18.2", "iPhone 16 Pro", "iOS 18.2", 0));
    CHECK(wsm_sim_title_matches("iPhone 16 Pro \xE2\x80\x93 iOS 18.2", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(wsm_sim_title_matches("iPhone 16 Pro - 18.2", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(wsm_sim_title_matches("iPhone 16 Pro (18.2)", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(!wsm_sim_title_matches("iPhone 16 Pro - 18.20", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(!wsm_sim_title_matches("iPhone 16 Pro - 18.2.1", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(!wsm_sim_title_matches("iPhone 16 Pro - iOS 17.5", "iPhone 16 Pro", "iOS 18.2", 1));
    CHECK(!wsm_sim_title_matches("iPhone 16 Pro", "iPhone 16 Pro", "iOS 18.2", 1));   // can't tell which
    CHECK(!wsm_sim_title_matches("iPhone 16 Pro Max", "iPhone 16 Pro", "iOS 18.2", 0));
    CHECK(!wsm_sim_title_matches("iPhone 16", "iPhone 16 Pro", "iOS 18.2", 0));
    CHECK(!wsm_sim_title_matches("", "iPhone 16 Pro", "iOS 18.2", 0));

    const char *ans = "{\"ok\":true,\"pid\":812,\"active\":true,\"titles\":true,\"windows\":["
                      "{\"id\":4242,\"title\":\"iPhone 16 Pro \xE2\x80\x93 iOS 18.2\",\"x\":600,\"y\":80,\"width\":402,\"height\":902},"
                      "{\"id\":4300,\"title\":\"iPhone 15 \xE2\x80\x93 iOS 17.5\",\"x\":100,\"y\":80,\"width\":393,\"height\":880},"
                      "{\"id\":\"bad\"}]}";
    wsm_sim_window *w = NULL;
    int titles = 0, nw = wsm_sim_parse_windows(ans, strlen(ans), &w, &titles);
    CHECK_INT(nw, 2);
    CHECK(titles && w && w[0].id == 4242 && near(w[0].r.x, 600) && near(w[0].r.h, 902) && !strcmp(w[1].title, "iPhone 15 \xE2\x80\x93 iOS 17.5"));
    wsm_sim_window *none = NULL;
    CHECK(wsm_sim_parse_windows("{\"ok\":true,\"titles\":false,\"windows\":[]}", 39, &none, &titles) == 0 && !none && !titles);
    CHECK(wsm_sim_parse_windows("{\"ok\":false}", 12, &none, &titles) == -1);

    wsm_sim_device *d = NULL;
    int n = wsm_sim_parse_devices(kDevices, strlen(kDevices), &d);
    char err[700];
    // One booted, its window is the second one listed.
    CHECK(wsm_sim_match_window(w, nw, d, n, 2, 1, err, sizeof err) == 0);
    strcpy(d[0].state, "Booted");
    CHECK(wsm_sim_match_window(w, nw, d, n, 0, 1, err, sizeof err) == 1);
    // Titles hidden (no Screen Recording) and two windows: refused with the way out.
    CHECK(wsm_sim_match_window(w, nw, d, n, 0, 0, err, sizeof err) == -1 && strstr(err, "Screen Recording") && strstr(err, "wsm_apps"));
    // Titles hidden but one device and one window: that one.
    strcpy(d[0].state, "Shutdown");
    CHECK(wsm_sim_match_window(w, 1, d, n, 2, 0, err, sizeof err) == 0);
    // An unknown title format, one device, one window: still that one.
    strcpy(w[0].title, "Simulator");
    CHECK(wsm_sim_match_window(w, 1, d, n, 2, 1, err, sizeof err) == 0);
    // No window at all.
    CHECK(wsm_sim_match_window(w, 0, d, n, 2, 1, err, sizeof err) == -1 && strstr(err, "no Simulator window") && strstr(err, "wsm sim boot"));
    // Two booted, neither window is this device's: the titles are listed.
    strcpy(d[0].state, "Booted");
    strcpy(w[1].title, "iPhone 15 \xE2\x80\x93 iOS 17.5");
    CHECK(wsm_sim_match_window(w, nw, d, n, 2, 1, err, sizeof err) == -1 && strstr(err, "\"Simulator\"") && strstr(err, "\"iPhone 15"));
    // Same name booted twice: the runtime in the title decides.
    strcpy(d[0].state, "Shutdown");
    strcpy(d[1].state, "Booted");
    strcpy(w[0].title, "iPhone 16 Pro \xE2\x80\x93 iOS 17.5");
    strcpy(w[1].title, "iPhone 16 Pro \xE2\x80\x93 iOS 18.2");
    CHECK(wsm_sim_match_window(w, nw, d, n, 2, 1, err, sizeof err) == 1);
    CHECK(wsm_sim_match_window(w, nw, d, n, 1, 1, err, sizeof err) == 0);
    free(w);
    free(d);
}

static void test_geometry(void) {
    wsm_sim_geom g;
    char err[500];
    double sx, sy, x, y;
    // iPhone 16 Pro (402x874 pt) at 100% under a 28-point title bar.
    wsm_sim_rect win = {600, 80, 402, 902};
    CHECK(wsm_sim_geometry(win, 402, 874, -1, &g, err, sizeof err) == 0);
    CHECK(!g.landscape && near(g.scale, 1) && near(g.title_h, 28) && near(g.screen.x, 600) && near(g.screen.y, 108) && near(g.screen.h, 874));
    CHECK(wsm_sim_to_screen(&g, 0, 0, &sx, &sy, err, sizeof err) == 0 && near(sx, 600) && near(sy, 108));
    CHECK(wsm_sim_to_screen(&g, 201, 437, &sx, &sy, err, sizeof err) == 0 && near(sx, 801) && near(sy, 545));
    // The far edge stays inside the window.
    CHECK(wsm_sim_to_screen(&g, 402, 874, &sx, &sy, err, sizeof err) == 0 && near(sx, 1001.5) && near(sy, 981.5));
    CHECK(wsm_sim_to_screen(&g, 403, 10, &sx, &sy, err, sizeof err) == -1 && strstr(err, "off the device screen") && strstr(err, "0..402"));
    CHECK(wsm_sim_to_screen(&g, 10, -1, &sx, &sy, err, sizeof err) == -1);
    CHECK(wsm_sim_to_screen(&g, NAN, 1, &sx, &sy, err, sizeof err) == -1);
    wsm_sim_from_screen(&g, 801, 545, &x, &y);
    CHECK(near(x, 201) && near(y, 437));

    // Scaled to 50% with a taller (toolbar) title bar of 52 points: the title bar is measured, not assumed.
    wsm_sim_rect half = {10, 30, 201, 437 + 52};
    CHECK(wsm_sim_geometry(half, 402, 874, -1, &g, err, sizeof err) == 0);
    CHECK(near(g.scale, 0.5) && near(g.title_h, 52) && near(g.screen.y, 82));
    CHECK(wsm_sim_to_screen(&g, 100, 200, &sx, &sy, err, sizeof err) == 0 && near(sx, 60) && near(sy, 182));

    // A non-integer scale: window bounds are whole points, so the title bar comes out fractional.
    wsm_sim_rect odd = {0, 0, 300, 300 * 874.0 / 402 + 28};
    CHECK(wsm_sim_geometry(odd, 402, 874, -1, &g, err, sizeof err) == 0 && fabs(g.title_h - 28) < 1e-6);
    odd.h = floor(odd.h);   // rounding down by most of a point is still accepted
    CHECK(wsm_sim_geometry(odd, 402, 874, -1, &g, err, sizeof err) == 0 && g.title_h > 27 && g.title_h < 28);

    // Landscape: the screen is 874x402 points as shown.
    wsm_sim_rect land = {0, 25, 874, 402 + 28};
    CHECK(wsm_sim_geometry(land, 402, 874, -1, &g, err, sizeof err) == 0 && g.landscape && near(g.dev_w, 874) && near(g.dev_h, 402) &&
          near(g.title_h, 28) && near(g.screen.y, 53));
    CHECK(wsm_sim_to_screen(&g, 800, 10, &sx, &sy, err, sizeof err) == 0 && near(sx, 800) && near(sy, 63));
    CHECK(wsm_sim_to_screen(&g, 10, 800, &sx, &sy, err, sizeof err) == -1);

    // iPad Air 11" (820x1180) at 75%.
    wsm_sim_rect ipad = {0, 0, 615, 885 + 28};
    CHECK(wsm_sim_geometry(ipad, 820, 1180, -1, &g, err, sizeof err) == 0 && !g.landscape && near(g.scale, 0.75) && near(g.title_h, 28));

    // The bezel is shown (the window is wider than the screen by the frame): refused, with the fix.
    wsm_sim_rect bezel = {0, 0, 402 + 40, 874 + 40 + 28};
    CHECK(wsm_sim_geometry(bezel, 402, 874, -1, &g, err, sizeof err) == -1 && strstr(err, "ShowChrome") && strstr(err, "--title-bar"));
    // ... unless the title bar is given: the screen fills the height left, centred across.
    CHECK(wsm_sim_geometry(bezel, 402, 874, 28, &g, err, sizeof err) == 0 && !g.landscape);
    CHECK(near(g.screen.h, 914) && near(g.scale, 914.0 / 874) && near(g.screen.x + g.screen.w / 2, 221) && near(g.screen.y, 28));
    CHECK(wsm_sim_geometry(bezel, 402, 874, 2000, &g, err, sizeof err) == -1);
    // Forced title bar, landscape window.
    CHECK(wsm_sim_geometry(land, 402, 874, 28, &g, err, sizeof err) == 0 && g.landscape && near(g.scale, 1));

    // Nonsense in.
    CHECK(wsm_sim_geometry(win, 0, 874, -1, &g, err, sizeof err) == -1);
    wsm_sim_rect tiny = {0, 0, 2, 2};
    CHECK(wsm_sim_geometry(tiny, 402, 874, -1, &g, err, sizeof err) == -1);

    CHECK(wsm_sim_geometry(win, 402, 874, -1, &g, err, sizeof err) == 0);
    char *j = wsm_sim_geom_json(&win, &g);
    CHECK_STR(j, "{\"window\":[600,80,402,902],\"screen\":[600,108,402,874],\"points\":[402,874],\"scale\":1,\"title_bar\":28,"
                 "\"orientation\":\"portrait\"}");
    free(j);
}

static void test_scroll(void) {
    double f[2], t[2];
    CHECK(wsm_sim_scroll_path(402, 874, "down", 0.5, f, t) == 0 && near(f[0], 201) && near(f[1], 655.5) && near(t[1], 218.5) && near(t[0], 201));
    CHECK(wsm_sim_scroll_path(402, 874, "up", 0.5, f, t) == 0 && near(f[1], 218.5) && near(t[1], 655.5));
    CHECK(wsm_sim_scroll_path(402, 874, "right", 0.8, f, t) == 0 && near(f[0], 361.8) && near(t[0], 40.2) && near(f[1], 437));
    CHECK(wsm_sim_scroll_path(402, 874, "left", 0.8, f, t) == 0 && near(f[0], 40.2) && near(t[0], 361.8));
    CHECK(wsm_sim_scroll_path(402, 874, "sideways", 0.5, f, t) == -1);
    CHECK(wsm_sim_scroll_path(402, 874, "down", 0.95, f, t) == -1);   // would start at the edge
}

static int parse(wsm_sim_args *a, const char *a0, const char *a1, const char *a2, const char *a3, const char *a4, const char *a5,
                 const char *a6, char *err) {
    const char *v[7] = {a0, a1, a2, a3, a4, a5, a6};
    int n = 0;
    while (n < 7 && v[n]) n++;
    return wsm_sim_parse_args(n, v, a, err, 300);
}

static void test_args(void) {
    wsm_sim_args a;
    char err[300];
    CHECK(parse(&a, "list", NULL, NULL, NULL, NULL, NULL, NULL, err) == 0 && a.cmd == WSM_SIM_LIST && !a.json);
    CHECK(parse(&a, "list", "--json", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.json);
    CHECK(parse(&a, "list", "extra", NULL, NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "boot", "iPhone 16 Pro", NULL, NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.device, "iPhone 16 Pro") && !a.no_open);
    CHECK(parse(&a, "boot", "--no-open", "-d", "ABC", NULL, NULL, NULL, err) == 0 && !strcmp(a.device, "ABC") && a.no_open);
    CHECK(parse(&a, "boot", NULL, NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "usage: boot"));
    CHECK(parse(&a, "boot", "A", "B", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "boot", "A", "-d", "B", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "tap", "120", "300.5", NULL, NULL, NULL, NULL, err) == 0 && a.cmd == WSM_SIM_TAP && near(a.v[0], 120) && near(a.v[1], 300.5) &&
          a.ms == 100 && a.title_bar < 0 && !a.retry && !a.no_move);
    CHECK(parse(&a, "tap", "120", "300", "--ms", "800", "--device", "iPhone 15", err) == 0 && a.ms == 800 && !strcmp(a.device, "iPhone 15"));
    CHECK(parse(&a, "tap", "120", "300", "--title-bar", "52", NULL, NULL, err) == 0 && near(a.title_bar, 52));
    CHECK(parse(&a, "tap", "120", NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "usage: tap"));
    CHECK(parse(&a, "tap", "120", "-5", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "not a coordinate"));
    CHECK(parse(&a, "tap", "x", "5", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "tap", "1", "5", "--ms", "0", NULL, NULL, err) == -1);   // a tap is held at least 1 ms
    CHECK(parse(&a, "tap", "1", "5", "--repeat", "2", NULL, NULL, err) == -1 && strstr(err, "unknown option"));
    CHECK(parse(&a, "swipe", "200", "700", "200", "200", NULL, NULL, err) == 0 && a.ms == 300 && near(a.v[3], 200));
    CHECK(parse(&a, "swipe", "200", "700", "200", "200", "--ms", "0", err) == 0 && a.ms == 0);
    CHECK(parse(&a, "swipe", "200", "700", "200", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--ms", "10001", err) == -1);
    CHECK(parse(&a, "scroll", "down", NULL, NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.dir, "down") && a.repeat == 1 && a.ms == 250 &&
          near(a.distance, 0.5) && a.pause_ms == 200);
    CHECK(parse(&a, "scroll", "up", "--repeat", "10", "--distance", "0.7", NULL, err) == 0 && a.repeat == 10 && near(a.distance, 0.7));
    CHECK(parse(&a, "scroll", "up", "--repeat", "101", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "scroll", "up", "--distance", "1", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "scroll", "diagonal", NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "usage: scroll"));
    CHECK(parse(&a, "scroll", NULL, NULL, NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "type", "hello world", NULL, NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.text, "hello world") && !a.text_stdin);
    CHECK(parse(&a, "type", "--stdin", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.text_stdin && !a.text);
    CHECK(parse(&a, "type", "--stdin", "x", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "type", NULL, NULL, NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "type", "", NULL, NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "type", "--", "--not-an-option", NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.text, "--not-an-option"));
    CHECK(parse(&a, "home", NULL, NULL, NULL, NULL, NULL, NULL, err) == 0 && a.cmd == WSM_SIM_HOME);
    CHECK(parse(&a, "home", "-d", "X", NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.device, "X"));
    CHECK(parse(&a, "screenshot", "--base64", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.base64);
    CHECK(parse(&a, "screenshot", "--out", "/tmp/a.png", NULL, NULL, NULL, NULL, err) == 0 && !strcmp(a.out, "/tmp/a.png"));
    CHECK(parse(&a, "screenshot", "--out", "/tmp/a.png", "--base64", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "screenshot", "--title-bar", "3", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "geometry", "--json", "--title-bar", "0", NULL, NULL, NULL, err) == 0 && a.json && near(a.title_bar, 0));
    CHECK(parse(&a, "geometry", "--title-bar", "241", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "dance", NULL, NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "unknown command"));
    CHECK(wsm_sim_parse_args(0, NULL, &a, err, sizeof err) == -1);
    CHECK_STR(wsm_sim_cmd_name(WSM_SIM_SHOT), "screenshot");
    CHECK(wsm_sim_cmd_name(WSM_SIM_NCMDS) == NULL);
}

// The motion and fps options (findings from the real Mac: coarse scroll input, a missed first tap, fps of the mirror).
static void test_motion_args(void) {
    wsm_sim_args a;
    char err[300];
    CHECK(parse(&a, "tap", "1", "2", "--retry", NULL, NULL, NULL, err) == 0 && a.retry && a.ms == WSM_SIM_TAP_MS);
    CHECK(parse(&a, "tap", "1", "2", "--hz", "60", NULL, NULL, err) == -1);   // a tap has no motion
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--retry", NULL, err) == -1);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", NULL, NULL, err) == 0 && a.hz == 0 && a.ease == WSM_EASE_INOUT);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--hz", "240", err) == 0 && a.hz == 240);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--hz", "display", err) == 0 && a.hz == WSM_MOTION_HZ_DISPLAY);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--hz", "9", err) == -1 && strstr(err, "--hz"));
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--hz", "481", err) == -1);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--ease", "linear", err) == 0 && a.ease == WSM_EASE_LINEAR);
    CHECK(parse(&a, "swipe", "1", "2", "3", "4", "--ease", "bouncy", err) == -1 && strstr(err, "--ease"));
    CHECK(parse(&a, "scroll", "down", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.ease == WSM_EASE_FLING && a.hz == 0 && a.ms == WSM_SIM_SCROLL_MS);
    CHECK(parse(&a, "scroll", "down", "--ease", "out", "--hz", "120", NULL, err) == 0 && a.ease == WSM_EASE_OUT && a.hz == 120);
    CHECK(parse(&a, "scroll", "down", "--no-move", NULL, NULL, NULL, NULL, err) == 0 && a.no_move);
    CHECK(parse(&a, "geometry", "--no-move", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.no_move);
    CHECK(parse(&a, "list", "--no-move", NULL, NULL, NULL, NULL, NULL, err) == -1);
    // fps: the Simulator window's frames, optionally while scrolling.
    CHECK(parse(&a, "fps", NULL, NULL, NULL, NULL, NULL, NULL, err) == 0 && a.cmd == WSM_SIM_FPS && a.seconds == 5 && !a.dir[0] && !a.json);
    CHECK_STR(wsm_sim_cmd_name(WSM_SIM_FPS), "fps");
    CHECK(parse(&a, "fps", "--seconds", "10", "--scroll", "down", "--json", NULL, err) == 0 && a.seconds == 10 && !strcmp(a.dir, "down") &&
          a.json && a.ease == WSM_EASE_FLING && a.pause_ms == 100 && a.ms == WSM_SIM_SCROLL_MS && near(a.distance, 0.5));
    CHECK(parse(&a, "fps", "--scroll", "up", "--hz", "display", "--pause", "0", err) == 0 && a.hz == WSM_MOTION_HZ_DISPLAY &&
          a.pause_ms == 0);
    CHECK(parse(&a, "fps", "--scroll", "left", "--distance", "0.8", "--ms", "400", err) == 0 && near(a.distance, 0.8) && a.ms == 400);
    CHECK(parse(&a, "fps", "--seconds", "26", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "--seconds"));
    CHECK(parse(&a, "fps", "--seconds", "0", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "fps", "--scroll", "sideways", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "--scroll"));
    CHECK(parse(&a, "fps", "--hz", "60", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "go with --scroll"));
    CHECK(parse(&a, "fps", "--pause", "50", NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "fps", "extra", NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "usage: fps"));
    CHECK(parse(&a, "fps", "--retry", NULL, NULL, NULL, NULL, NULL, err) == -1);
    // fps keeps the content moving for the whole count: it flings back and forth unless --one-way.
    CHECK(parse(&a, "fps", "--scroll", "down", NULL, NULL, NULL, NULL, err) == 0 && a.bounce == 1 && a.capture == WSM_CAPTURE_AUTO);
    CHECK(parse(&a, "fps", "--scroll", "down", "--one-way", NULL, NULL, NULL, err) == 0 && a.bounce == 0);
    CHECK(parse(&a, "fps", "--one-way", NULL, NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "go with --scroll"));
    CHECK(parse(&a, "fps", NULL, NULL, NULL, NULL, NULL, NULL, err) == 0 && a.bounce == 0);
    CHECK(parse(&a, "fps", "--capture", "window-poll", NULL, NULL, NULL, NULL, err) == 0 && a.capture == WSM_CAPTURE_POLL);
    CHECK(parse(&a, "fps", "--capture", "sck", "--scroll", "up", NULL, NULL, err) == 0 && a.capture == WSM_CAPTURE_SCK);
    CHECK(parse(&a, "fps", "--capture", "vnc", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "--capture"));
    CHECK(parse(&a, "scroll", "down", "--capture", "sck", NULL, NULL, NULL, err) == -1);
    // scroll for a time, back and forth (what `wsm sim fps --method mirror` runs).
    CHECK(parse(&a, "scroll", "down", NULL, NULL, NULL, NULL, NULL, err) == 0 && a.seconds == 0 && !a.bounce);
    CHECK(parse(&a, "scroll", "down", "--seconds", "8", "--bounce", NULL, NULL, err) == 0 && a.seconds == 8 && a.bounce);
    CHECK(parse(&a, "scroll", "down", "--seconds", "301", NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "scroll", "down", "--seconds", "8", "--repeat", "3", NULL, err) == -1 && strstr(err, "not both"));
    CHECK(parse(&a, "tap", "1", "2", "--bounce", NULL, NULL, NULL, err) == -1);
    // --ready: the line the mirror method waits for, only with --seconds
    CHECK(parse(&a, "scroll", "up", "--seconds", "9", "--ready", NULL, NULL, err) == 0 && a.ready && a.seconds == 9);
    CHECK(parse(&a, "scroll", "up", "--ready", NULL, NULL, NULL, NULL, err) == -1 && strstr(err, "--seconds"));
    CHECK(parse(&a, "fps", "--ready", NULL, NULL, NULL, NULL, NULL, err) == -1);
    CHECK(parse(&a, "fps", "--capture", "window-server", NULL, NULL, NULL, NULL, err) == 0 && a.capture == WSM_CAPTURE_SERVER);
    CHECK(strcmp(WSM_SIM_READY_LINE, "wsm-sim: scrolling") == 0);   // Windows' sim_cli.hpp waits for this text
}

// A 2560x1440 main display (menu bar 25 pt, Dock at the bottom) and a 1920x1080 one to its left.
static const char *kDisplays =
    "{\"ok\":true,\"windows\":[],\"displays\":["
    "{\"x\":0,\"y\":0,\"width\":2560,\"height\":1440,\"main\":true,\"visible\":[0,25,2560,1345],\"hz\":120},"
    "{\"x\":-1920,\"y\":0,\"width\":1920,\"height\":1080,\"main\":false,\"visible\":[-1920,0,1920,1080]},"
    "{\"x\":\"bad\"},{\"x\":0,\"y\":0,\"width\":0,\"height\":10}]}";

static void test_displays(void) {
    wsm_sim_display d[4];
    int n = wsm_sim_parse_displays(kDisplays, strlen(kDisplays), d, 4);
    CHECK(n == 2);
    CHECK(d[0].main && near(d[0].r.w, 2560) && near(d[0].visible.y, 25) && near(d[0].visible.h, 1345) && near(d[0].hz, 120));
    CHECK(!d[1].main && near(d[1].r.x, -1920) && near(d[1].hz, 0));
    CHECK(wsm_sim_parse_displays(kDisplays, strlen(kDisplays), d, 1) == 1);
    const char *none = "{\"ok\":true,\"windows\":[]}", *bad = "{\"displays\":3}";
    CHECK(wsm_sim_parse_displays(none, strlen(none), d, 4) == 0);   // an older agent: nothing to go by
    CHECK(wsm_sim_parse_displays(bad, strlen(bad), d, 4) == -1);
    CHECK(wsm_sim_parse_displays("{", 1, d, 4) == -1);
    // no "visible": the whole display
    const char *bare = "{\"displays\":[{\"x\":0,\"y\":0,\"width\":1440,\"height\":900}]}";
    CHECK(wsm_sim_parse_displays(bare, strlen(bare), d, 4) == 1 && near(d[0].visible.w, 1440) && !d[0].main);

    n = wsm_sim_parse_displays(kDisplays, strlen(kDisplays), d, 4);
    double x = -1, y = -1;
    // On the main display, on the left one, and across both: left alone.
    CHECK(wsm_sim_place((wsm_sim_rect){100, 100, 456, 972}, d, n, &x, &y) == 0 && near(x, -1));
    CHECK(wsm_sim_place((wsm_sim_rect){-1800, 50, 456, 972}, d, n, &x, &y) == 0);
    CHECK(wsm_sim_place((wsm_sim_rect){-200, 50, 456, 972}, d, n, &x, &y) == 0);
    // What the Mac showed: x = 2560, just past the main display's right edge.
    CHECK(wsm_sim_place((wsm_sim_rect){2560, 100, 456, 972}, d, n, &x, &y) == 1 && near(x, 1052) && near(y, 25));
    // Half off the bottom, and below the shorter left display.
    CHECK(wsm_sim_place((wsm_sim_rect){500, 1000, 456, 972}, d, n, &x, &y) == 1);
    CHECK(wsm_sim_place((wsm_sim_rect){-1000, 1100, 456, 300}, d, n, &x, &y) == 1);
    // Taller than the visible area: moved to the top, and the caller is told it still won't all show.
    CHECK(wsm_sim_place((wsm_sim_rect){3000, 0, 600, 1400}, d, n, &x, &y) == 2 && near(x, 980) && near(y, 25));
    CHECK(wsm_sim_place((wsm_sim_rect){3000, 0, 3000, 400}, d, n, &x, &y) == 2 && near(x, 0));
    // No main display flagged: the first one.
    d[0].main = 0;
    CHECK(wsm_sim_place((wsm_sim_rect){5000, 0, 460, 400}, d, n, &x, &y) == 1 && near(x, 1050));
    CHECK(wsm_sim_place((wsm_sim_rect){5000, 0, 460, 400}, d, 0, &x, &y) == -1);
    CHECK(wsm_sim_place((wsm_sim_rect){5000, 0, 0, 400}, d, n, &x, &y) == -1);
}

int main(void) {
    test_simctl();
    test_pick();
    test_windows();
    test_geometry();
    test_scroll();
    test_args();
    test_motion_args();
    test_displays();
    return test_summary("test_sim");
}
