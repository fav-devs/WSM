// wsm-agent sim: the iOS Simulator for agents (`wsmg sim`, `wsm sim` on Windows; docs/ios-simulator.md).
// A mode of wsm-agent (wsm_agent_main.m): the same signed executable, and so the same TCC identity, as every other
// WSM module; there is no separate wsm_sim program and nothing of its own to grant.
//
// UNTESTED ON A MAC: written without one. The decisions (simctl's JSON, which device, which window, device
// points -> screen points, gestures, arguments) are common/wsm_sim.c, unit-tested on Linux
// (tests/guest/test_sim.c); this file is plumbing.
//
//   wsm-agent sim list [--json]                         devices, their state, runtime and screen in points
//   wsm-agent sim boot NAME|UDID [--no-open]            boot (waits for it) and open its Simulator window
//   wsm-agent sim tap X Y [--ms HOLD] [--retry]         device points, top-left of the visible screen
//   wsm-agent sim swipe X1 Y1 X2 Y2 [--ms N] [--hz N|display] [--ease E]
//   wsm-agent sim scroll up|down|left|right [--repeat N | --seconds N [--ready]] [--bounce] [--ms N] [--distance F]
//                                                       [--pause MS] [--hz N|display] [--ease E]
//   wsm-agent sim type TEXT | type --stdin              the device's hardware keyboard (US key codes)
//   wsm-agent sim home                                  Device > Home (cmd+shift+h)
//   wsm-agent sim screenshot [--out FILE.png | --base64]  the device's own framebuffer (simctl io)
//   wsm-agent sim geometry [--json]                     where the screen is: window, title bar, scale
//   wsm-agent sim fps [--seconds N] [--scroll DIR [--one-way] [--hz N] [--ms N] [--pause MS] [--distance F] [--ease E]]
//                     [--capture auto|sck|display-stream|window-server|window-poll] [--json]
//                                                       frames a second of the device's Simulator window (ScreenCaptureKit,
//                                                       else CGDisplayStream, else polled window pictures), counted
//                                                       in the GUI-session agent, which says which process it is
// Every command takes --device NAME|UDID (needed when more than one simulator is booted); the pointer
// commands take --title-bar N (points) to override the measured title bar, and --no-move.
//
// Gestures are sampled by the agent on a 120 Hz clock (--hz), along an ease curve (swipe: in-out, scroll: fling,
// a flick that lifts while still moving so iOS carries on with its own momentum): common/wsm_motion.h. A window
// that is off every display is moved onto the main display first (--no-move leaves it), and said so on stderr.
//
// It runs fine over ssh: simctl talks to CoreSimulator, and the pointer and keys go through the `ui` spool to
// `wsm-agent apps watch`, the Aqua-session LaunchAgent (com.wsm.apps) that actually uses the Accessibility and
// Screen Recording grants of wsm-agent (common/wsm_ui.h): TCC judges a process by who is responsible for it, and an
// ssh session's process is sshd's. Answers are JSON on stdout; errors are one line on stderr. Exit codes: 0 ok,
// 1 failed, 2 usage, 3 not found (no such device, not booted, no window), 5 WSM's helper is not running,
// 6 a missing permission.
#import <Foundation/Foundation.h>
#include "common/wsm_b64.h"
#include "common/wsm_json.h"
#include "common/wsm_motion.h"
#include "common/wsm_outbox.h"
#include "common/wsm_sim.h"
#include "common/wsm_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char gSupport[1024];
static int gQuiet;   // while `boot` waits for the window: the misses are expected

static int fail(int code, NSString *msg) {
    if (!gQuiet) fprintf(stderr, "wsm sim: %s\n", msg.UTF8String);
    return code;
}

// ---------------------------------------------------------------- running tools

// argv[0] with its arguments; stdout into *out (when given), stderr into *errText. Output goes to unlinked
// temporary files, so a large `simctl list` can't fill a pipe while we wait. Exit status, or 124 after timeout_s.
static int runTool(NSArray<NSString *> *argv, double timeout_s, NSData **out, NSString **errText) {
    char op[1100], ep[1100];
    snprintf(op, sizeof op, "%s/wsm_sim.out.XXXXXX", NSTemporaryDirectory().UTF8String);
    snprintf(ep, sizeof ep, "%s/wsm_sim.err.XXXXXX", NSTemporaryDirectory().UTF8String);
    int ofd = mkstemp(op), efd = mkstemp(ep);
    if (ofd >= 0) unlink(op);
    if (efd >= 0) unlink(ep);
    if (ofd < 0 || efd < 0) {
        if (ofd >= 0) close(ofd);
        if (efd >= 0) close(efd);
        if (errText) *errText = @"cannot make a temporary file";
        return -1;
    }
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:argv[0]];
    t.arguments = [argv subarrayWithRange:NSMakeRange(1, argv.count - 1)];
    t.standardInput = [NSFileHandle fileHandleWithNullDevice];
    t.standardOutput = [[NSFileHandle alloc] initWithFileDescriptor:ofd closeOnDealloc:NO];
    t.standardError = [[NSFileHandle alloc] initWithFileDescriptor:efd closeOnDealloc:NO];
    NSError *e = nil;
    int rc;
    if (![t launchAndReturnError:&e]) {
        rc = -1;
        if (errText) *errText = [NSString stringWithFormat:@"cannot run %@", argv[0]];
    } else {
        const double end = [NSDate timeIntervalSinceReferenceDate] + timeout_s;
        while (t.isRunning && [NSDate timeIntervalSinceReferenceDate] < end) usleep(20000);
        if (t.isRunning) {
            [t terminate];
            [t waitUntilExit];
            rc = 124;
        } else {
            rc = t.terminationStatus;
        }
    }
    NSData *(^slurp)(int) = ^NSData *(int fd) {
        NSMutableData *d = [NSMutableData data];
        lseek(fd, 0, SEEK_SET);
        char buf[65536];
        ssize_t n;
        while ((n = read(fd, buf, sizeof buf)) > 0 && d.length < (64u << 20)) [d appendBytes:buf length:(NSUInteger)n];
        return d;
    };
    if (out) *out = slurp(ofd);
    if (errText && rc != -1) {
        NSString *s = [[NSString alloc] initWithData:slurp(efd) encoding:NSUTF8StringEncoding] ?: @"";
        *errText = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    }
    close(ofd);
    close(efd);
    return rc;
}

