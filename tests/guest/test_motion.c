// Unit tests for common/wsm_motion.c: ease curves, path sampling, the tick clock, frame statistics.
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_motion.h"

#include <math.h>

static int near(double a, double b, double eps) { return fabs(a - b) <= eps; }

static void test_ease(void) {
    for (int e = 0; e < WSM_EASE_N; e++) {
        CHECK(wsm_ease_name(e) != NULL);
        CHECK_INT(wsm_ease_from_name(wsm_ease_name(e)), e);
        CHECK(wsm_ease_apply(e, 0) == 0);
        CHECK(wsm_ease_apply(e, 1) == 1);
        CHECK(wsm_ease_apply(e, -3) == 0);
        CHECK(wsm_ease_apply(e, 7) == 1);
        CHECK(wsm_ease_apply(e, NAN) == 0);
        double prev = 0;
        int mono = 1;
        for (int i = 1; i <= 1000; i++) {
            double v = wsm_ease_apply(e, i / 1000.0);
            if (v < prev - 1e-12 || v > 1 + 1e-12) mono = 0;
            prev = v;
        }
        CHECK(mono);
    }
    CHECK_INT(wsm_ease_from_name("bounce"), -1);
    CHECK_INT(wsm_ease_from_name(NULL), -1);
    CHECK(wsm_ease_name(WSM_EASE_N) == NULL);
    CHECK_STR(wsm_ease_name(WSM_EASE_FLING), "fling");
    CHECK_STR(wsm_ease_name(WSM_EASE_INOUT), "in-out");
    CHECK(near(wsm_ease_apply(WSM_EASE_LINEAR, 0.25), 0.25, 1e-12));
    CHECK(near(wsm_ease_apply(WSM_EASE_INOUT, 0.5), 0.5, 1e-12));

    // speed at the start and the end (finite differences)
    const double h = 1e-4;
    double s0, s1;
    // in-out: at rest at both ends
    s0 = wsm_ease_apply(WSM_EASE_INOUT, h) / h;
    s1 = (1 - wsm_ease_apply(WSM_EASE_INOUT, 1 - h)) / h;
    CHECK(s0 < 0.01 && s1 < 0.01);
    // out: fast start, stops
    s0 = wsm_ease_apply(WSM_EASE_OUT, h) / h;
    s1 = (1 - wsm_ease_apply(WSM_EASE_OUT, 1 - h)) / h;
    CHECK(s0 > 2.5 && s1 < 0.01);
    // fling: lifts while still moving (a flick), slower than its top speed, which comes early
    double top = 0, top_at = 0;
    for (int i = 1; i < 1000; i++) {
        double u = i / 1000.0, s = (wsm_ease_apply(WSM_EASE_FLING, u + h) - wsm_ease_apply(WSM_EASE_FLING, u)) / h;
        if (s > top) { top = s; top_at = u; }
    }
    s0 = wsm_ease_apply(WSM_EASE_FLING, h) / h;
    s1 = (1 - wsm_ease_apply(WSM_EASE_FLING, 1 - h)) / h;
    CHECK(s1 > 0.4 * top && s1 < 0.7 * top);    // decelerating, but not to a stop
    CHECK(s0 > 0.2 * top && s0 < 0.5 * top);    // touches down already moving, then speeds up
    CHECK(top_at > 0.1 && top_at < 0.3);
    // more than half the distance is covered in the first half of the time (decelerating overall)
    CHECK(wsm_ease_apply(WSM_EASE_FLING, 0.5) > 0.5);
}

static void test_path(void) {
    const double line[2][2] = {{0, 0}, {100, 0}};
    const double ell[3][2] = {{0, 0}, {30, 0}, {30, 40}};
    const double one[1][2] = {{5, 6}};
    const double same[2][2] = {{7, 7}, {7, 7}};
    double x, y;
    CHECK(near(wsm_path_length(line, 2), 100, 1e-9));
    CHECK(near(wsm_path_length(ell, 3), 70, 1e-9));
    wsm_path_at(line, 2, 0.25, &x, &y);
    CHECK(near(x, 25, 1e-9) && near(y, 0, 1e-9));
    wsm_path_at(ell, 3, 0.5, &x, &y);   // 35 of 70: 5 up the second leg
    CHECK(near(x, 30, 1e-9) && near(y, 5, 1e-9));
    wsm_path_at(ell, 3, 30.0 / 70, &x, &y);
    CHECK(near(x, 30, 1e-9) && near(y, 0, 1e-9));
    wsm_path_at(ell, 3, 1.5, &x, &y);
    CHECK(x == 30 && y == 40);
    wsm_path_at(ell, 3, -1, &x, &y);
    CHECK(x == 0 && y == 0);
    wsm_path_at(one, 1, 0.5, &x, &y);
    CHECK(x == 5 && y == 6);
    wsm_path_at(same, 2, 0.5, &x, &y);
    CHECK(x == 7 && y == 7);
    // sub-point positions are kept (no rounding to whole points)
    const double fine[2][2] = {{0, 0}, {1, 0}};
    wsm_path_at(fine, 2, 0.3, &x, &y);
    CHECK(near(x, 0.3, 1e-12));
}

