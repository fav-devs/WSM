#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "wsm_sim.h"
#include "wsm_json.h"
#include "wsm_motion.h"
#include <ctype.h>
#include <math.h>   // isfinite, fabs, fmin (libSystem on macOS; -lm for the Linux tests)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int set_err(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}
static void copy_to(char *dst, size_t cap, const char *s) { snprintf(dst, cap, "%s", s ? s : ""); }

// ------------------------------------------------------------------ simctl

int wsm_sim_runtime_name(const char *id, char *out, size_t n) {
    const char *k = id ? strrchr(id, '.') : NULL;
    if (!k || !k[1] || n < 2) return -1;
    k++;
    const char *dash = strchr(k, '-');
    if (!dash || dash == k || !isdigit((unsigned char)dash[1])) return -1;
    // "iOS-18-2" -> "iOS 18.2"
    size_t o = 0;
    for (const char *p = k; *p && o + 1 < n; p++) {
        char c = *p;
        if (c == '-') c = p == dash ? ' ' : '.';
        out[o++] = c;
    }
    out[o] = 0;
    return 0;
}

int wsm_sim_parse_devices(const char *json, size_t len, wsm_sim_device **out) {
    *out = NULL;
    char err[80];
    wj *v = json ? wj_parse(json, len, err, sizeof err) : NULL;
    const wj *devs = v ? wj_get(v, "devices") : NULL;
    if (!devs || devs->t != WJ_OBJ) { wj_free(v); return -1; }
    size_t total = 0;
    for (size_t i = 0; i < devs->count; i++)
        if (devs->items[i]->t == WJ_ARR) total += devs->items[i]->count;
    wsm_sim_device *d = total ? (wsm_sim_device *)calloc(total, sizeof *d) : NULL;
    if (total && !d) { wj_free(v); return -1; }
    int n = 0;
    for (size_t i = 0; i < devs->count; i++) {
        const wj *list = devs->items[i];
        if (list->t != WJ_ARR) continue;
        char rt[64] = "";
        if (wsm_sim_runtime_name(devs->keys[i], rt, sizeof rt)) copy_to(rt, sizeof rt, devs->keys[i]);
        for (size_t j = 0; j < list->count; j++) {
            const wj *e = list->items[j];
            const char *udid = wj_str(wj_get(e, "udid")), *name = wj_str(wj_get(e, "name"));
            if (e->t != WJ_OBJ || !udid || !name) continue;
            wsm_sim_device *x = &d[n++];
            copy_to(x->udid, sizeof x->udid, udid);
            copy_to(x->name, sizeof x->name, name);
            copy_to(x->runtime, sizeof x->runtime, rt);
            copy_to(x->state, sizeof x->state, wj_str(wj_get(e, "state")));
            copy_to(x->type_id, sizeof x->type_id, wj_str(wj_get(e, "deviceTypeIdentifier")));
            const wj *av = wj_get(e, "isAvailable");
            x->available = !av || (av->t == WJ_BOOL && av->b);
        }
    }
    wj_free(v);
    if (!n) { free(d); d = NULL; }
    *out = d;
    return n;
}

int wsm_sim_devicetype_path(const char *json, size_t len, const char *type_id, char *path, size_t n) {
    char err[80];
    wj *v = json && type_id ? wj_parse(json, len, err, sizeof err) : NULL;
    const wj *types = v ? wj_get(v, "devicetypes") : NULL;
    int rc = -1;
    for (size_t i = 0; types && types->t == WJ_ARR && i < types->count; i++) {
        const wj *t = types->items[i];
        const char *id = wj_str(wj_get(t, "identifier")), *bp = wj_str(wj_get(t, "bundlePath"));
        if (id && bp && !strcmp(id, type_id) && strlen(bp) < n) {
            memcpy(path, bp, strlen(bp) + 1);
            rc = 0;
            break;
        }
    }
    wj_free(v);
    return rc;
}

int wsm_sim_points(double px_w, double px_h, double scale, double *pt_w, double *pt_h) {
    if (!(isfinite(px_w) && isfinite(px_h) && isfinite(scale)) || px_w < 32 || px_h < 32 || px_w > 20000 || px_h > 20000 ||
        scale < 1 || scale > 4)
        return -1;
    *pt_w = px_w / scale;
    *pt_h = px_h / scale;
    return 0;
}