static int simctl(NSArray<NSString *> *args, double timeout_s, NSData **out, NSString **errText) {
    NSMutableArray *argv = [NSMutableArray arrayWithObjects:@"/usr/bin/xcrun", @"simctl", nil];
    [argv addObjectsFromArray:args];
    return runTool(argv, timeout_s, out, errText);
}

// ---------------------------------------------------------------- devices

static wsm_sim_device *gDevs;
static int gNDevs;

static int loadDevices(void) {
    NSData *o = nil;
    NSString *e = nil;
    int rc = simctl(@[ @"list", @"devices", @"-j" ], 60, &o, &e);
    free(gDevs);
    gDevs = NULL;
    gNDevs = rc == 0 ? wsm_sim_parse_devices(o.bytes, o.length, &gDevs) : -1;
    if (gNDevs < 0)
        return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"`xcrun simctl list devices` failed%@%@ (is Xcode installed and selected? "
                                                                   @"xcode-select -p)", e.length ? @": " : @"", e ?: @""]);
    return 0;
}

// The screen size of each device's type, from its profile.plist (one `simctl list devicetypes`).
static void loadPoints(void) {
    NSData *o = nil;
    if (simctl(@[ @"list", @"devicetypes", @"-j" ], 60, &o, NULL) != 0) return;
    NSMutableDictionary<NSString *, NSArray *> *cache = [NSMutableDictionary dictionary];
    for (int i = 0; i < gNDevs; i++) {
        wsm_sim_device *d = &gDevs[i];
        NSString *type = @(d->type_id);
        NSArray *v = cache[type];
        if (!v) {
            char path[2048];
            v = @[];
            if (d->type_id[0] && wsm_sim_devicetype_path(o.bytes, o.length, d->type_id, path, sizeof path) == 0) {
                NSString *plist = [@(path) stringByAppendingPathComponent:@"Contents/Resources/profile.plist"];
                NSDictionary *p = [NSDictionary dictionaryWithContentsOfFile:plist];
                double w = [p[@"mainScreenWidth"] doubleValue], h = [p[@"mainScreenHeight"] doubleValue], s = [p[@"mainScreenScale"] doubleValue];
                double pw, ph;
                if (wsm_sim_points(w, h, s, &pw, &ph) == 0) v = @[ @(pw), @(ph), @(s) ];
            }
            cache[type] = v;
        }
        if (v.count == 3) {
            d->pt_w = [v[0] doubleValue];
            d->pt_h = [v[1] doubleValue];
            d->scale = [v[2] doubleValue];
        }
    }
}

static int pickDevice(const char *sel, int wantBooted, int *idx) {
    char err[1200];
    int code = 0;
    *idx = wsm_sim_pick(gDevs, gNDevs, sel, wantBooted, &code, err, sizeof err);
    return *idx < 0 ? fail(code, @(err)) : 0;
}

// ---------------------------------------------------------------- the agent (wsm-agent apps watch)

static NSString *grantHelp(int code) {
    if (code != WSM_UI_EXIT_NOGRANT) return @"";
    return @". Grant it to ~/bin/wsm-agent (WSM's one program with permissions): `wsmg grants` on a WSM-provisioned Mac, or "
           @"System Settings > Privacy & Security > Accessibility (and Screen & System Audio Recording) > + > ~/bin/wsm-agent; "
           @"then `wsmg agents disable apps; wsmg agents enable apps`";
}

// An answer from the agent (resp is taken over): *answer is the parsed "ok":true document (wj_free it) and, when
// raw is given, *raw its text (free it). 0, or the exit code (printed).
static int uiAnswer(char *resp, size_t len, wj **answer, char **raw, size_t *rawLen) {
    *answer = NULL;
    if (raw) *raw = NULL;
    char jerr[80];
    wj *v = wj_parse(resp, len, jerr, sizeof jerr);
    if (raw && v) { *raw = resp; *rawLen = len; }
    else free(resp);
    const wj *ok = v ? wj_get(v, "ok") : NULL;
    if (!ok || ok->t != WJ_BOOL) {
        wj_free(v);
        if (raw) { free(*raw); *raw = NULL; }
        return fail(WSM_SIM_EXIT_FAIL, @"WSM's helper gave an unreadable answer");
    }
    if (!ok->b) {
        const wj *c = wj_get(v, "code");
        int code = c && c->t == WJ_NUM && c->n >= 1 && c->n <= 125 ? (int)c->n : WSM_SIM_EXIT_FAIL;
        NSString *m = @(wj_str(wj_get(v, "error")) ?: "failed");
        wj_free(v);
        if (raw) { free(*raw); *raw = NULL; }
        return fail(code, [m stringByAppendingString:grantHelp(code)]);
    }
    *answer = v;
    return 0;
}

// One ui request, waiting up to timeout_ms for the answer (uiAnswer).
static int uiCall(wsm_ui_req *r, int timeout_ms, wj **answer, char **raw, size_t *rawLen) {
    char *resp = NULL, err[300];
    size_t len = 0;
    *answer = NULL;
    if (raw) *raw = NULL;
    int rc = wsm_ui_call(gSupport, r, timeout_ms, &resp, &len, err, sizeof err);
    if (rc) return fail(rc, @(err));
    return uiAnswer(resp, len, answer, raw, rawLen);
}

static double numOr(const wj *v, const char *key, double dflt) {
    const wj *x = v ? wj_get(v, key) : NULL;
    return x && x->t == WJ_NUM ? x->n : dflt;
}

static int boolIs(const wj *v, const char *key, int want) {   // the key is there and is `want`
    const wj *x = v ? wj_get(v, key) : NULL;
    return x && x->t == WJ_BOOL && !!x->b == !!want;
}

static BOOL simulatorRunning(void) {
    return runTool(@[ @"/usr/bin/pgrep", @"-xq", @"Simulator" ], 10, NULL, NULL) == 0;
}

typedef struct {
    int idx;            // into gDevs
    wsm_sim_window win;
    wsm_sim_geom g;
    int moved;          // the window was off every display and was moved onto the main one
    wsm_sim_rect moved_from;
} Target;

