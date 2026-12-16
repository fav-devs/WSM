// wsm_winshot's traffic-light commands, the pure part (no AppKit; the host's parsers in tests/wsm_traffic_lights_tests.cpp
// read what the formatter writes). docs/window-mode-path.md (Q3, step 1). HELLO says "winbtn=1" when these exist.
//
//   WINBTN <wid> close|min|zoom|restore -> "WINBTN <wid> <what> OK" | "ERR winbtn <wid> <what> <reason>"
//                            AXPress on the window's AXCloseButton / AXMinimizeButton / AXZoomButton; "restore" sets
//                            AXMinimized false (the taskbar restore on Windows)
//   CHROME <wid>             -> "CHROME <wid> active=0|1 close=x,y,w,h min=x,y,w,h zoom=x,y,w,h" | "ERR chrome <wid> <reason>"
//                            rects in points, relative to the window's top-left corner; "-" for a button the window
//                            does not have (Electron, Catalyst). active = the app is frontmost and the window is its main one.
// Header-only, like wsm_place.h.
#ifndef WSM_CHROME_H
#define WSM_CHROME_H
#include <stdio.h>
#include <string.h>

#include "wsm_place.h"

typedef struct { int present; long x, y, w, h; } wsm_chrome_rect;

enum { WSM_BTN_CLOSE = 0, WSM_BTN_MIN = 1, WSM_BTN_ZOOM = 2, WSM_BTN_RESTORE = 3 };

static inline const char *wsm_chrome_btn_name(int b) {
    switch (b) {
        case WSM_BTN_CLOSE: return "close";
        case WSM_BTN_MIN: return "min";
        case WSM_BTN_ZOOM: return "zoom";
        case WSM_BTN_RESTORE: return "restore";
    }
    return "";
}

// "WINBTN wid close|min|zoom|restore". 0 on success.
static inline int wsm_chrome_parse_winbtn(const char *const argv[], int argc, unsigned long *wid, int *btn) {
    long v;
    if (argc != 2 || !wid || !btn || wsm_place_int(argv[0], 1, 999999999L, &v)) return -1;
    int b = -1;
    for (int i = 0; i <= WSM_BTN_RESTORE; i++) if (strcmp(argv[1], wsm_chrome_btn_name(i)) == 0) b = i;
    if (b < 0) return -1;
    *wid = (unsigned long)v;
    *btn = b;
    return 0;
}

static inline int wsm_chrome_put_rect(char *buf, size_t cap, const char *key, const wsm_chrome_rect *r) {
    if (!r->present) return snprintf(buf, cap, " %s=-", key);
    return snprintf(buf, cap, " %s=%ld,%ld,%ld,%ld", key, r->x, r->y, r->w, r->h);
}

// The CHROME reply. Length, or -1 when it does not fit.
static inline int wsm_chrome_format(char *buf, size_t cap, unsigned long wid, int active, const wsm_chrome_rect rects[3]) {
    int k = snprintf(buf, cap, "CHROME %lu active=%d", wid, active ? 1 : 0);
    if (k < 0 || (size_t)k >= cap) return -1;
    static const char *keys[3] = {"close", "min", "zoom"};
    for (int i = 0; i < 3; i++) {
        int n = wsm_chrome_put_rect(buf + k, cap - (size_t)k, keys[i], &rects[i]);
        if (n < 0 || (size_t)n >= cap - (size_t)k) return -1;
        k += n;
    }
    return k;
}

#endif