static int booted(const wsm_sim_device *d) { return !strcmp(d->state, "Booted"); }

// "iOS 18.2" > "iOS 17.5": the version numbers after the space, compared one by one.
static int runtime_cmp(const char *a, const char *b) {
    const char *pa = strchr(a, ' '), *pb = strchr(b, ' ');
    pa = pa ? pa + 1 : a;
    pb = pb ? pb + 1 : b;
    while (*pa || *pb) {
        long x = strtol(pa, (char **)&pa, 10), y = strtol(pb, (char **)&pb, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*pa == '.') pa++;
        if (*pb == '.') pb++;
        if (!isdigit((unsigned char)*pa) && !isdigit((unsigned char)*pb)) break;
    }
    return 0;
}

static void list_into(char *err, size_t errlen, const char *head, const wsm_sim_device *d, const int *idx, int k, const char *tail) {
    if (!err || !errlen) return;
    size_t o = (size_t)snprintf(err, errlen, "%s", head);
    for (int i = 0; i < k && o < errlen; i++)
        o += (size_t)snprintf(err + o, errlen - o, "%s%s (%s, %s)", i ? ", " : "", d[idx[i]].name, d[idx[i]].runtime, d[idx[i]].udid);
    if (o < errlen) snprintf(err + o, errlen - o, "%s", tail);
}

int wsm_sim_pick(const wsm_sim_device *d, int n, const char *sel, int want_booted, int *code, char *err, size_t errlen) {
    int idx[64], k = 0;
    *code = WSM_SIM_EXIT_NOTFOUND;
    char m[400];
    if (!sel || !*sel) {
        if (!want_booted) { *code = WSM_SIM_EXIT_USAGE; return set_err(err, errlen, "name the device (a name or UDID from `wsm sim list`)"); }
        for (int i = 0; i < n && k < 64; i++) if (booted(&d[i])) idx[k++] = i;
        if (k == 1) return idx[0];
        if (k == 0) return set_err(err, errlen, "no simulator is booted (wsm sim boot NAME, or wsm sim list)");
        *code = WSM_SIM_EXIT_USAGE;
        snprintf(m, sizeof m, "%d simulators are booted: ", k);
        list_into(err, errlen, m, d, idx, k, ". Choose one with --device NAME|UDID");
        return -1;
    }
    for (int i = 0; i < n; i++)
        if (!strcasecmp(d[i].udid, sel)) {
            if (want_booted && !booted(&d[i])) {
                snprintf(m, sizeof m, "%s (%s) is not booted (state: %s); boot it with `wsm sim boot %s`", d[i].name, d[i].udid,
                         d[i].state[0] ? d[i].state : "unknown", d[i].udid);
                return set_err(err, errlen, m);
            }
            return i;
        }
    for (int i = 0; i < n && k < 64; i++) if (d[i].available && !strcasecmp(d[i].name, sel)) idx[k++] = i;
    if (k == 0) {
        snprintf(m, sizeof m, "no simulator is called \"%.150s\" (wsm sim list shows them)", sel);
        return set_err(err, errlen, m);
    }
    int b[64], nb = 0;
    for (int i = 0; i < k; i++) if (booted(&d[idx[i]])) b[nb++] = idx[i];
    if (nb == 1) return b[0];
    if (nb > 1) {
        *code = WSM_SIM_EXIT_USAGE;
        snprintf(m, sizeof m, "%d booted simulators are called \"%.100s\": ", nb, sel);
        list_into(err, errlen, m, d, b, nb, ". Use the UDID");
        return -1;
    }
    if (want_booted) {
        snprintf(m, sizeof m, "%.150s is not booted; boot it with `wsm sim boot \"%.150s\"`", sel, sel);
        return set_err(err, errlen, m);
    }
    // Not booted, to be booted: the newest runtime, unless two share it.
    int best = idx[0], tie = 0;
    for (int i = 1; i < k; i++) {
        int c = runtime_cmp(d[idx[i]].runtime, d[best].runtime);
        if (c > 0) { best = idx[i]; tie = 0; }
        else if (c == 0) tie = 1;
    }
    if (tie) {
        *code = WSM_SIM_EXIT_USAGE;
        snprintf(m, sizeof m, "%d simulators are called \"%.100s\": ", k, sel);
        list_into(err, errlen, m, d, idx, k, ". Use the UDID");
        return -1;
    }
    return best;
}