// The window is (partly) off every display: move it onto the main display (findTarget). Says so on stderr even
// while boot waits quietly: a window the person can't see is worth knowing about.
static void bringOnScreen(const wsm_sim_args *a, Target *t, const wsm_sim_display *disp, int nd) {
    double nx = 0, ny = 0;
    const int place = nd > 0 ? wsm_sim_place(t->win.r, disp, nd, &nx, &ny) : -1;
    if (place <= 0) return;
    const wsm_sim_device *d = &gDevs[t->idx];
    const wsm_sim_rect was = t->win.r;
    if (a->no_move) {
        fprintf(stderr, "wsm sim: warning: %s's Simulator window is off-screen (at %.0f,%.0f, %.0fx%.0f) and --no-move left it there: "
                        "pointer input there reaches no window\n", d->name, was.x, was.y, was.w, was.h);
        return;
    }
    wsm_ui_req m;
    wsm_ui_req_init(&m);
    m.op = WSM_UI_MOVE;
    snprintf(m.app, sizeof m.app, "%s", WSM_SIM_BUNDLE);
    m.window = t->win.id;
    m.has_xy = 1;
    m.x = nx;
    m.y = ny;
    char *resp = NULL, err[300];
    size_t len = 0;
    wj *v = NULL;
    int rc = wsm_ui_call(gSupport, &m, 10000, &resp, &len, err, sizeof err);
    const char *why = rc ? err : NULL;
    if (!rc) {
        const int q = gQuiet;
        gQuiet = 0;   // the agent's reason, on a line of its own, then the line below
        rc = uiAnswer(resp, len, &v, NULL, NULL);
        gQuiet = q;
    }
    if (rc) {
        fprintf(stderr, "wsm sim: warning: %s's Simulator window is off-screen (at %.0f,%.0f, %.0fx%.0f) and could not be moved%s%s; "
                        "drag it onto a display (or pass --no-move)\n", d->name, was.x, was.y, was.w, was.h, why ? ": " : "", why ? why : "");
        return;
    }
    t->win.r.x = numOr(v, "x", nx);
    t->win.r.y = numOr(v, "y", ny);
    t->win.r.w = numOr(v, "width", was.w);
    t->win.r.h = numOr(v, "height", was.h);
    wj_free(v);
    t->moved = 1;
    t->moved_from = was;
    fprintf(stderr, "wsm sim: %s's Simulator window was off-screen (at %.0f,%.0f, %.0fx%.0f); moved it onto the main display, to %.0f,%.0f%s\n",
            d->name, was.x, was.y, was.w, was.h, t->win.r.x, t->win.r.y,
            place == 2 ? ". It is larger than the display, so part of it is still hidden: Simulator's Window > Fit Screen shrinks it" : "");
}

// The booted device the command means, its Simulator window and where its screen is.
static int findTarget(const wsm_sim_args *a, Target *t) {
    int rc = loadDevices();
    if (rc) return rc;
    if ((rc = pickDevice(a->device, 1, &t->idx))) return rc;
    loadPoints();
    const wsm_sim_device *d = &gDevs[t->idx];
    if (d->pt_w <= 0) return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"the screen size of %s (%s) is not known: its device type's "
                                                                                 @"profile.plist was not found", d->name, d->type_id]);
    if (!simulatorRunning())
        return fail(WSM_SIM_EXIT_NOTFOUND, [NSString stringWithFormat:@"Simulator is not open: `wsm sim boot %s` opens %s's window", d->udid, d->name]);
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_WINDOWS;
    snprintf(r.app, sizeof r.app, "%s", WSM_SIM_BUNDLE);
    wj *v = NULL;
    char *raw = NULL;
    size_t rawLen = 0;
    if ((rc = uiCall(&r, 10000, &v, &raw, &rawLen))) return rc;
    wj_free(v);
    wsm_sim_window *wins = NULL;
    int titles = 0, nw = wsm_sim_parse_windows(raw, rawLen, &wins, &titles);
    wsm_sim_display disp[16];
    const int nd = wsm_sim_parse_displays(raw, rawLen, disp, 16);   // 0 from an agent older than this
    free(raw);
    if (nw < 0) return fail(WSM_SIM_EXIT_FAIL, @"WSM's helper gave an unreadable window list");
    char err[1500];
    int k = wsm_sim_match_window(wins, nw, gDevs, gNDevs, t->idx, titles, err, sizeof err);
    if (k < 0) { free(wins); return fail(WSM_SIM_EXIT_NOTFOUND, @(err)); }
    t->win = wins[k];
    free(wins);
    t->moved = 0;
    bringOnScreen(a, t, disp, nd);
    if (wsm_sim_geometry(t->win.r, d->pt_w, d->pt_h, a->title_bar, &t->g, err, sizeof err)) return fail(WSM_SIM_EXIT_FAIL, @(err));
    return 0;
}

static void putDevice(wsm_buf *b, const wsm_sim_device *d) {
    wsm_buf_json_kv(b, 1, "device", d->name);
    wsm_buf_json_kv(b, 1, "udid", d->udid);
    wsm_buf_json_kv(b, 1, "runtime", d->runtime);
}

static void putMoved(wsm_buf *b, const Target *t) {
    if (!t->moved) return;
    char tx[200];
    snprintf(tx, sizeof tx, ",\"moved_from\":{\"x\":%.0f,\"y\":%.0f,\"width\":%.0f,\"height\":%.0f}", t->moved_from.x, t->moved_from.y,
             t->moved_from.w, t->moved_from.h);
    wsm_buf_puts(b, tx);
}

static int printOk(wsm_buf *b) {   // {"ok":true<b>}
    if (b->oom) return fail(WSM_SIM_EXIT_FAIL, @"out of memory");
    printf("{\"ok\":true%.*s}\n", (int)b->len, b->p ? b->p : "");
    wsm_buf_free(b);
    return 0;
}

typedef struct {
    int ms, hz, ease, retry;   // hz: 0 = 120, WSM_MOTION_HZ_DISPLAY; ease: -1 = linear
    int for_ms, bounce, pause_ms;   // the agent repeats the stroke for for_ms (0 = once), wsm_ui_req's
} Motion;

