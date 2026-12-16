// `wsm sim` / `wsmg sim` (docs/ios-simulator.md): driving the iOS Simulator for agents. The pure part (no
// AppKit, unit-tested on Linux in tests/guest/test_sim.c); wsm_sim.m (the `sim` mode of wsm-agent) is the plumbing.
//
// It runs over ssh. It talks to CoreSimulator through `xcrun simctl` (list, boot, screenshots: no TCC
// needed) and sends pointer and keyboard input through the `ui` spool (common/wsm_ui.h), because only
// the Aqua-session agent (wsm-agent apps watch) has the Accessibility and Screen Recording grants and the window server.
//
// Coordinates are device points as shown in the Simulator window: (0,0) is the top-left of the visible device
// screen, in its current orientation. The window is [title bar][device screen] (ShowChrome=false, no bezel);
// the screen fills the window's width, so the title bar is whatever height is left: nothing is hand-tuned.
#ifndef WSM_SIM_H
#define WSM_SIM_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_SIM_BUNDLE "com.apple.iphonesimulator"
#define WSM_SIM_MAX_TITLE 120.0   // the tallest title bar + toolbar the geometry accepts (points)

// Exit codes of the sim mode (the same numbers as `wsmg ui`, docs/agents.md).
enum { WSM_SIM_EXIT_FAIL = 1, WSM_SIM_EXIT_USAGE = 2, WSM_SIM_EXIT_NOTFOUND = 3, WSM_SIM_EXIT_NOAGENT = 5, WSM_SIM_EXIT_NOGRANT = 6 };

typedef struct {
    char udid[64];
    char name[128];
    char runtime[64];     // "iOS 18.2" (from the runtime identifier)
    char state[24];       // "Booted", "Shutdown", "Booting", ...
    char type_id[192];    // deviceTypeIdentifier
    int available;
    double pt_w, pt_h;    // the screen in points, portrait (0 = not known yet)
    double scale;         // pixels per point
} wsm_sim_device;

// `xcrun simctl list devices -j`: every device, in the file's order. Count, or -1 when unreadable.
// *out is malloc'ed (free it), NULL when the count is 0.
int wsm_sim_parse_devices(const char *json, size_t len, wsm_sim_device **out);
// "com.apple.CoreSimulator.SimRuntime.iOS-18-2" -> "iOS 18.2". 0, or -1 when it is not that shape.
int wsm_sim_runtime_name(const char *id, char *out, size_t n);
// `xcrun simctl list devicetypes -j`: the bundlePath of type_id. 0, or -1.
int wsm_sim_devicetype_path(const char *json, size_t len, const char *type_id, char *path, size_t n);
// profile.plist's mainScreenWidth/Height (pixels) and mainScreenScale -> points. 0, or -1 when implausible.
int wsm_sim_points(double px_w, double px_h, double scale, double *pt_w, double *pt_h);

// Which device a command means. sel: "" (the one booted device), a UDID, or a name (case-insensitive; a
// name shared by several devices picks the booted one). want_booted: the device must be booted.
// The index, or -1 with *code (WSM_SIM_EXIT_NOTFOUND or _USAGE) and err set; err lists the candidates.
int wsm_sim_pick(const wsm_sim_device *d, int n, const char *sel, int want_booted, int *code, char *err, size_t errlen);

typedef struct { double x, y, w, h; } wsm_sim_rect;
typedef struct {
    long id;
    char title[256];
    wsm_sim_rect r;   // screen points, top-left origin
} wsm_sim_window;

// The answer of `ui windows` ({"ok":true,"titles":bool,"windows":[...]}). Count, or -1. *titles: whether
// macOS showed the titles (it hides them without Screen Recording).
int wsm_sim_parse_windows(const char *json, size_t len, wsm_sim_window **out, int *titles);
// Whether a Simulator window title is this device's: "iPhone 16 Pro", "iPhone 16 Pro – iOS 18.2",
// "iPhone 16 Pro - 18.2", "iPhone 16 Pro (18.2)". need_runtime: the title must also name the runtime
// (two booted devices share the name).
int wsm_sim_title_matches(const char *title, const char *name, const char *runtime, int need_runtime);
// The window of devs[idx] among the Simulator's windows. Index into w, or -1 with err set.
int wsm_sim_match_window(const wsm_sim_window *w, int nw, const wsm_sim_device *devs, int ndev, int idx, int titles, char *err,
                         size_t errlen);

// The displays in the same answer ("displays":[{"x","y","width","height","main","visible":[x,y,w,h],"hz"}]).
typedef struct {
    wsm_sim_rect r;        // screen points, top-left origin of the main display
    wsm_sim_rect visible;  // without the menu bar and the Dock
    int main;
    double hz;             // refresh rate, 0 = not known
} wsm_sim_display;
// Count (at most max), 0 when the answer lists none, -1 when it is unreadable.
int wsm_sim_parse_displays(const char *json, size_t len, wsm_sim_display *out, int max);
// Whether window `win` is on the displays, and where to put it when not. 0: all of it is on some display (it may
// span two). 1: part or all of it is off every display: put its top-left at (*x, *y), centred across the top of the
// main display's visible area. 2: the same, but the window is larger than that area (it can't all be seen).
// -1: no displays to go by (nothing is moved).
int wsm_sim_place(wsm_sim_rect win, const wsm_sim_display *d, int n, double *x, double *y);