// ------------------------------------------------------------------ windows

int wsm_sim_parse_windows(const char *json, size_t len, wsm_sim_window **out, int *titles) {
    *out = NULL;
    *titles = 0;
    char err[80];
    wj *v = json ? wj_parse(json, len, err, sizeof err) : NULL;
    const wj *list = v ? wj_get(v, "windows") : NULL, *t = v ? wj_get(v, "titles") : NULL;
    if (!list || list->t != WJ_ARR) { wj_free(v); return -1; }
    *titles = t && t->t == WJ_BOOL && t->b;
    wsm_sim_window *w = list->count ? (wsm_sim_window *)calloc(list->count, sizeof *w) : NULL;
    if (list->count && !w) { wj_free(v); return -1; }
    int n = 0;
    for (size_t i = 0; i < list->count; i++) {
        const wj *e = list->items[i], *id = wj_get(e, "id"), *x = wj_get(e, "x"), *y = wj_get(e, "y"), *ww = wj_get(e, "width"),
                 *hh = wj_get(e, "height");
        if (!id || !x || !y || !ww || !hh || id->t != WJ_NUM || x->t != WJ_NUM || y->t != WJ_NUM || ww->t != WJ_NUM || hh->t != WJ_NUM) continue;
        wsm_sim_window *o = &w[n++];
        o->id = (long)id->n;
        copy_to(o->title, sizeof o->title, wj_str(wj_get(e, "title")));
        o->r.x = x->n;
        o->r.y = y->n;
        o->r.w = ww->n;
        o->r.h = hh->n;
    }
    wj_free(v);
    if (!n) { free(w); w = NULL; }
    *out = w;
    return n;
}

static int has_token(const char *hay, const char *needle) {   // needle in hay, not inside a longer number
    size_t n = strlen(needle);
    if (!n) return 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) {
        char before = p == hay ? ' ' : p[-1], after = p[n];
        if (!isdigit((unsigned char)before) && before != '.' && !isdigit((unsigned char)after) && !(after == '.' && isdigit((unsigned char)p[n + 1])))
            return 1;
    }
    return 0;
}

int wsm_sim_title_matches(const char *title, const char *name, const char *runtime, int need_runtime) {
    size_t n = name ? strlen(name) : 0;
    if (!title || !n || strncmp(title, name, n)) return 0;
    const char *rest = title + n;
    if (!*rest) return !need_runtime;
    static const char *const seps[] = {" \xE2\x80\x93 ", " \xE2\x80\x94 ", " - ", " ("};   // en dash, em dash, hyphen, parenthesis
    int sep = 0;
    for (size_t i = 0; i < sizeof seps / sizeof seps[0]; i++)
        if (!strncmp(rest, seps[i], strlen(seps[i]))) sep = 1;
    if (!sep) return 0;   // "iPhone 16" must not match "iPhone 16 Pro"
    if (!need_runtime) return 1;
    const char *ver = runtime ? strchr(runtime, ' ') : NULL;   // "iOS 18.2" -> "18.2"
    return runtime && (strstr(rest, runtime) || (ver && has_token(rest, ver + 1)));
}

int wsm_sim_match_window(const wsm_sim_window *w, int nw, const wsm_sim_device *devs, int ndev, int idx, int titles, char *err,
                         size_t errlen) {
    const wsm_sim_device *d = &devs[idx];
    int nbooted = 0, same_name = 0;
    for (int i = 0; i < ndev; i++)
        if (booted(&devs[i])) {
            nbooted++;
            if (!strcmp(devs[i].name, d->name)) same_name++;
        }
    char m[600];
    if (nw <= 0) {
        snprintf(m, sizeof m, "%s (%s) has no Simulator window on screen: open it with `wsm sim boot %s` (or open -a Simulator); "
                 "a minimized window does not count", d->name, d->udid, d->udid);
        return set_err(err, errlen, m);
    }
    if (titles) {
        for (int i = 0; i < nw; i++)
            if (wsm_sim_title_matches(w[i].title, d->name, d->runtime, same_name > 1)) return i;
    }
    // One device, one window: it is that one, whatever the title says (or hides).
    if (nbooted == 1 && nw == 1) return 0;
    if (!titles) {
        snprintf(m, sizeof m, "there are %d Simulator windows and macOS hides their titles from WSM's helper: grant Screen Recording "
                 "to ~/bin/wsm_apps (wsmg grants, or System Settings > Privacy & Security > Screen & System Audio Recording), "
                 "or close the other simulators", nw);
        return set_err(err, errlen, m);
    }
    size_t o = (size_t)snprintf(m, sizeof m, "no Simulator window is %s's (%s)%s; the windows are:", d->name, d->runtime,
                                same_name > 1 ? ", and two booted devices share that name: the title must name the runtime" : "");
    for (int i = 0; i < nw && o < sizeof m; i++) o += (size_t)snprintf(m + o, sizeof m - o, "%s \"%s\"", i ? "," : "", w[i].title);
    return set_err(err, errlen, m);
}