// A gesture in device points: one point = a tap held for ms; two = a swipe over ms, sampled at m->hz along
// m->ease. *hzUsed (when given) = the rate the agent used; *strokes (when given) = the strokes it made (m->for_ms:
// many; 1 from an agent older than for_ms, which makes one whatever it is asked).
static int gesture(const Target *t, const double (*pts)[2], int n, const Motion *m, wsm_buf *out, int *hzUsed, int *strokes) {
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_DRAG;
    snprintf(r.app, sizeof r.app, "%s", WSM_SIM_BUNDLE);
    r.window = t->win.id;
    r.ms = m->ms;
    r.hz = m->hz;
    r.ease = m->ease;
    r.retry = m->retry && n == 1;
    r.for_ms = m->for_ms;
    r.bounce = m->for_ms && m->bounce;
    r.pause_ms = m->for_ms ? m->pause_ms : 0;
    const int ms = m->ms;
    char err[300];
    for (int i = 0; i < n; i++) {
        if (wsm_sim_to_screen(&t->g, pts[i][0], pts[i][1], &r.path[i][0], &r.path[i][1], err, sizeof err)) return fail(WSM_SIM_EXIT_USAGE, @(err));
    }
    r.npath = n;
    wj *v = NULL;
    // --retry: up to 10 s to start watching the window and two taps; wsm_ui_call stops at the agent's 30 s anyway.
    int rc = uiCall(&r, ms * (r.retry ? 2 : 1) + r.for_ms + (r.retry ? 27000 : 15000), &v, NULL, NULL);
    if (rc) return rc;
    if (strokes) *strokes = (int)numOr(v, "strokes", 1);
    const char *cov = wj_str(wj_get(v, "covered_by"));
    if (cov && *cov) {
        fprintf(stderr, "wsm sim: warning: %s is in front of the Simulator window there; the gesture may have gone to it\n", cov);
        if (out) wsm_buf_json_kv(out, 1, "covered_by", cov);
    }
    if (boolIs(v, "frontmost", 0)) {
        fprintf(stderr, "wsm sim: warning: the Simulator window did not become the key window; the gesture may only have focused it\n");
        if (out) wsm_buf_puts(out, ",\"frontmost\":false");
    }
    const char *noRetry = wj_str(wj_get(v, "retry_unavailable"));
    if (r.retry && noRetry) {
        fprintf(stderr, "wsm sim: warning: --retry needs the Simulator window's frames (%s); tapped once\n", noRetry);
        if (out) wsm_buf_json_kv(out, 1, "retry_unavailable", noRetry);
    } else if (r.retry && out) {
        wsm_buf_puts(out, boolIs(v, "reacted", 1) ? ",\"reacted\":true" : ",\"reacted\":false");
        wsm_buf_puts(out, boolIs(v, "retried", 1) ? ",\"retried\":true" : ",\"retried\":false");
    }
    if (r.retry && boolIs(v, "reacted", 0))
        fprintf(stderr, "wsm sim: warning: the Simulator window drew nothing after the tap, tapped twice (is something there to tap?)\n");
    const int hz = (int)numOr(v, "hz", 0), events = (int)numOr(v, "events", -1);
    const double late = numOr(v, "late_ms", -1);
    if (hzUsed) *hzUsed = hz;
    wj_free(v);
    if (out) {
        char tx[300];
        snprintf(tx, sizeof tx, ",\"from\":[%.6g,%.6g],\"screen_from\":[%.6g,%.6g]", pts[0][0], pts[0][1], r.path[0][0], r.path[0][1]);
        wsm_buf_puts(out, tx);
        if (n > 1) {
            snprintf(tx, sizeof tx, ",\"to\":[%.6g,%.6g],\"screen_to\":[%.6g,%.6g]", pts[n - 1][0], pts[n - 1][1], r.path[n - 1][0], r.path[n - 1][1]);
            wsm_buf_puts(out, tx);
        }
        snprintf(tx, sizeof tx, ",\"ms\":%d", ms);
        wsm_buf_puts(out, tx);
        if (hz > 0) {   // an agent older than the clocked gestures answers without these
            snprintf(tx, sizeof tx, ",\"hz\":%d,\"events\":%d,\"late_ms\":%.2f", hz, events, late);
            wsm_buf_puts(out, tx);
            if (n > 1) wsm_buf_json_kv(out, 1, "ease", wsm_ease_name(m->ease >= 0 ? m->ease : WSM_EASE_LINEAR));
        }
    }
    return 0;
}

// Flings for about forMs in one request: the agent repeats the stroke (bounce: every other one back, pauseMs apart),
// so nothing waits on a round trip between flings and iOS's momentum carries over the pauses. *parity says which way
// the next fling goes (1: back) and follows the strokes made; *flings counts them. A pause over what one request
// takes, or forMs shorter than a stroke: a single fling.
static int flingFor(const Target *t, const double (*p)[2], const double (*back)[2], const Motion *m, int bounce, int pauseMs,
                    int forMs, int *parity, int *flings, wsm_buf *out, int *hzUsed) {
    Motion mm = *m;
    if (pauseMs <= WSM_UI_MAX_PAUSE_MS && m->ms >= 1 && forMs > m->ms) {
        mm.for_ms = forMs < WSM_UI_MAX_DRAG_MS ? forMs : WSM_UI_MAX_DRAG_MS;
        mm.bounce = bounce;
        mm.pause_ms = pauseMs;
    }
    int k = 1;
    const int rc = gesture(t, *parity ? back : p, 2, &mm, out, hzUsed, &k);
    if (rc) return rc;
    if (k < 1) k = 1;
    *flings += k;
    if (bounce && k % 2) *parity = !*parity;
    return 0;
}

// ---------------------------------------------------------------- commands

static int cmdList(const wsm_sim_args *a) {
    int rc = loadDevices();
    if (rc) return rc;
    loadPoints();
    if (a->json) {
        wsm_buf b;
        wsm_buf_init(&b);
        wsm_buf_puts(&b, "{\"devices\":[");
        int k = 0;
        for (int i = 0; i < gNDevs; i++) {
            const wsm_sim_device *d = &gDevs[i];
            if (!d->available) continue;
            wsm_buf_puts(&b, k++ ? ",{" : "{");
            wsm_buf_json_kv(&b, 0, "name", d->name);
            wsm_buf_json_kv(&b, 1, "udid", d->udid);
            wsm_buf_json_kv(&b, 1, "runtime", d->runtime);
            wsm_buf_json_kv(&b, 1, "state", d->state);
            char tx[160];
            if (d->pt_w > 0) snprintf(tx, sizeof tx, ",\"points\":[%.6g,%.6g],\"scale\":%.6g}", d->pt_w, d->pt_h, d->scale);
            else snprintf(tx, sizeof tx, ",\"points\":null,\"scale\":null}");
            wsm_buf_puts(&b, tx);
        }
        wsm_buf_puts(&b, "]}\n");
        if (b.oom) return fail(WSM_SIM_EXIT_FAIL, @"out of memory");
        fwrite(b.p, 1, b.len, stdout);
        wsm_buf_free(&b);
        return 0;
    }
    // Booted devices first, then the rest.
    printf("%-9s %-32s %-12s %-11s %s\n", "STATE", "NAME", "RUNTIME", "POINTS", "UDID");
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < gNDevs; i++) {
            const wsm_sim_device *d = &gDevs[i];
            if (!d->available || (pass == 0) != !strcmp(d->state, "Booted")) continue;
            char pts[32] = "?";
            if (d->pt_w > 0) snprintf(pts, sizeof pts, "%.0fx%.0f", d->pt_w, d->pt_h);
            printf("%-9s %-32s %-12s %-11s %s\n", d->state, d->name, d->runtime, pts, d->udid);
        }
    return 0;
}

