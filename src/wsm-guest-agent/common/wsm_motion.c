// See wsm_motion.h.
#include "wsm_motion.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *const kEase[WSM_EASE_N] = {"linear", "in-out", "out", "fling"};

const char *wsm_ease_name(int ease) { return ease >= 0 && ease < WSM_EASE_N ? kEase[ease] : NULL; }

int wsm_ease_from_name(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < WSM_EASE_N; i++) if (!strcmp(name, kEase[i])) return i;
    return -1;
}

// fling: the finger's speed rises from kFlingV0 to 1 over the first kFlingA of the time, then falls linearly to
// kFlingEnd at the lift. Progress is the integral of that speed, normalised to end at 1.
#define kFlingV0  0.35
#define kFlingA   0.2
#define kFlingEnd 0.55
static double fling_raw(double u) {
    if (u <= kFlingA) return kFlingV0 * u + (1 - kFlingV0) * u * u / (2 * kFlingA);
    const double at_a = kFlingV0 * kFlingA + (1 - kFlingV0) * kFlingA / 2, d = u - kFlingA;
    return at_a + d - (1 - kFlingEnd) * d * d / (2 * (1 - kFlingA));
}

double wsm_ease_apply(int ease, double u) {
    if (!(u > 0)) return 0;   // also NaN
    if (u >= 1) return 1;
    switch (ease) {
        case WSM_EASE_INOUT: return u * u * (3 - 2 * u);
        case WSM_EASE_OUT: { const double v = 1 - u; return 1 - v * v * v; }
        case WSM_EASE_FLING: return fling_raw(u) / fling_raw(1);
        default: return u;
    }
}

double wsm_path_length(const double (*pts)[2], int n) {
    double total = 0;
    for (int i = 1; i < n; i++) total += hypot(pts[i][0] - pts[i - 1][0], pts[i][1] - pts[i - 1][1]);
    return total;
}

void wsm_path_at(const double (*pts)[2], int n, double f, double *x, double *y) {
    if (n <= 0) { *x = *y = 0; return; }
    const double total = wsm_path_length(pts, n);
    if (n == 1 || total <= 0 || !(f > 0)) { *x = pts[0][0]; *y = pts[0][1]; return; }
    if (f >= 1) { *x = pts[n - 1][0]; *y = pts[n - 1][1]; return; }
    double d = total * f;
    for (int i = 1; i < n; i++) {
        const double seg = hypot(pts[i][0] - pts[i - 1][0], pts[i][1] - pts[i - 1][1]);
        if (d <= seg || i == n - 1) {
            const double t = seg > 0 ? fmin(1.0, d / seg) : 1.0;
            *x = pts[i - 1][0] + (pts[i][0] - pts[i - 1][0]) * t;
            *y = pts[i - 1][1] + (pts[i][1] - pts[i - 1][1]) * t;
            return;
        }
        d -= seg;
    }
}

int wsm_motion_hz_valid(int hz) {
    return hz == 0 || hz == WSM_MOTION_HZ_DISPLAY || (hz >= WSM_MOTION_HZ_MIN && hz <= WSM_MOTION_HZ_MAX);
}

int wsm_motion_hz_resolve(int hz, double display_hz) {
    if (hz == WSM_MOTION_HZ_DISPLAY) {
        if (display_hz >= WSM_MOTION_HZ_MIN && display_hz <= WSM_MOTION_HZ_MAX) return (int)lround(display_hz);
        return WSM_MOTION_HZ_DEFAULT;
    }
    if (hz >= WSM_MOTION_HZ_MIN && hz <= WSM_MOTION_HZ_MAX) return hz;
    return WSM_MOTION_HZ_DEFAULT;
}

uint64_t wsm_motion_period_ns(int hz) {
    if (hz < WSM_MOTION_HZ_MIN || hz > WSM_MOTION_HZ_MAX) hz = WSM_MOTION_HZ_DEFAULT;
    return (1000000000ull + (uint64_t)hz / 2) / (uint64_t)hz;
}

uint64_t wsm_motion_next_tick(uint64_t start_ns, uint64_t period_ns, uint64_t now_ns) {
    if (period_ns == 0) period_ns = 1;
    if (now_ns < start_ns) return start_ns + period_ns;
    return start_ns + ((now_ns - start_ns) / period_ns + 1) * period_ns;
}

uint64_t wsm_motion_deadline(uint64_t start_ns, uint64_t period_ns, uint64_t duration_ns, uint64_t now_ns) {
    const uint64_t end = start_ns + duration_ns, next = wsm_motion_next_tick(start_ns, period_ns, now_ns);
    if (next >= end || end - next < period_ns / 2) return end;
    return next;
}