// ------------------------------------------------------------------ geometry

int wsm_sim_geometry(wsm_sim_rect win, double pt_w, double pt_h, double title_bar, wsm_sim_geom *g, char *err, size_t errlen) {
    memset(g, 0, sizeof *g);
    if (!(isfinite(pt_w) && isfinite(pt_h) && pt_w > 0 && pt_h > 0)) return set_err(err, errlen, "the device's screen size is not known");
    if (!(isfinite(win.x) && isfinite(win.y) && isfinite(win.w) && isfinite(win.h)) || win.w < 10 || win.h < 10)
        return set_err(err, errlen, "the Simulator window has no usable size");
    const double dims[2][2] = {{pt_w, pt_h}, {pt_h, pt_w}};   // portrait, landscape
    int best = -1;
    double best_t = 0, best_s = 0;
    if (title_bar >= 0) {
        double avail = win.h - title_bar;
        if (!(isfinite(title_bar)) || avail < 10) return set_err(err, errlen, "--title-bar leaves no room for the screen");
        double best_waste = 0;
        for (int o = 0; o < 2; o++) {
            double s = fmin(win.w / dims[o][0], avail / dims[o][1]);
            double waste = (win.w - dims[o][0] * s) * avail + (avail - dims[o][1] * s) * win.w;   // area left over
            if (best < 0 || waste < best_waste) { best = o; best_waste = waste; best_s = s; }
        }
        g->scale = best_s;
        g->dev_w = dims[best][0];
        g->dev_h = dims[best][1];
        g->title_h = title_bar;
        g->screen.w = g->dev_w * best_s;
        g->screen.h = g->dev_h * best_s;
        g->screen.x = win.x + (win.w - g->screen.w) / 2;
        g->screen.y = win.y + title_bar + (avail - g->screen.h) / 2;
    } else {
        for (int o = 0; o < 2; o++) {
            double s = win.w / dims[o][0], t = win.h - dims[o][1] * s;
            if (t < -1.0 || t > WSM_SIM_MAX_TITLE) continue;   // a pixel of rounding either way
            if (t < 0) t = 0;
            if (best < 0 || t < best_t) { best = o; best_t = t; best_s = s; }
        }
        if (best < 0) {
            char m[400];
            snprintf(m, sizeof m, "the Simulator window (%.0fx%.0f) does not hold a %gx%g-point screen under a title bar. Is the device "
                     "bezel shown? Turn it off (defaults write com.apple.iphonesimulator ShowChrome -bool false, then quit and reopen "
                     "Simulator; `wsm sim boot` does this), or give the title bar's height with --title-bar N",
                     win.w, win.h, pt_w, pt_h);
            return set_err(err, errlen, m);
        }
        g->scale = best_s;
        g->dev_w = dims[best][0];
        g->dev_h = dims[best][1];
        g->title_h = best_t;
        g->screen.x = win.x;
        g->screen.y = win.y + best_t;
        g->screen.w = win.w;
        g->screen.h = win.h - best_t;
    }
    g->landscape = best == 1;
    return 0;
}

int wsm_sim_to_screen(const wsm_sim_geom *g, double x, double y, double *sx, double *sy, char *err, size_t errlen) {
    if (!(isfinite(x) && isfinite(y)) || x < 0 || y < 0 || x > g->dev_w || y > g->dev_h) {
        char m[200];
        snprintf(m, sizeof m, "%g,%g is off the device screen (0..%g x 0..%g points)", x, y, g->dev_w, g->dev_h);
        return set_err(err, errlen, m);
    }
    double px = g->screen.x + x * g->scale, py = g->screen.y + y * g->scale;
    // The last row and column still land inside the window.
    double maxx = g->screen.x + g->screen.w - 0.5, maxy = g->screen.y + g->screen.h - 0.5;
    *sx = px > maxx ? maxx : px;
    *sy = py > maxy ? maxy : py;
    return 0;
}