static int cmdBoot(const wsm_sim_args *a) {
    int rc = loadDevices(), idx;
    if (rc) return rc;
    if ((rc = pickDevice(a->device, 0, &idx))) return rc;
    const wsm_sim_device *d = &gDevs[idx];
    NSString *udid = @(d->udid), *e = nil;
    if (strcmp(d->state, "Booted") != 0) {
        rc = simctl(@[ @"boot", udid ], 300, NULL, &e);
        // 149: "Unable to boot device in current state: Booted" (someone else was quicker)
        if (rc != 0 && [e rangeOfString:@"current state: Booted"].location == NSNotFound)
            return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"simctl boot %s failed: %@", d->name, e.length ? e : @"(no message)"]);
    }
    rc = simctl(@[ @"bootstatus", udid, @"-b" ], 600, NULL, &e);
    if (rc == 124) return fail(WSM_SIM_EXIT_FAIL, @"the device did not finish booting within 10 minutes");
    if (rc != 0) return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"simctl bootstatus failed: %@", e.length ? e : @"(no message)"]);
    // wsm sim aims at a window without the device bezel (wsmg sim-tune sets the same).
    NSData *o = nil;
    runTool(@[ @"/usr/bin/defaults", @"read", @"com.apple.iphonesimulator", @"ShowChrome" ], 10, &o, NULL);
    NSString *chrome = [[[NSString alloc] initWithData:o ?: [NSData data] encoding:NSUTF8StringEncoding]
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    BOOL wasRunning = simulatorRunning();
    if (![chrome isEqualToString:@"0"]) {
        runTool(@[ @"/usr/bin/defaults", @"write", @"com.apple.iphonesimulator", @"ShowChrome", @"-bool", @"false" ], 10, NULL, NULL);
        if (wasRunning)
            fprintf(stderr, "wsm sim: Simulator shows device bezels; it was told not to. Quit and reopen Simulator before tapping "
                            "(or pass --title-bar N)\n");
    }
    BOOL window = NO;
    if (!a->no_open) {
        rc = runTool(@[ @"/usr/bin/open", @"-a", @"Simulator", @"--args", @"-CurrentDeviceUDID", udid ], 60, NULL, &e);
        if (rc != 0) return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"could not open Simulator: %@ (is someone logged in to the Mac?)", e ?: @""]);
        // Wait (up to 30 s) for the device's window, when WSM's helper can see windows.
        wsm_sim_args q = *a;
        snprintf(q.device, sizeof q.device, "%s", d->udid);
        for (int i = 0; i < 30 && !window; i++) {
            Target t;
            gQuiet = 1;
            int r2 = findTarget(&q, &t);
            gQuiet = 0;
            if (r2 == 0) window = YES;
            else if (r2 == WSM_UI_EXIT_NOAGENT || r2 == WSM_UI_EXIT_NOGRANT) break;   // can't see windows: don't wait
            else sleep(1);
        }
        // findTarget reloaded the list: d may point at freed memory now.
        rc = loadDevices();
        if (rc) return rc;
        if ((rc = pickDevice(q.device, 0, &idx))) return rc;
        d = &gDevs[idx];
        if (!window) fprintf(stderr, "wsm sim: booted, but %s's Simulator window was not seen (wsm sim geometry tells why)\n", d->name);
    }
    wsm_buf b;
    wsm_buf_init(&b);
    putDevice(&b, d);
    wsm_buf_puts(&b, ",\"state\":\"Booted\"");
    wsm_buf_puts(&b, a->no_open ? "" : window ? ",\"window\":true" : ",\"window\":false");
    return printOk(&b);
}

static int cmdPointer(const wsm_sim_args *a) {
    Target t;
    int rc = findTarget(a, &t);
    if (rc) return rc;
    wsm_buf b;
    wsm_buf_init(&b);
    putDevice(&b, &gDevs[t.idx]);
    putMoved(&b, &t);
    const Motion m = {a->ms, a->hz, a->ease, a->retry, 0, 0, 0};
    if (a->cmd == WSM_SIM_TAP) {
        const double p[1][2] = {{a->v[0], a->v[1]}};
        rc = gesture(&t, p, 1, &m, &b, NULL, NULL);
    } else if (a->cmd == WSM_SIM_SWIPE) {
        const double p[2][2] = {{a->v[0], a->v[1]}, {a->v[2], a->v[3]}};
        rc = gesture(&t, p, 2, &m, &b, NULL, NULL);
    } else {
        double p[2][2];
        wsm_sim_scroll_path(t.g.dev_w, t.g.dev_h, a->dir, a->distance, p[0], p[1]);
        const double back[2][2] = {{p[1][0], p[1][1]}, {p[0][0], p[0][1]}};   // --bounce: every other fling
        // --seconds: fling until then, in requests of up to WSM_SIM_FLING_CHUNK_MS that the agent fills with flings
        // (the last one may end a little after); else --repeat times, one request each.
        const int64_t until = a->seconds > 0 ? wsm_now_ms() + a->seconds * 1000LL : 0;
        int flings = 0, parity = 0;
        if (until && a->ready) {
            printf("%s\n", WSM_SIM_READY_LINE);
            fflush(stdout);
        }
        for (int i = 0; !rc && (until ? wsm_now_ms() < until : i < a->repeat); i++) {
            if (i && a->pause_ms) usleep((useconds_t)a->pause_ms * 1000u);
            if (until && i && wsm_now_ms() >= until) break;
            if (until) {
                const int64_t left = until - wsm_now_ms();
                rc = flingFor(&t, (const double (*)[2])p, back, &m, a->bounce, a->pause_ms, (int)(left < WSM_SIM_FLING_CHUNK_MS ? left : WSM_SIM_FLING_CHUNK_MS),
                              &parity, &flings, i == 0 ? &b : NULL, NULL);
                continue;
            }
            rc = gesture(&t, a->bounce && i % 2 ? back : (const double (*)[2])p, 2, &m, i == a->repeat - 1 ? &b : NULL, NULL, NULL);
            flings++;
        }
        char tx[120];
        if (until) snprintf(tx, sizeof tx, ",\"seconds\":%d,\"flings\":%d", a->seconds, flings);
        else snprintf(tx, sizeof tx, ",\"repeat\":%d", a->repeat);
        wsm_buf_puts(&b, tx);
        if (a->bounce) wsm_buf_puts(&b, ",\"bounce\":true");
    }
    if (rc) { wsm_buf_free(&b); return rc; }
    return printOk(&b);
}