int wsm_motion_point(const double (*pts)[2], int n, int ease, uint64_t elapsed_ns, uint64_t duration_ns, double *x, double *y) {
    if (duration_ns == 0 || elapsed_ns >= duration_ns) {
        wsm_path_at(pts, n, 1.0, x, y);
        return 1;
    }
    wsm_path_at(pts, n, wsm_ease_apply(ease, (double)elapsed_ns / (double)duration_ns), x, y);
    return 0;
}

int wsm_motion_plan(const double (*pts)[2], int n, int ease, int duration_ms, int hz, double (*out)[2], int max) {
    if (n < 1 || max < 1 || duration_ms < 0) return 0;
    const uint64_t period = wsm_motion_period_ns(wsm_motion_hz_resolve(hz, 0)), dur = (uint64_t)duration_ms * 1000000ull;
    int k = 0;
    uint64_t now = 0;   // as if every event went out exactly on its deadline
    for (;;) {
        now = wsm_motion_deadline(0, period, dur, now);
        const int done = wsm_motion_point(pts, n, ease, now, dur, &out[k][0], &out[k][1]);
        k++;
        if (done || k >= max) break;
    }
    return k;
}

static int cmp_d(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double rank(const double *v, int n, double q) {   // nearest rank, v sorted
    int i = (int)ceil(q * n) - 1;
    if (i < 0) i = 0;
    if (i >= n) i = n - 1;
    return v[i];
}

int wsm_frame_stats_of(const uint64_t *t_ns, int n, uint64_t from_ns, uint64_t to_ns, wsm_frame_stats *out) {
    memset(out, 0, sizeof *out);
    if (to_ns <= from_ns) return -1;
    out->seconds = (double)(to_ns - from_ns) / 1e9;
    double *gaps = n > 1 ? malloc(sizeof(double) * (size_t)n) : NULL;
    int ng = 0;
    uint64_t prev = 0, first = 0;
    for (int i = 0; i < n; i++) {
        const uint64_t t = t_ns[i];
        if (t < from_ns || t >= to_ns) continue;
        if (out->frames == 0) first = t;
        else if (gaps && t >= prev) gaps[ng++] = (double)(t - prev) / 1e6;
        prev = t;
        out->frames++;
    }
    out->fps = out->frames / out->seconds;
    if (out->frames == 0) {
        out->max_ms = out->seconds * 1000;
    } else {
        double edge = (double)(first - from_ns) / 1e6, tail = (double)(to_ns - prev) / 1e6;
        out->max_ms = edge > tail ? edge : tail;
    }
    if (ng > 0) {
        qsort(gaps, (size_t)ng, sizeof gaps[0], cmp_d);
        out->p50_ms = rank(gaps, ng, 0.50);
        out->p95_ms = rank(gaps, ng, 0.95);
        if (gaps[ng - 1] > out->max_ms) out->max_ms = gaps[ng - 1];
    }
    free(gaps);
    // Moving: quarter seconds from from_ns (the last may be shorter) with at least WSM_MOVING_FPS frames a second.
    const uint64_t bin = (uint64_t)WSM_MOVING_BIN_MS * 1000000ull;
    int moving_frames = 0;
    for (uint64_t b0 = from_ns; b0 < to_ns; b0 += bin) {
        const uint64_t b1 = to_ns - b0 < bin ? to_ns : b0 + bin;
        int k = 0;
        for (int i = 0; i < n; i++) if (t_ns[i] >= b0 && t_ns[i] < b1) k++;
        const double len = (double)(b1 - b0) / 1e9;
        if (k >= WSM_MOVING_FPS * len) { out->moving_s += len; moving_frames += k; }
    }
    out->moving_fps = out->moving_s > 0 ? moving_frames / out->moving_s : 0;
    return 0;
}

static const char *const kCaptures[WSM_CAPTURE_N] = {"auto", "screencapturekit", "display-stream", "window-server", "window-poll"};
const char *wsm_capture_name(int c) { return c >= 0 && c < WSM_CAPTURE_N ? kCaptures[c] : NULL; }
int wsm_capture_from_name(const char *name) {
    if (!name) return -1;
    if (!strcmp(name, "sck")) return WSM_CAPTURE_SCK;
    for (int i = 0; i < WSM_CAPTURE_N; i++)
        if (!strcmp(name, kCaptures[i])) return i;
    return -1;
}