static void test_clock(void) {
    CHECK(wsm_motion_hz_valid(0));
    CHECK(wsm_motion_hz_valid(WSM_MOTION_HZ_DISPLAY));
    CHECK(wsm_motion_hz_valid(10) && wsm_motion_hz_valid(120) && wsm_motion_hz_valid(480));
    CHECK(!wsm_motion_hz_valid(9) && !wsm_motion_hz_valid(481) && !wsm_motion_hz_valid(-2));
    CHECK_INT(wsm_motion_hz_resolve(0, 60), 120);
    CHECK_INT(wsm_motion_hz_resolve(90, 60), 90);
    CHECK_INT(wsm_motion_hz_resolve(WSM_MOTION_HZ_DISPLAY, 59.94), 60);
    CHECK_INT(wsm_motion_hz_resolve(WSM_MOTION_HZ_DISPLAY, 0), 120);    // a VM display often reports 0 Hz
    CHECK_INT(wsm_motion_hz_resolve(WSM_MOTION_HZ_DISPLAY, 1000), 120);
    CHECK_INT(wsm_motion_period_ns(120), 8333333);
    CHECK_INT(wsm_motion_period_ns(60), 16666667);
    CHECK_INT(wsm_motion_period_ns(5), 8333333);
    const uint64_t s = 1000000000ull, p = 8333333;
    CHECK(wsm_motion_next_tick(s, p, s) == s + p);
    CHECK(wsm_motion_next_tick(s, p, s + p - 1) == s + p);
    CHECK(wsm_motion_next_tick(s, p, s + p) == s + 2 * p);          // strictly after now
    CHECK(wsm_motion_next_tick(s, p, s + 10 * p + 5) == s + 11 * p);  // late: missed ticks are skipped, the grid stays
    CHECK(wsm_motion_next_tick(s, p, s - 50) == s + p);
    CHECK(wsm_motion_next_tick(s, 0, s) == s + 1);
    const uint64_t d = 300000000ull;
    CHECK(wsm_motion_deadline(s, p, d, s) == s + p);
    CHECK(wsm_motion_deadline(s, p, d, s + 35 * p) == s + d);          // tick 36 is 12 ns short of the end: the end
    CHECK(wsm_motion_deadline(s, p, d, s + d + 5) == s + d);           // late past the end: the end at once
    CHECK(wsm_motion_deadline(s, p, d, s + 30 * p + 7) == s + 31 * p);
    CHECK(wsm_motion_deadline(s, p, 0, s) == s);
}

static void test_plan(void) {
    const double sw[2][2] = {{100, 600}, {100, 200}};
    double out[2000][2];
    // 300 ms at 120 Hz: 36 ticks, the last at the end exactly
    int k = wsm_motion_plan(sw, 2, WSM_EASE_INOUT, 300, 120, out, 2000);
    CHECK_INT(k, 36);
    CHECK(out[k - 1][0] == 100 && out[k - 1][1] == 200);
    int mono = 1;
    for (int i = 1; i < k; i++) if (out[i][1] > out[i - 1][1] + 1e-9) mono = 0;
    CHECK(mono);
    // no step is larger than the fastest moment allows: in-out tops out at 1.5x the mean speed (400 pt / 36 ticks)
    double maxstep = 0;
    for (int i = 1; i < k; i++) maxstep = fmax(maxstep, fabs(out[i][1] - out[i - 1][1]));
    CHECK(maxstep < 1.55 * 400.0 / 36);
    // the same gesture at 60 Hz is half the events; at the default (0) it is 120 Hz
    CHECK_INT(wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 300, 60, out, 2000), 18);
    CHECK_INT(wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 300, 0, out, 2000), 36);
    CHECK_INT(wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 250, 120, out, 2000), 30);
    // linear at 120 Hz: even steps
    k = wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 300, 120, out, 2000);
    CHECK(near(out[0][1], 600 - 400.0 / 36, 0.01));
    // fling: the last step is still a real move (the finger lifts moving), smaller than the biggest
    k = wsm_motion_plan(sw, 2, WSM_EASE_FLING, 250, 120, out, 2000);
    double last = fabs(out[k - 1][1] - out[k - 2][1]), big = 0;
    for (int i = 1; i < k; i++) big = fmax(big, fabs(out[i][1] - out[i - 1][1]));
    CHECK(last > 0.4 * big && last < 0.75 * big);
    // zero length: one event at the end; max caps
    CHECK_INT(wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 0, 120, out, 2000), 1);
    CHECK_INT(wsm_motion_plan(sw, 2, WSM_EASE_LINEAR, 1000, 120, out, 10), 10);
    CHECK_INT(wsm_motion_plan(sw, 0, WSM_EASE_LINEAR, 100, 120, out, 10), 0);
    double x, y;
    CHECK(wsm_motion_point(sw, 2, WSM_EASE_LINEAR, 150000000ull, 300000000ull, &x, &y) == 0 && near(y, 400, 1e-9));
    CHECK(wsm_motion_point(sw, 2, WSM_EASE_LINEAR, 400000000ull, 300000000ull, &x, &y) == 1 && y == 200);
}

