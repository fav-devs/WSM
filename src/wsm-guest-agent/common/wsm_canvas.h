// wsm_winshot's canvas-display commands, the pure part (no AppKit; unit-tested on Linux in tests/guest/test_canvas.c,
// and the host's parsers in tests/wsm_canvas_tests.cpp read what these write). docs/step-b-canvas-display.md.
//
//   WARP <x> <y>             move the cursor (CGWarpMouseCursorPosition, global CG points)  -> "WARPED <x> <y>" | "ERR warp <reason>"
//   DISPLAYS                 the active displays -> "DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;..."
//                            (also sent unasked when the arrangement changes)
//   WINSTATE <wid>           -> "WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1" | "ERR winstate <wid> <reason>"
//   FULLSCREEN <wid> <0|1>   set AXFullScreen -> "FULLSCREEN <wid> <0|1>" (the state afterwards) | "ERR fullscreen <wid> <reason>"
// Header-only, like wsm_place.h, so wsm_winshot (one .m file) needs nothing else on its command line.
#ifndef WSM_CANVAS_H
#define WSM_CANVAS_H
#include <stdio.h>
#include <string.h>

#include "wsm_place.h"

#define WSM_CANVAS_MAX_DISPLAYS 16

typedef struct {
    unsigned long id;              // CGDirectDisplayID
    long x, y, w, h;               // CGDisplayBounds (global points)
    double scale;                  // pixels per point of the current mode
    int main;
} wsm_canvas_display;

// "WARP x y": two integers in +-WSM_PLACE_MAX_COORD. 0 on success.
static inline int wsm_canvas_parse_warp(const char *const argv[], int argc, long *x, long *y) {
    if (argc != 2 || !x || !y) return -1;
    if (wsm_place_int(argv[0], -WSM_PLACE_MAX_COORD, WSM_PLACE_MAX_COORD, x) ||
        wsm_place_int(argv[1], -WSM_PLACE_MAX_COORD, WSM_PLACE_MAX_COORD, y))
        return -1;
    return 0;
}

// "WINSTATE wid": one window id. 0 on success.
static inline int wsm_canvas_parse_wid(const char *const argv[], int argc, unsigned long *wid) {
    long v;
    if (argc != 1 || !wid || wsm_place_int(argv[0], 1, 999999999L, &v)) return -1;
    *wid = (unsigned long)v;
    return 0;
}

// "FULLSCREEN wid 0|1". 0 on success.
static inline int wsm_canvas_parse_fullscreen(const char *const argv[], int argc, unsigned long *wid, int *on) {
    long w, o;
    if (argc != 2 || !wid || !on || wsm_place_int(argv[0], 1, 999999999L, &w) || wsm_place_int(argv[1], 0, 1, &o)) return -1;
    *wid = (unsigned long)w;
    *on = (int)o;
    return 0;
}

// The scale as the host parses it: an integer, or up to 2 decimals without trailing zeros ("1", "2", "1.5", "0.75").
static inline int wsm_canvas_format_scale(char *buf, size_t cap, double scale) {
    if (!(scale >= 0.25 && scale <= 8)) scale = 1;
    long hundredths = (long)(scale * 100 + 0.5);
    long whole = hundredths / 100, frac = hundredths % 100;
    int n;
    if (frac == 0) n = snprintf(buf, cap, "%ld", whole);
    else if (frac % 10 == 0) n = snprintf(buf, cap, "%ld.%ld", whole, frac / 10);
    else n = snprintf(buf, cap, "%ld.%02ld", whole, frac);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

// The DISPLAYS line. Returns its length, or -1 when it does not fit or n is out of range.
static inline int wsm_canvas_format_displays(char *buf, size_t cap, const wsm_canvas_display *d, int n) {
    if (!buf || cap == 0 || n < 0 || n > WSM_CANVAS_MAX_DISPLAYS || (n > 0 && !d)) return -1;
    int len = snprintf(buf, cap, "DISPLAYS %d", n);
    if (len < 0 || (size_t)len >= cap) return -1;
    for (int i = 0; i < n; i++) {
        char sc[16];
        if (wsm_canvas_format_scale(sc, sizeof sc, d[i].scale) < 0) return -1;
        int k = snprintf(buf + len, cap - (size_t)len, "%s%lu,%ld,%ld,%ld,%ld,%s,%d", i == 0 ? " " : ";", d[i].id & 0xFFFFFFFFul,
                         d[i].x, d[i].y, d[i].w, d[i].h, sc, d[i].main ? 1 : 0);
        if (k < 0 || (size_t)(len + k) >= cap) return -1;
        len += k;
    }
    return len;
}

// The WINSTATE reply. The role keeps letters and digits only ("none" when empty), at most 48 characters.
static inline int wsm_canvas_format_winstate(char *buf, size_t cap, unsigned long wid, int fullscreen, int minimized,
                                             const char *role, int modal) {
    char r[49];
    size_t n = 0;
    for (const char *p = role ? role : ""; *p && n < sizeof r - 1; p++) {
        const char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) r[n++] = c;
    }
    r[n] = 0;
    if (n == 0) strcpy(r, "none");
    int k = snprintf(buf, cap, "WINSTATE %lu fullscreen=%d minimized=%d role=%s modal=%d", wid, fullscreen ? 1 : 0, minimized ? 1 : 0, r,
                     modal ? 1 : 0);
    return k < 0 || (size_t)k >= cap ? -1 : k;
}

#endif
