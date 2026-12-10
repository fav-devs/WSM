// wsm_winshot canvas-display commands (WARP, DISPLAYS, WINSTATE, FULLSCREEN): argument parsing and the reply texts.
// The host's parsers read these same texts in tests/wsm_canvas_tests.cpp.
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_canvas.h"

static void test_warp(void) {
    long x = 0, y = 0;
    const char *ok[2] = {"2600", "200"};
    CHECK_INT(wsm_canvas_parse_warp(ok, 2, &x, &y), 0);
    CHECK_INT(x, 2600); CHECK_INT(y, 200);
    const char *neg[2] = {"-1920", "-5"};
    CHECK_INT(wsm_canvas_parse_warp(neg, 2, &x, &y), 0);
    CHECK_INT(x, -1920);
    const char *big[2] = {"40000", "0"};
    CHECK_INT(wsm_canvas_parse_warp(big, 2, &x, &y), -1);
    const char *frac[2] = {"1.5", "0"};
    CHECK_INT(wsm_canvas_parse_warp(frac, 2, &x, &y), -1);
    CHECK_INT(wsm_canvas_parse_warp(ok, 1, &x, &y), -1);
}

static void test_wid_and_fullscreen(void) {
    unsigned long wid = 0;
    int on = -1;
    const char *w[1] = {"64"};
    CHECK_INT(wsm_canvas_parse_wid(w, 1, &wid), 0);
    CHECK_INT(wid, 64);
    const char *zero[1] = {"0"};
    CHECK_INT(wsm_canvas_parse_wid(zero, 1, &wid), -1);
    const char *fs[2] = {"64", "0"};
    CHECK_INT(wsm_canvas_parse_fullscreen(fs, 2, &wid, &on), 0);
    CHECK_INT(on, 0);
    const char *bad[2] = {"64", "2"};
    CHECK_INT(wsm_canvas_parse_fullscreen(bad, 2, &wid, &on), -1);
    CHECK_INT(wsm_canvas_parse_fullscreen(fs, 1, &wid, &on), -1);
}

static void test_displays(void) {
    wsm_canvas_display d[2] = {{836014528ul, 0, 0, 2560, 1440, 1.0, 1}, {836014529ul, 2560, 0, 2560, 1440, 2.0, 0}};
    char buf[256];
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, d, 2) > 0);
    CHECK_STR(buf, "DISPLAYS 2 836014528,0,0,2560,1440,1,1;836014529,2560,0,2560,1440,2,0");
    d[1].scale = 1.5;
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, d, 2) > 0);
    CHECK(strstr(buf, ",1.5,0") != NULL);
    d[1].scale = 1.25;
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, d, 2) > 0);
    CHECK(strstr(buf, ",1.25,0") != NULL);
    d[1].scale = 0;                                       // nonsense scale: written as 1
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, d, 2) > 0);
    CHECK(strstr(buf, ",1,0") != NULL);
    CHECK_INT(wsm_canvas_format_displays(buf, 16, d, 2), -1);   // too small: an error, never a cut line
    CHECK_INT(wsm_canvas_format_displays(buf, sizeof buf, d, 17), -1);
    CHECK(wsm_canvas_format_displays(buf, sizeof buf, NULL, 0) > 0);
    CHECK_STR(buf, "DISPLAYS 0");
}

static void test_winstate(void) {
    char buf[160];
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 64, 0, 0, "AXStandardWindow", 0) > 0);
    CHECK_STR(buf, "WINSTATE 64 fullscreen=0 minimized=0 role=AXStandardWindow modal=0");
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 7, 1, 1, "AX Dialog; x=1", 1) > 0);
    CHECK_STR(buf, "WINSTATE 7 fullscreen=1 minimized=1 role=AXDialogx1 modal=1");
    CHECK(wsm_canvas_format_winstate(buf, sizeof buf, 7, 0, 0, "", 0) > 0);
    CHECK_STR(buf, "WINSTATE 7 fullscreen=0 minimized=0 role=none modal=0");
    CHECK_INT(wsm_canvas_format_winstate(buf, 10, 7, 0, 0, "AXStandardWindow", 0), -1);
}

int main(void) {
    test_warp();
    test_wid_and_fullscreen();
    test_displays();
    test_winstate();
    return test_summary("test_canvas");
}