void wsm_sim_from_screen(const wsm_sim_geom *g, double sx, double sy, double *x, double *y) {
    *x = (sx - g->screen.x) / g->scale;
    *y = (sy - g->screen.y) / g->scale;
}

char *wsm_sim_geom_json(const wsm_sim_rect *win, const wsm_sim_geom *g) {
    char t[600];
    snprintf(t, sizeof t,
             "{\"window\":[%.10g,%.10g,%.10g,%.10g],\"screen\":[%.10g,%.10g,%.10g,%.10g],\"points\":[%.10g,%.10g],\"scale\":%.6g,"
             "\"title_bar\":%.6g,\"orientation\":\"%s\"}",
             win->x, win->y, win->w, win->h, g->screen.x, g->screen.y, g->screen.w, g->screen.h, g->dev_w, g->dev_h, g->scale,
             g->title_h, g->landscape ? "landscape" : "portrait");
    return strdup(t);
}

int wsm_sim_scroll_path(double dev_w, double dev_h, const char *dir, double distance, double from[2], double to[2]) {
    if (!dir || !(distance >= 0.1 && distance <= 0.9)) return -1;
    double cx = dev_w / 2, cy = dev_h / 2, dy = dev_h * distance / 2, dx = dev_w * distance / 2;
    if (!strcmp(dir, "down")) { from[0] = cx; from[1] = cy + dy; to[0] = cx; to[1] = cy - dy; }
    else if (!strcmp(dir, "up")) { from[0] = cx; from[1] = cy - dy; to[0] = cx; to[1] = cy + dy; }
    else if (!strcmp(dir, "right")) { from[0] = cx + dx; from[1] = cy; to[0] = cx - dx; to[1] = cy; }
    else if (!strcmp(dir, "left")) { from[0] = cx - dx; from[1] = cy; to[0] = cx + dx; to[1] = cy; }
    else return -1;
    return 0;
}

// ------------------------------------------------------------------ displays

static int rect_of(const wj *x, const wj *y, const wj *w, const wj *h, wsm_sim_rect *r) {
    if (!x || !y || !w || !h || x->t != WJ_NUM || y->t != WJ_NUM || w->t != WJ_NUM || h->t != WJ_NUM) return -1;
    if (!(w->n > 0 && h->n > 0)) return -1;
    r->x = x->n; r->y = y->n; r->w = w->n; r->h = h->n;
    return 0;
}

int wsm_sim_parse_displays(const char *json, size_t len, wsm_sim_display *out, int max) {
    char err[80];
    wj *v = json ? wj_parse(json, len, err, sizeof err) : NULL;
    if (!v) return -1;
    const wj *list = wj_get(v, "displays");
    if (!list) { wj_free(v); return 0; }
    if (list->t != WJ_ARR) { wj_free(v); return -1; }
    int n = 0;
    for (size_t i = 0; i < list->count && n < max; i++) {
        const wj *e = list->items[i], *vis = wj_get(e, "visible"), *m = wj_get(e, "main"), *hz = wj_get(e, "hz");
        wsm_sim_display *d = &out[n];
        memset(d, 0, sizeof *d);
        if (rect_of(wj_get(e, "x"), wj_get(e, "y"), wj_get(e, "width"), wj_get(e, "height"), &d->r)) continue;
        d->visible = d->r;
        if (vis && vis->t == WJ_ARR && vis->count == 4) rect_of(vis->items[0], vis->items[1], vis->items[2], vis->items[3], &d->visible);
        d->main = m && m->t == WJ_BOOL && m->b;
        d->hz = hz && hz->t == WJ_NUM && hz->n > 0 ? hz->n : 0;
        n++;
    }
    wj_free(v);
    return n;
}

static double overlap(wsm_sim_rect a, wsm_sim_rect b) {
    const double w = fmin(a.x + a.w, b.x + b.w) - fmax(a.x, b.x), h = fmin(a.y + a.h, b.y + b.h) - fmax(a.y, b.y);
    return w > 0 && h > 0 ? w * h : 0;
}