static int cmdKeys(const wsm_sim_args *a) {
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    if (a->cmd == WSM_SIM_TYPE) {
        r.op = WSM_UI_TYPE;
        r.keycodes = 1;
        if (a->text_stdin) {
            size_t cap = WSM_UI_MAX_TEXT + 2, n = 0, k;
            char *s = malloc(cap);
            if (!s) return WSM_SIM_EXIT_FAIL;
            while (n < cap - 1 && (k = fread(s + n, 1, cap - 1 - n, stdin)) > 0) n += k;
            s[n] = 0;
            if (n == 0 || n > WSM_UI_MAX_TEXT || strlen(s) != n) {
                free(s);
                return fail(WSM_SIM_EXIT_USAGE, [NSString stringWithFormat:@"the text on stdin is empty, over %u bytes, or holds a NUL", WSM_UI_MAX_TEXT]);
            }
            r.text = s;
        } else {
            if (strlen(a->text) > WSM_UI_MAX_TEXT) return fail(WSM_SIM_EXIT_USAGE, @"the text is too long");
            r.text = strdup(a->text);
        }
    } else {
        r.op = WSM_UI_KEY;
        snprintf(r.keys, sizeof r.keys, "%s", "cmd+shift+h");   // Simulator: Device > Home
    }
    Target t;
    int rc = findTarget(a, &t);
    if (rc) { wsm_ui_req_free(&r); return rc; }
    snprintf(r.app, sizeof r.app, "%s", WSM_SIM_BUNDLE);
    r.window = t.win.id;
    wj *v = NULL;
    rc = uiCall(&r, 25000, &v, NULL, NULL);
    size_t typed = r.text ? strlen(r.text) : 0;
    wsm_ui_req_free(&r);
    wj_free(v);
    if (rc) return rc;
    wsm_buf b;
    wsm_buf_init(&b);
    putDevice(&b, &gDevs[t.idx]);
    if (a->cmd == WSM_SIM_TYPE) {
        char tx[60];
        snprintf(tx, sizeof tx, ",\"typed_bytes\":%zu", typed);   // never the text: it may be a password
        wsm_buf_puts(&b, tx);
    }
    return printOk(&b);
}

static int cmdScreenshot(const wsm_sim_args *a) {
    int rc = loadDevices(), idx;
    if (rc) return rc;
    if ((rc = pickDevice(a->device, 1, &idx))) return rc;
    loadPoints();
    const wsm_sim_device *d = &gDevs[idx];
    NSString *path;
    if (a->out[0]) {
        path = @(a->out);
    } else {
        NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/WSM/sim"];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        path = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s-%lld.png", d->udid, (long long)wsm_now_ms()]];
    }
    NSString *e = nil;
    rc = simctl(@[ @"io", @(d->udid), @"screenshot", @"--type=png", path ], 60, NULL, &e);
    if (rc != 0) return fail(WSM_SIM_EXIT_FAIL, [NSString stringWithFormat:@"simctl io screenshot failed: %@", e.length ? e : @"(no message)"]);
    NSData *png = [NSData dataWithContentsOfFile:path];
    const unsigned char *p = png.bytes;
    long pw = 0, ph = 0;
    if (png.length > 24 && !memcmp(p + 12, "IHDR", 4)) {   // the PNG header's size, big-endian
        pw = (long)p[16] << 24 | (long)p[17] << 16 | (long)p[18] << 8 | p[19];
        ph = (long)p[20] << 24 | (long)p[21] << 16 | (long)p[22] << 8 | p[23];
    }
    wsm_buf b;
    wsm_buf_init(&b);
    putDevice(&b, d);
    char tx[200];
    snprintf(tx, sizeof tx, ",\"pixel_width\":%ld,\"pixel_height\":%ld,\"scale\":%.6g", pw, ph, d->scale > 0 ? d->scale : 0);
    wsm_buf_puts(&b, tx);
    if (d->scale > 0 && pw > 0) {   // device points: pixels / scale (in the picture's orientation)
        snprintf(tx, sizeof tx, ",\"points\":[%.6g,%.6g]", pw / d->scale, ph / d->scale);
        wsm_buf_puts(&b, tx);
    }
    if (a->base64) {
        char *b64 = png ? wsm_b64_encode_alloc(png.bytes, png.length) : NULL;
        [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
        if (!b64) { wsm_buf_free(&b); return fail(WSM_SIM_EXIT_FAIL, @"could not read the picture"); }
        wsm_buf_json_kv(&b, 1, "png_b64", b64);
        free(b64);
    } else {
        wsm_buf_json_kv(&b, 1, "file", path.UTF8String);
    }
    return printOk(&b);
}

static int cmdGeometry(const wsm_sim_args *a) {
    Target t;
    int rc = findTarget(a, &t);
    if (rc) return rc;
    char *g = wsm_sim_geom_json(&t.win.r, &t.g);
    if (!g) return fail(WSM_SIM_EXIT_FAIL, @"out of memory");
    const wsm_sim_device *d = &gDevs[t.idx];
    if (a->json) {
        wsm_buf b;
        wsm_buf_init(&b);
        putDevice(&b, d);
        putMoved(&b, &t);
        char tx[80];
        snprintf(tx, sizeof tx, ",\"window_id\":%ld,\"geometry\":", t.win.id);
        wsm_buf_puts(&b, tx);
        wsm_buf_puts(&b, g);
        free(g);
        return printOk(&b);
    }
    printf("%s (%s, %s)\n", d->name, d->runtime, d->udid);
    printf("window %ld \"%s\": %.0f,%.0f %.0fx%.0f\n", t.win.id, t.win.title, t.win.r.x, t.win.r.y, t.win.r.w, t.win.r.h);
    printf("title bar %.1f pt; screen at %.1f,%.1f, %.1fx%.1f; %s %gx%g points; %.4g window points per device point\n", t.g.title_h,
           t.g.screen.x, t.g.screen.y, t.g.screen.w, t.g.screen.h, t.g.landscape ? "landscape" : "portrait", t.g.dev_w, t.g.dev_h, t.g.scale);
    free(g);
    return 0;
}