static void test_frames(void) {
    wsm_frame_stats s;
    CHECK_INT(wsm_frame_stats_of(NULL, 0, 10, 10, &s), -1);
    // 60 Hz for one second
    uint64_t t[200];
    int n = 0;
    for (int i = 0; i < 60; i++) t[n++] = 1000000000ull + (uint64_t)i * 16666667ull + 1000;
    CHECK_INT(wsm_frame_stats_of(t, n, 1000000000ull, 2000000000ull, &s), 0);
    CHECK_INT(s.frames, 60);
    CHECK(near(s.fps, 60, 0.01));
    CHECK(near(s.p50_ms, 16.67, 0.01) && near(s.p95_ms, 16.67, 0.01));
    CHECK(s.max_ms < 17);
    // frames outside the span are not counted
    CHECK_INT(wsm_frame_stats_of(t, n, 1000000000ull, 1500000000ull, &s), 0);
    CHECK_INT(s.frames, 30);
    // a 200 ms stall in the middle shows in max and p95, not in p50
    n = 0;
    uint64_t at = 0;
    for (int i = 0; i < 50; i++) { at += i == 25 ? 200000000ull : 16666667ull; t[n++] = at; }
    CHECK_INT(wsm_frame_stats_of(t, n, 0, at + 1, &s), 0);
    CHECK(near(s.p50_ms, 16.67, 0.01));
    CHECK(near(s.max_ms, 200, 0.01));
    // nothing changed: 0 fps, the whole span is the longest gap
    CHECK_INT(wsm_frame_stats_of(t, 0, 0, 3000000000ull, &s), 0);
    CHECK_INT(s.frames, 0);
    CHECK(s.fps == 0 && near(s.max_ms, 3000, 1e-6) && s.p50_ms == 0);
    // one frame late in the span: the leading edge is the stall
    t[0] = 900000000ull;
    CHECK_INT(wsm_frame_stats_of(t, 1, 0, 1000000000ull, &s), 0);
    CHECK(s.frames == 1 && near(s.max_ms, 900, 1e-6));
    CHECK(s.moving_s == 0 && s.moving_fps == 0);
}

// Moving time: quarter seconds with at least 8 frames a second.
static void test_moving(void) {
    wsm_frame_stats s;
    static uint64_t t[1000];
    int n = 0;
    // 60 fps for the first 2 s of 4, then nothing: 2 s moving at 60
    for (int i = 0; i < 120; i++) t[n++] = (uint64_t)i * 16666667ull;
    CHECK_INT(wsm_frame_stats_of(t, n, 0, 4000000000ull, &s), 0);
    CHECK(near(s.moving_s, 2.0, 1e-9));
    CHECK(near(s.moving_fps, 60, 0.01));
    CHECK(near(s.fps, 30, 0.01));
    // a frame every 300 ms (3.3 fps) is never moving
    n = 0;
    for (int i = 0; i < 13; i++) t[n++] = (uint64_t)i * 300000000ull;
    CHECK_INT(wsm_frame_stats_of(t, n, 0, 4000000000ull, &s), 0);
    CHECK(s.moving_s == 0 && s.moving_fps == 0);
    // all of a 1.1 s span at 60: the short last bin (0.1 s) counts by its own length
    n = 0;
    for (int i = 0; i < 66; i++) t[n++] = (uint64_t)i * 16666667ull;
    CHECK_INT(wsm_frame_stats_of(t, n, 0, 1100000000ull, &s), 0);
    CHECK(near(s.moving_s, 1.1, 1e-9));
}

static void test_capture_names(void) {
    CHECK_STR(wsm_capture_name(WSM_CAPTURE_AUTO), "auto");
    CHECK_STR(wsm_capture_name(WSM_CAPTURE_DISPLAY), "display-stream");
    CHECK(wsm_capture_name(WSM_CAPTURE_N) == NULL && wsm_capture_name(-1) == NULL);
    CHECK(wsm_capture_from_name("sck") == WSM_CAPTURE_SCK && wsm_capture_from_name("screencapturekit") == WSM_CAPTURE_SCK);
    CHECK(wsm_capture_from_name("window-poll") == WSM_CAPTURE_POLL && wsm_capture_from_name("auto") == WSM_CAPTURE_AUTO);
    CHECK(wsm_capture_from_name("window-server") == WSM_CAPTURE_SERVER);
    CHECK_STR(wsm_capture_name(WSM_CAPTURE_SERVER), "window-server");
    CHECK(WSM_CAPTURE_SERVER < WSM_CAPTURE_POLL && WSM_CAPTURE_DISPLAY < WSM_CAPTURE_SERVER);   // auto's order
    CHECK(wsm_capture_from_name("vnc") == -1 && wsm_capture_from_name(NULL) == -1 && wsm_capture_from_name("") == -1);
}

int main(void) {
    test_ease();
    test_path();
    test_clock();
    test_plan();
    test_frames();
    test_moving();
    test_capture_names();
    return test_summary("test_motion");
}