int wsm_sim_place(wsm_sim_rect win, const wsm_sim_display *d, int n, double *x, double *y) {
    if (n <= 0 || !(win.w > 0 && win.h > 0)) return -1;
    double seen = 0;
    for (int i = 0; i < n; i++) seen += overlap(win, d[i].r);   // displays do not overlap one another
    if (seen >= win.w * win.h - 0.5) return 0;
    const wsm_sim_display *m = &d[0];
    for (int i = 0; i < n; i++) if (d[i].main) { m = &d[i]; break; }
    const wsm_sim_rect v = m->visible;
    *x = v.x + (v.w > win.w ? floor((v.w - win.w) / 2) : 0);
    *y = v.y;
    return win.w > v.w || win.h > v.h ? 2 : 1;
}

// ------------------------------------------------------------------ arguments

static const char *const kCmds[WSM_SIM_NCMDS] = {"list", "boot", "tap", "swipe", "scroll", "type", "home", "screenshot", "geometry", "fps"};

const char *wsm_sim_cmd_name(int cmd) { return cmd >= 0 && cmd < WSM_SIM_NCMDS ? kCmds[cmd] : NULL; }

static int num(const char *s, double lo, double hi, double *out) {
    char *end;
    if (!s || !*s) return -1;
    double v = strtod(s, &end);
    if (*end || !isfinite(v) || v < lo || v > hi) return -1;
    *out = v;
    return 0;
}
static int inum(const char *s, long lo, long hi, int *out) {
    char *end;
    if (!s || !*s) return -1;
    long v = strtol(s, &end, 10);
    if (*end || v < lo || v > hi) return -1;
    *out = (int)v;
    return 0;
}