// Frames a second of the device's Simulator window, counted by the agent with ScreenCaptureKit (a frame counts
// when the window's content changed), optionally while this process flings the screen in a->dir. This is the
// Simulator window on the Mac, not WSM's mirror of the Mac on Windows (`wsm sim fps --method mirror` there).
static int cmdFps(const wsm_sim_args *a) {
    Target t;
    int rc = findTarget(a, &t);
    if (rc) return rc;
    const wsm_sim_device *d = &gDevs[t.idx];
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_FPS;
    snprintf(r.app, sizeof r.app, "%s", WSM_SIM_BUNDLE);
    r.window = t.win.id;
    r.ms = a->seconds * 1000;
    r.capture = a->capture;
    char err[300];
    if ((rc = wsm_ui_start(gSupport, &r, err, sizeof err))) return fail(rc, @(err));
    // The agent starts a capture (ScreenCaptureKit can take a while), marks the request as counting, counts on a queue
    // of its own and answers when done. From the mark until the answer, fling: back and forth (--one-way: always
    // a->dir), so the content moves for the whole count instead of stopping at the end of the list.
    double p[2][2];
    if (a->dir[0]) wsm_sim_scroll_path(t.g.dev_w, t.g.dev_h, a->dir, a->distance, p[0], p[1]);
    const double back[2][2] = {{p[1][0], p[1][1]}, {p[0][0], p[0][1]}};
    const Motion m = {a->ms, a->hz, a->ease, 0, 0, 0, 0};
    // Two limits: for the capture to start (ScreenCaptureKit 30 s and its first frame, then each fallback's few
    // seconds), and, once it counts, for the count and the answer.
    const int64_t t0 = wsm_now_ms(), start_by = t0 + WSM_UI_FPS_START_MS + 20000;
    int64_t done_by = 0, count_end = 0;
    int flings = 0, hz = 0, got, parity = 0;
    BOOL counting = NO, told = NO;
    char *resp = NULL;
    size_t len = 0;
    while ((got = wsm_ui_poll(gSupport, r.id, &resp, &len)) == 0) {
        const int64_t now = wsm_now_ms();
        if (!counting && now > start_by) {
            wsm_ui_cancel(gSupport, r.id);
            return fail(WSM_UI_EXIT_NOAGENT, [NSString stringWithFormat:@"the window capture did not start within %lld s, and WSM's helper "
                                                                       @"gave no reason (is `wsm-agent apps watch` running? `wsmg agents "
                                                                       @"enable apps`)", (long long)(start_by - t0) / 1000]);
        }
        if (counting && now > done_by) {
            wsm_ui_cancel(gSupport, r.id);
            return fail(WSM_UI_EXIT_NOAGENT, @"WSM's helper started counting but did not answer");
        }
        if (!counting && (counting = wsm_ui_started(gSupport, r.id))) {
            done_by = now + r.ms + 15000;
            count_end = now + 250 + r.ms;   // the agent waits 250 ms after the mark, then counts r.ms
        }
        if (!counting) {
            if (!told && wsm_now_ms() - t0 > 3000) {
                fprintf(stderr, "wsm sim: waiting for the window capture to start (ScreenCaptureKit gets up to %d s, then a fallback)\n",
                        WSM_UI_FPS_START_MS / 1000);
                told = YES;
            }
            usleep(20000);
            continue;
        }
        const int64_t left = count_end - wsm_now_ms();
        if (!a->dir[0] || left < 50) { usleep(50000); continue; }
        // Up to 5 s of flings per request, ending just after the count does: the content moves the whole time.
        const int64_t chunk = left + 200 < WSM_SIM_FLING_CHUNK_MS ? left + 200 : WSM_SIM_FLING_CHUNK_MS;
        if ((rc = flingFor(&t, (const double (*)[2])p, back, &m, a->bounce, a->pause_ms, (int)chunk, &parity, &flings, NULL, &hz))) {
            wsm_ui_cancel(gSupport, r.id);
            return rc;
        }
        if (a->pause_ms && count_end - wsm_now_ms() > 50) usleep((useconds_t)a->pause_ms * 1000u);
    }
    if (got < 0) return fail(WSM_SIM_EXIT_FAIL, @"WSM's helper gave an unreadable answer");
    wj *v = NULL;
    if ((rc = uiAnswer(resp, len, &v, NULL, NULL))) return rc;
    if (a->dir[0] && !counting)
        fprintf(stderr, "wsm sim: warning: WSM's helper did not say when it began counting, so nothing was scrolled (a helper from "
                        "before this version? `wsmg agents disable apps; wsmg agents enable apps`)\n");
    const double fps = numOr(v, "fps", 0), secs = numOr(v, "seconds", 0), p50 = numOr(v, "p50_ms", 0), p95 = numOr(v, "p95_ms", 0),
                 mx = numOr(v, "max_ms", 0), dhz = numOr(v, "display_hz", 0);
    const int frames = (int)numOr(v, "frames", 0);
    const char *method = wj_str(wj_get(v, "method")) ?: "screencapturekit", *warn = wj_str(wj_get(v, "warning")),
               *fellBack = wj_str(wj_get(v, "fallback_from"));
    const double startMs = numOr(v, "start_ms", -1), polls = numOr(v, "polls", -1), pollHz = numOr(v, "poll_hz", 0);
    const double movingS = numOr(v, "moving_s", -1), movingFps = numOr(v, "moving_fps", 0);
    const char *where = wj_str(wj_get(v, "capture_process_text"));
    const char *state = fps >= 8 ? "moving" : "idle";   // the same line as Windows' mirror measurement (kMovingFps)
    if (warn && *warn) fprintf(stderr, "wsm sim: warning: %s\n", warn);
    // Scrolled the whole time, yet the window stood still for a good part of it: say so, the average is low for that.
    if (a->dir[0] && counting && movingS >= 0 && secs > 0 && movingS < 0.8 * secs)
        fprintf(stderr, "wsm sim: warning: the window drew frames for only %.1f of %.1f s while it was scrolled (did the list stop at "
                        "its end, or the flings miss it? wsm sim screenshot shows where it is)\n", movingS, secs);
    if (a->json) {
        wsm_buf b;
        wsm_buf_init(&b);
        putDevice(&b, d);
        putMoved(&b, &t);
        wsm_buf_json_kv(&b, 1, "method", method);
        wsm_buf_json_kv(&b, 1, "measured", "simulator-window");
        if (fellBack && *fellBack) wsm_buf_json_kv(&b, 1, "fallback_from", fellBack);
        char tx[400];
        if (startMs >= 0) { snprintf(tx, sizeof tx, ",\"start_ms\":%.0f", startMs); wsm_buf_puts(&b, tx); }
        if (polls >= 0) { snprintf(tx, sizeof tx, ",\"polls\":%.0f,\"poll_hz\":%.1f", polls, pollHz); wsm_buf_puts(&b, tx); }
        snprintf(tx, sizeof tx, ",\"window_id\":%ld,\"seconds\":%.3f,\"frames\":%d,\"fps\":%.2f,\"p50_ms\":%.2f,\"p95_ms\":%.2f,"
                 "\"max_ms\":%.1f,\"display_hz\":%.0f", t.win.id, secs, frames, fps, p50, p95, mx, dhz);
        wsm_buf_puts(&b, tx);
        if (movingS >= 0) { snprintf(tx, sizeof tx, ",\"moving_s\":%.2f,\"moving_fps\":%.2f", movingS, movingFps); wsm_buf_puts(&b, tx); }
        if (where) wsm_buf_json_kv(&b, 1, "capture_process", where);
        wsm_buf_json_kv(&b, 1, "state", state);
        if (a->dir[0]) {
            wsm_buf_puts(&b, ",\"scroll\":{");
            wsm_buf_json_kv(&b, 0, "direction", a->dir);
            snprintf(tx, sizeof tx, ",\"flings\":%d,\"bounce\":%s,\"hz\":%d,\"ms\":%d,\"pause_ms\":%d,\"distance\":%.3g", flings,
                     a->bounce ? "true" : "false", hz, a->ms, a->pause_ms, a->distance);
            wsm_buf_puts(&b, tx);
            wsm_buf_json_kv(&b, 1, "ease", wsm_ease_name(a->ease));
            wsm_buf_puts(&b, "}");
        } else {
            wsm_buf_puts(&b, ",\"scroll\":null");
        }
        if (warn && *warn) wsm_buf_json_kv(&b, 1, "warning", warn);
        wj_free(v);
        return printOk(&b);
    }
    char how[200];
    if (!strcmp(method, "screencapturekit"))
        snprintf(how, sizeof how, "ScreenCaptureKit (a stream of the window: a frame each time its content changed)");
    else if (!strcmp(method, "display-stream"))
        snprintf(how, sizeof how, "CGDisplayStream of the window's display (a frame each time an update touched the window)");
    else if (!strcmp(method, "window-server"))
        snprintf(how, sizeof how, "the window server's picture of the window (CGSHWCaptureWindowList, not through replayd) %.0f times "
                                  "a second (a frame each time it changed; a lower bound)", pollHz);
    else if (!strcmp(method, "window-poll"))
        snprintf(how, sizeof how, "CGWindowListCreateImage of the window %.0f times a second (a frame each time the picture changed; "
                                  "a lower bound)", pollHz);
    else
        snprintf(how, sizeof how, "%s", method);
    printf("method: %s, on %s's Simulator window (window %ld) on the Mac, not WSM's mirror on Windows", how, d->name, t.win.id);
    if (startMs >= 0) printf("; started in %.1f s", startMs / 1000);
    printf("\n");
    if (fellBack && *fellBack) printf("fell back from: %s\n", fellBack);
    printf("fps: %.1f over %.2f s (%d frames); frame interval p50 %.1f ms, p95 %.1f ms, max %.1f ms", fps, secs, frames, p50, p95, mx);
    if (dhz > 0) printf("; display %.0f Hz", dhz);
    printf("\n");
    if (movingS >= 0)
        printf("moving: %.1f of %.1f s (%.0f%%), %.1f fps while moving (quarter seconds with 8+ frames a second)\n", movingS, secs,
               secs > 0 ? 100 * movingS / secs : 0.0, movingFps);
    if (a->dir[0])
        printf("input: %d %s scrolls %s%s at %d Hz (%d ms each, %d ms apart, up to %d s of them per request) for the whole count\n",
               flings, wsm_ease_name(a->ease), a->dir, a->bounce ? " and back" : "", hz, a->ms, a->pause_ms, WSM_SIM_FLING_CHUNK_MS / 1000);
    else
        printf("input: none (an idle screen draws few frames; --scroll down measures scrolling)\n");
    printf("state: %s\n", state);
    if (where) printf("captured by: %s\n", where);
    wj_free(v);
    return 0;
}

