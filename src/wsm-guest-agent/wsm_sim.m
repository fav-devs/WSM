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
//   wsm-agent sim tap X Y [--ms HOLD]                   device points, top-left of the visible screen
//   wsm-agent sim swipe X1 Y1 X2 Y2 [--ms N]
//   wsm-agent sim scroll up|down|left|right [--repeat N] [--ms N] [--distance F] [--pause MS]
//   wsm-agent sim type TEXT | type --stdin              the device's hardware keyboard (US key codes)
//   wsm-agent sim home                                  Device > Home (cmd+shift+h)
//   wsm-agent sim screenshot [--out FILE.png | --base64]  the device's own framebuffer (simctl io)
//   wsm-agent sim geometry [--json]                     where the screen is: window, title bar, scale
// Every command takes --device NAME|UDID (needed when more than one simulator is booted); the pointer
// commands take --title-bar N (points) to override the measured title bar.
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

// One ui request; *answer is the parsed "ok":true document (wj_free it) and, when raw is given, *raw its text
// (free it). 0, or the exit code (printed).
static int uiCall(wsm_ui_req *r, int timeout_ms, wj **answer, char **raw, size_t *rawLen) {
    char *resp = NULL, err[300];
    size_t len = 0;
    *answer = NULL;
    if (raw) *raw = NULL;
    int rc = wsm_ui_call(gSupport, r, timeout_ms, &resp, &len, err, sizeof err);
    if (rc) return fail(rc, @(err));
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

static BOOL simulatorRunning(void) {
    return runTool(@[ @"/usr/bin/pgrep", @"-xq", @"Simulator" ], 10, NULL, NULL) == 0;
}

typedef struct {
    int idx;            // into gDevs
    wsm_sim_window win;
    wsm_sim_geom g;
} Target;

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
    free(raw);
    if (nw < 0) return fail(WSM_SIM_EXIT_FAIL, @"WSM's helper gave an unreadable window list");
    char err[1500];
    int k = wsm_sim_match_window(wins, nw, gDevs, gNDevs, t->idx, titles, err, sizeof err);
    if (k < 0) { free(wins); return fail(WSM_SIM_EXIT_NOTFOUND, @(err)); }
    t->win = wins[k];
    free(wins);
    if (wsm_sim_geometry(t->win.r, d->pt_w, d->pt_h, a->title_bar, &t->g, err, sizeof err)) return fail(WSM_SIM_EXIT_FAIL, @(err));
    return 0;
}

static void putDevice(wsm_buf *b, const wsm_sim_device *d) {
    wsm_buf_json_kv(b, 1, "device", d->name);
    wsm_buf_json_kv(b, 1, "udid", d->udid);
    wsm_buf_json_kv(b, 1, "runtime", d->runtime);
}

static int printOk(wsm_buf *b) {   // {"ok":true<b>}
    if (b->oom) return fail(WSM_SIM_EXIT_FAIL, @"out of memory");
    printf("{\"ok\":true%.*s}\n", (int)b->len, b->p ? b->p : "");
    wsm_buf_free(b);
    return 0;
}

// A gesture in device points: one point = a tap held for ms; two = a swipe over ms.
static int gesture(const Target *t, const double (*pts)[2], int n, int ms, wsm_buf *out) {
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_DRAG;
    snprintf(r.app, sizeof r.app, "%s", WSM_SIM_BUNDLE);
    r.window = t->win.id;
    r.ms = ms;
    char err[300];
    for (int i = 0; i < n; i++) {
        if (wsm_sim_to_screen(&t->g, pts[i][0], pts[i][1], &r.path[i][0], &r.path[i][1], err, sizeof err)) return fail(WSM_SIM_EXIT_USAGE, @(err));
    }
    r.npath = n;
    wj *v = NULL;
    int rc = uiCall(&r, ms + 15000, &v, NULL, NULL);
    if (rc) return rc;
    const char *cov = wj_str(wj_get(v, "covered_by"));
    if (cov && *cov) {
        fprintf(stderr, "wsm sim: warning: %s is in front of the Simulator window there; the gesture may have gone to it\n", cov);
        if (out) wsm_buf_json_kv(out, 1, "covered_by", cov);
    }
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
    }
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
    if (a->cmd == WSM_SIM_TAP) {
        const double p[1][2] = {{a->v[0], a->v[1]}};
        rc = gesture(&t, p, 1, a->ms, &b);
    } else if (a->cmd == WSM_SIM_SWIPE) {
        const double p[2][2] = {{a->v[0], a->v[1]}, {a->v[2], a->v[3]}};
        rc = gesture(&t, p, 2, a->ms, &b);
    } else {
        double p[2][2];
        wsm_sim_scroll_path(t.g.dev_w, t.g.dev_h, a->dir, a->distance, p[0], p[1]);
        for (int i = 0; i < a->repeat && !rc; i++) {
            if (i && a->pause_ms) usleep((useconds_t)a->pause_ms * 1000u);
            rc = gesture(&t, (const double (*)[2])p, 2, a->ms, i == a->repeat - 1 ? &b : NULL);
        }
        char tx[80];
        snprintf(tx, sizeof tx, ",\"repeat\":%d", a->repeat);
        wsm_buf_puts(&b, tx);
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

int sim_main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (wsm_support_dir(gSupport, sizeof gSupport) != 0) return fail(WSM_SIM_EXIT_FAIL, @"HOME is not set");
        wsm_sim_args a;
        char err[300];
        if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
            fprintf(argc < 2 ? stderr : stdout,
                    "usage: wsm-agent sim list [--json] | boot NAME|UDID [--no-open] | tap X Y [--ms HOLD]\n"
                    "                         | swipe X1 Y1 X2 Y2 [--ms N] | scroll up|down|left|right [--repeat N] [--ms N] [--distance F] [--pause MS]\n"
                    "                         | type TEXT | type --stdin | home | screenshot [--out FILE.png|--base64] | geometry [--json]\n"
                    "       every command: --device NAME|UDID; pointer commands: --title-bar N. Coordinates: device points.\n"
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
        }
        return WSM_SIM_EXIT_USAGE;
    }
}