int wsm_sim_parse_args(int argc, const char *const *argv, wsm_sim_args *a, char *err, size_t errlen) {
    memset(a, 0, sizeof *a);
    a->cmd = -1;
    a->ms = -1;
    a->repeat = 1;
    a->distance = 0.5;
    a->title_bar = -1;
    a->ease = -1;
    a->seconds = -1;
    a->pause_ms = -1;
    if (argc < 1 || !argv[0]) return set_err(err, errlen, "usage: wsmg sim list|boot|tap|swipe|scroll|type|home|screenshot|geometry|fps ...");
    for (int i = 0; i < WSM_SIM_NCMDS; i++) if (!strcmp(argv[0], kCmds[i])) a->cmd = i;
    if (a->cmd < 0) return set_err(err, errlen, "unknown command (list, boot, tap, swipe, scroll, type, home, screenshot, geometry, fps)");
    const char *pos[5];
    int npos = 0;
    char m[200];
    for (int i = 1; i < argc; i++) {
        const char *x = argv[i], *next = i + 1 < argc ? argv[i + 1] : NULL;
        const int c = a->cmd;
        if ((!strcmp(x, "--device") || !strcmp(x, "-d")) && next) {
            if (strlen(next) >= sizeof a->device || !*next) return set_err(err, errlen, "--device takes a name or UDID");
            copy_to(a->device, sizeof a->device, next);
            i++;
        } else if (!strcmp(x, "--title-bar") && next && c != WSM_SIM_LIST && c != WSM_SIM_BOOT && c != WSM_SIM_SHOT) {
            if (num(next, 0, WSM_SIM_MAX_TITLE * 2, &a->title_bar)) return set_err(err, errlen, "--title-bar takes points, 0..240");
            i++;
        } else if (!strcmp(x, "--ms") && next && (c == WSM_SIM_TAP || c == WSM_SIM_SWIPE || c == WSM_SIM_SCROLL || c == WSM_SIM_FPS)) {
            if (inum(next, c == WSM_SIM_TAP ? 1 : 0, 10000, &a->ms)) return set_err(err, errlen, "--ms is 0..10000 (tap: 1..10000)");
            i++;
        } else if (!strcmp(x, "--repeat") && next && c == WSM_SIM_SCROLL) {
            if (inum(next, 1, 100, &a->repeat)) return set_err(err, errlen, "--repeat is 1..100");
            i++;
        } else if (!strcmp(x, "--pause") && next && (c == WSM_SIM_SCROLL || c == WSM_SIM_FPS)) {
            if (inum(next, 0, 10000, &a->pause_ms)) return set_err(err, errlen, "--pause is 0..10000 ms");
            i++;
        } else if (!strcmp(x, "--hz") && next && (c == WSM_SIM_SWIPE || c == WSM_SIM_SCROLL || c == WSM_SIM_FPS)) {
            int hz = 0;
            if (!strcmp(next, "display")) hz = WSM_MOTION_HZ_DISPLAY;
            else if (inum(next, WSM_MOTION_HZ_MIN, WSM_MOTION_HZ_MAX, &hz)) return set_err(err, errlen, "--hz is 10..480, or display");
            a->hz = hz;
            i++;
        } else if (!strcmp(x, "--ease") && next && (c == WSM_SIM_SWIPE || c == WSM_SIM_SCROLL || c == WSM_SIM_FPS)) {
            if ((a->ease = wsm_ease_from_name(next)) < 0) return set_err(err, errlen, "--ease is linear, in-out, out or fling");
            i++;
        } else if (!strcmp(x, "--retry") && c == WSM_SIM_TAP) {
            a->retry = 1;
        } else if (!strcmp(x, "--seconds") && next && c == WSM_SIM_FPS) {
            if (inum(next, 1, WSM_SIM_FPS_MAX_S, &a->seconds)) return set_err(err, errlen, "--seconds is 1..25");
            i++;
        } else if (!strcmp(x, "--seconds") && next && c == WSM_SIM_SCROLL) {
            if (inum(next, 1, 300, &a->seconds)) return set_err(err, errlen, "scroll --seconds is 1..300");
            i++;
        } else if (!strcmp(x, "--bounce") && c == WSM_SIM_SCROLL) {
            a->bounce = 1;
        } else if (!strcmp(x, "--ready") && c == WSM_SIM_SCROLL) {
            a->ready = 1;
        } else if (!strcmp(x, "--one-way") && c == WSM_SIM_FPS) {
            a->bounce = -1;
        } else if (!strcmp(x, "--capture") && next && c == WSM_SIM_FPS) {
            if ((a->capture = wsm_capture_from_name(next)) < 0)
                return set_err(err, errlen, "--capture is auto, screencapturekit (sck), display-stream, window-server or window-poll");
            i++;
        } else if (!strcmp(x, "--scroll") && next && c == WSM_SIM_FPS) {
            if (strcmp(next, "up") && strcmp(next, "down") && strcmp(next, "left") && strcmp(next, "right"))
                return set_err(err, errlen, "--scroll is up, down, left or right");
            copy_to(a->dir, sizeof a->dir, next);
            i++;
        } else if (!strcmp(x, "--no-move") && c != WSM_SIM_LIST && c != WSM_SIM_BOOT && c != WSM_SIM_SHOT) {
            a->no_move = 1;
        } else if (!strcmp(x, "--distance") && next && (c == WSM_SIM_SCROLL || c == WSM_SIM_FPS)) {
            if (num(next, 0.1, 0.9, &a->distance)) return set_err(err, errlen, "--distance is 0.1..0.9 (a fraction of the screen)");
            i++;
        } else if (!strcmp(x, "--no-open") && c == WSM_SIM_BOOT) {
            a->no_open = 1;
        } else if (!strcmp(x, "--stdin") && c == WSM_SIM_TYPE) {
            a->text_stdin = 1;
        } else if (!strcmp(x, "--base64") && c == WSM_SIM_SHOT) {
            a->base64 = 1;
        } else if (!strcmp(x, "--out") && next && c == WSM_SIM_SHOT) {
            if (strlen(next) >= sizeof a->out || !*next) return set_err(err, errlen, "--out: path too long");
            copy_to(a->out, sizeof a->out, next);
            i++;
        } else if (!strcmp(x, "--json") && (c == WSM_SIM_LIST || c == WSM_SIM_GEOMETRY || c == WSM_SIM_FPS)) {
            a->json = 1;
        } else if (!strcmp(x, "--")) {
            for (i++; i < argc && npos < 5; i++) pos[npos++] = argv[i];
            if (i < argc) return set_err(err, errlen, "too many arguments");
        } else if (x[0] == '-' && x[1] && !(isdigit((unsigned char)x[1]) || x[1] == '.') ) {
            snprintf(m, sizeof m, "unknown option for %s: %.100s", kCmds[c], x);
            return set_err(err, errlen, m);
        } else {
            if (npos >= 5) return set_err(err, errlen, "too many arguments");
            pos[npos++] = x;
        }
    }
    switch (a->cmd) {
        case WSM_SIM_LIST: case WSM_SIM_HOME: case WSM_SIM_GEOMETRY:
            if (npos) return set_err(err, errlen, "this command takes no arguments");
            break;
        case WSM_SIM_FPS:
            if (npos) return set_err(err, errlen, "usage: fps [--seconds N] [--scroll up|down|left|right] [--hz N] [--json]");
            if (!a->dir[0] && (a->ms >= 0 || a->pause_ms >= 0 || a->hz || a->ease >= 0 || a->distance != 0.5 || a->bounce))
                return set_err(err, errlen, "--ms, --pause, --hz, --ease, --distance and --one-way go with --scroll");
            if (a->seconds < 0) a->seconds = 5;
            a->bounce = a->dir[0] && a->bounce == 0;   // down, up, down, ...: the list never runs out
            if (a->ms < 0) a->ms = WSM_SIM_SCROLL_MS;
            if (a->pause_ms < 0) a->pause_ms = 100;   // flings back to back: iOS's momentum carries over the gap
            if (a->ease < 0) a->ease = WSM_EASE_FLING;
            break;
        case WSM_SIM_BOOT:
            if (npos > 1 || (npos == 1 && a->device[0])) return set_err(err, errlen, "usage: boot NAME|UDID [--no-open]");
            if (npos == 1) {
                if (strlen(pos[0]) >= sizeof a->device || !*pos[0]) return set_err(err, errlen, "boot takes a name or UDID");
                copy_to(a->device, sizeof a->device, pos[0]);
            }
            if (!a->device[0]) return set_err(err, errlen, "usage: boot NAME|UDID [--no-open]   (wsm sim list shows them)");
            break;
        case WSM_SIM_TAP: case WSM_SIM_SWIPE: {
            int want = a->cmd == WSM_SIM_TAP ? 2 : 4;
            if (npos != want)
                return set_err(err, errlen, a->cmd == WSM_SIM_TAP ? "usage: tap X Y [--ms HOLD]   (device points)" : "usage: swipe X1 Y1 X2 Y2 [--ms N]   (device points)");
            for (int i = 0; i < want; i++)
                if (num(pos[i], 0, 100000, &a->v[i])) {
                    snprintf(m, sizeof m, "not a coordinate: %.60s (device points, 0 or more)", pos[i]);
                    return set_err(err, errlen, m);
                }
            if (a->ms < 0) a->ms = a->cmd == WSM_SIM_TAP ? WSM_SIM_TAP_MS : WSM_SIM_SWIPE_MS;
            if (a->cmd == WSM_SIM_SWIPE && a->ease < 0) a->ease = WSM_EASE_INOUT;   // a swipe stops where it ends
            break;
        }
        case WSM_SIM_SCROLL:
            if (npos != 1 || (strcmp(pos[0], "up") && strcmp(pos[0], "down") && strcmp(pos[0], "left") && strcmp(pos[0], "right")))
                return set_err(err, errlen, "usage: scroll up|down|left|right [--repeat N] [--ms N] [--distance F] [--pause MS]");
            copy_to(a->dir, sizeof a->dir, pos[0]);
            if (a->ms < 0) a->ms = WSM_SIM_SCROLL_MS;
            if (a->ease < 0) a->ease = WSM_EASE_FLING;   // a flick: iOS scrolls on with its own momentum
            if (a->seconds > 0 && a->repeat != 1) return set_err(err, errlen, "scroll takes --repeat or --seconds, not both");
            if (a->seconds < 0) a->seconds = 0;
            if (a->ready && !a->seconds) return set_err(err, errlen, "--ready goes with --seconds");
            break;
        case WSM_SIM_TYPE:
            if ((npos == 1) == a->text_stdin || npos > 1) return set_err(err, errlen, "usage: type TEXT | type --stdin");
            if (npos == 1) {
                if (!*pos[0]) return set_err(err, errlen, "type: the text is empty");
                a->text = pos[0];
            }
            break;
        case WSM_SIM_SHOT:
            if (npos) return set_err(err, errlen, "usage: screenshot [--out FILE.png | --base64]");
            if (a->base64 && a->out[0]) return set_err(err, errlen, "screenshot takes --out or --base64, not both");
            break;
    }
    if (a->pause_ms < 0) a->pause_ms = 200;
    return 0;
}