int sim_main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (wsm_support_dir(gSupport, sizeof gSupport) != 0) return fail(WSM_SIM_EXIT_FAIL, @"HOME is not set");
        wsm_sim_args a;
        char err[300];
        if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
            fprintf(argc < 2 ? stderr : stdout,
                    "usage: wsm-agent sim list [--json] | boot NAME|UDID [--no-open] | tap X Y [--ms HOLD] [--retry]\n"
                    "                         | swipe X1 Y1 X2 Y2 [--ms N] [--hz N|display] [--ease E]\n"
                    "                         | scroll up|down|left|right [--repeat N | --seconds N [--ready]] [--bounce] [--ms N] [--distance F] [--pause MS]\n"
                    "                                  [--hz N|display] [--ease E]\n"
                    "                         | type TEXT | type --stdin | home | screenshot [--out FILE.png|--base64] | geometry [--json]\n"
                    "                         | fps [--seconds N] [--scroll up|down|left|right [--one-way] [--hz N] [--ms N] [--pause MS] [--distance F]]\n"
                    "                               [--capture auto|sck|display-stream|window-server|window-poll] [--json]\n"
                    "       every command: --device NAME|UDID; pointer commands: --title-bar N, --no-move. Coordinates: device points.\n"
                    "       --hz: events a second (10..480, display; default 120). --ease: linear, in-out (swipe), out, fling (scroll).\n"
                    "       docs/ios-simulator.md\n");
            return argc < 2 ? WSM_SIM_EXIT_USAGE : 0;
        }
        if (wsm_sim_parse_args(argc - 1, argv + 1, &a, err, sizeof err)) return fail(WSM_SIM_EXIT_USAGE, @(err));
        switch (a.cmd) {
            case WSM_SIM_LIST: return cmdList(&a);
            case WSM_SIM_BOOT: return cmdBoot(&a);
            case WSM_SIM_TAP: case WSM_SIM_SWIPE: case WSM_SIM_SCROLL: return cmdPointer(&a);
            case WSM_SIM_TYPE: case WSM_SIM_HOME: return cmdKeys(&a);
            case WSM_SIM_SHOT: return cmdScreenshot(&a);
            case WSM_SIM_GEOMETRY: return cmdGeometry(&a);
            case WSM_SIM_FPS: return cmdFps(&a);
        }
        return WSM_SIM_EXIT_USAGE;
    }
}
