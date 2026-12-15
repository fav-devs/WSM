// wsm_winshot's PLACE command, the pure part (no AppKit; unit-tested on Linux in tests/guest/test_place.c).
//
//   PLACE <wid> <x> <y> <w> <h>     move and size the window with that CGWindowID to that frame
//                                   (screen points, top-left origin, as CGWindowList reports them)
//   reply  "PLACED <wid> <x> <y> <w> <h>"   the frame the window really has afterwards (an app may refuse
//                                           a size: minimum/maximum sizes, fixed-size panels)
//      or  "ERR place <wid> <reason>"
//
// The window is found among its app's Accessibility windows by _AXUIElementGetWindow when that private call
// exists, else by its frame: the AX window whose position and size match the CGWindowList bounds
// (wsm_place_match). Two equally good matches mean "not found" rather than moving the wrong window.
// Header-only so wsm_winshot (built from one .m file) needs nothing else on its command line.
#ifndef WSM_PLACE_H
#define WSM_PLACE_H
#include <stdlib.h>
#include <string.h>

#define WSM_PLACE_MAX_COORD 32000      // points; anything bigger is a bad request
#define WSM_PLACE_MIN_SIZE  1
#define WSM_PLACE_MATCH_TOL 2          // points of slack per edge between AX and CGWindowList frames

typedef struct { double x, y, w, h; } wsm_place_rect;
typedef struct { unsigned long wid; long x, y, w, h; } wsm_place_req;

// A decimal integer, optionally negative, and nothing else. 0 on success.
static inline int wsm_place_int(const char *s, long lo, long hi, long *out) {
    if (!s || !*s) return -1;
    const char *p = s;
    if (*p == '-') p++;
    if (!*p || strlen(p) > 9) return -1;
    for (const char *q = p; *q; q++) if (*q < '0' || *q > '9') return -1;
    long v = strtol(s, NULL, 10);
    if (v < lo || v > hi) return -1;
    *out = v;
    return 0;
}

// The five arguments after "PLACE". 0 on success, -1 on any malformed or out-of-range value.
static inline int wsm_place_parse(const char *const argv[], int argc, wsm_place_req *out) {
    if (argc != 5 || !out) return -1;
    long wid, x, y, w, h;
    if (wsm_place_int(argv[0], 1, 999999999L, &wid) || wsm_place_int(argv[1], -WSM_PLACE_MAX_COORD, WSM_PLACE_MAX_COORD, &x) ||
        wsm_place_int(argv[2], -WSM_PLACE_MAX_COORD, WSM_PLACE_MAX_COORD, &y) ||
        wsm_place_int(argv[3], WSM_PLACE_MIN_SIZE, WSM_PLACE_MAX_COORD, &w) ||
        wsm_place_int(argv[4], WSM_PLACE_MIN_SIZE, WSM_PLACE_MAX_COORD, &h))
        return -1;
    out->wid = (unsigned long)wid; out->x = x; out->y = y; out->w = w; out->h = h;
    return 0;
}

static inline double wsm_place_absd(double v) { return v < 0 ? -v : v; }

// Index of the candidate whose frame matches `want` (every edge within WSM_PLACE_MATCH_TOL), the closest
// if several do; -1 if none does or the two closest are equally close (ambiguous: same-size windows stacked).
static inline int wsm_place_match(const wsm_place_rect *c, int n, wsm_place_rect want) {
    int best = -1;
    double best_d = 0, second_d = -1;
    for (int i = 0; i < n; i++) {
        const double dx = wsm_place_absd(c[i].x - want.x), dy = wsm_place_absd(c[i].y - want.y);
        const double dr = wsm_place_absd((c[i].x + c[i].w) - (want.x + want.w)), db = wsm_place_absd((c[i].y + c[i].h) - (want.y + want.h));
        if (dx > WSM_PLACE_MATCH_TOL || dy > WSM_PLACE_MATCH_TOL || dr > WSM_PLACE_MATCH_TOL || db > WSM_PLACE_MATCH_TOL) continue;
        const double d = dx + dy + dr + db;
        if (best < 0 || d < best_d) { second_d = best < 0 ? -1 : best_d; best = i; best_d = d; }
        else if (second_d < 0 || d < second_d) second_d = d;
    }
    if (best >= 0 && second_d >= 0 && second_d - best_d < 0.5) return -1;
    return best;
}

// Rounds to the nearest whole point (AX frames are doubles).
static inline long wsm_place_round(double v) { return (long)(v < 0 ? v - 0.5 : v + 0.5); }

#endif