typedef struct {
    wsm_sim_rect screen;   // the device screen in the window (screen points)
    double scale;          // window points per device point
    double dev_w, dev_h;   // the device in points as shown (landscape: width > height)
    double title_h;        // the title bar above the screen
    int landscape;
} wsm_sim_geom;

// Where the device screen is in a Simulator window of bounds `win`, for a device of pt_w x pt_h points
// (portrait). The orientation is the one whose screen, at the window's width, leaves a title bar of 0 to
// WSM_SIM_MAX_TITLE points (the smaller one wins). title_bar >= 0 forces that title bar instead (the screen
// then fills the height left and is centred across). 0, or -1 with err (the bezel is shown, say).
int wsm_sim_geometry(wsm_sim_rect win, double pt_w, double pt_h, double title_bar, wsm_sim_geom *g, char *err, size_t errlen);
// Device point -> screen point. -1 with err when (x,y) is off the device screen.
int wsm_sim_to_screen(const wsm_sim_geom *g, double x, double y, double *sx, double *sy, char *err, size_t errlen);
// Screen point -> device point (no range check).
void wsm_sim_from_screen(const wsm_sim_geom *g, double sx, double sy, double *x, double *y);
// The geometry as JSON (malloc'ed): {"window":[x,y,w,h],"screen":[x,y,w,h],"points":[w,h],"scale":s,
// "title_bar":t,"orientation":"portrait|landscape"}.
char *wsm_sim_geom_json(const wsm_sim_rect *win, const wsm_sim_geom *g);

// A scroll gesture as a swipe in device points: "down" shows what is further down (the finger moves up),
// "up", "left", "right" likewise. distance: the fraction of the screen the finger travels (0.1..0.9), centred,
// so it never starts at an edge (an edge swipe is a system gesture). 0, or -1 for an unknown direction.
int wsm_sim_scroll_path(double dev_w, double dev_h, const char *dir, double distance, double from[2], double to[2]);

typedef enum {
    WSM_SIM_LIST, WSM_SIM_BOOT, WSM_SIM_TAP, WSM_SIM_SWIPE, WSM_SIM_SCROLL, WSM_SIM_TYPE, WSM_SIM_HOME,
    WSM_SIM_SHOT, WSM_SIM_GEOMETRY, WSM_SIM_FPS, WSM_SIM_NCMDS
} wsm_sim_cmd;

#define WSM_SIM_TAP_MS     100   // a tap's hold: 60 ms was sometimes too short for iOS to take it as a touch
#define WSM_SIM_SWIPE_MS   300
#define WSM_SIM_SCROLL_MS  250
#define WSM_SIM_FPS_MAX_S  25    // the agent's requests expire after 30 s

typedef struct {
    int cmd;
    char device[192];       // --device / -d, or boot's argument
    double v[4];            // tap X Y, swipe X1 Y1 X2 Y2
    int ms;                 // tap: hold (WSM_SIM_TAP_MS); swipe: length (300); scroll, fps --scroll: each swipe's length (250)
    int repeat, pause_ms;   // scroll: how many swipes (1..100) and the pause between them (200; fps --scroll: 100)
    char dir[8];            // scroll, fps --scroll: up|down|left|right ("" = fps without scrolling)
    int hz;                 // swipe, scroll, fps --scroll: events a second, 10..480 or WSM_MOTION_HZ_DISPLAY (-1); 0 = 120
    int ease;               // swipe (default in-out), scroll and fps --scroll (default fling): a wsm_ease
    int retry;              // tap --retry: once more when the window drew nothing
    int seconds;            // fps: 1..WSM_SIM_FPS_MAX_S (5); scroll --seconds: fling for this long (0 = --repeat)
    int bounce;             // scroll --bounce, fps --scroll (unless --one-way): every other fling the other way, so
                            // the content keeps moving instead of stopping at the end of the list
    int capture;            // fps --capture: a wsm_capture (0 = auto)
    int ready;              // scroll --seconds --ready: print WSM_SIM_READY_LINE on stdout as the first fling goes out
    int no_move;            // --no-move: leave an off-screen window where it is
    double distance;        // scroll: 0.1..0.9 (0.5)
    const char *text;       // type: points into argv
    int text_stdin;         // type --stdin
    int no_open;            // boot --no-open: boot only, no Simulator window
    int base64;             // screenshot --base64
    char out[1024];         // screenshot --out FILE
    double title_bar;       // --title-bar N (-1: measured)
    int json;               // list --json
} wsm_sim_args;

// scroll --ready: the line it prints (alone, flushed) when the flinging begins; Windows' `wsm sim fps --method mirror`
// starts sampling then (src/wsm-runtime/include/wsm/sim_cli.hpp, kScrollReadyLine: keep the two the same).
#define WSM_SIM_READY_LINE "wsm-sim: scrolling"
// scroll --seconds and fps --scroll send their flings in requests of up to this long each (the agent repeats the
// fling within one request; between requests there is one round trip).
#define WSM_SIM_FLING_CHUNK_MS 5000

const char *wsm_sim_cmd_name(int cmd);
// argv[0] is the command. 0 and a filled, or -1 with err set (a usage error).
int wsm_sim_parse_args(int argc, const char *const *argv, wsm_sim_args *a, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
