#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "wsm_ui.h"
#include "wsm_apps.h"
#include "wsm_json.h"
#include "wsm_motion.h"
#include "wsm_outbox.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>   // isfinite only: the helpers link without libm
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const kOps[WSM_UI_NOPS] = { "tree", "click", "type", "key", "screenshot", "windows", "drag", "move", "fps" };

const char *wsm_ui_op_name(int op) { return op >= 0 && op < WSM_UI_NOPS ? kOps[op] : NULL; }

int wsm_ui_op_from_name(const char *name) {
    for (int i = 0; name && i < WSM_UI_NOPS; i++)
        if (!strcmp(name, kOps[i])) return i;
    return -1;
}

void wsm_ui_req_init(wsm_ui_req *r) {
    memset(r, 0, sizeof *r);
    r->op = -1;
    r->depth = 12;
    r->max_nodes = 400;
    r->max_px = 1568;
    r->ease = -1;
}

void wsm_ui_req_free(wsm_ui_req *r) {
    free(r->text);
    r->text = NULL;
}

int wsm_ui_target_valid(const char *t) {
    size_t n = t ? strlen(t) : 0;
    if (n == 0 || n >= 128) return 0;
    int levels = 1, digits = 0;
    for (size_t i = 0; i < n; i++) {
        if (t[i] == '.') {
            if (!digits || ++levels > 32) return 0;
            digits = 0;
        } else if (t[i] >= '0' && t[i] <= '9') {
            if (++digits > 5) return 0;
        } else {
            return 0;
        }
    }
    return digits > 0;
}

static int in_screen(double v) { return v >= -100000 && v <= 100000; }

static int utf8_ok(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t k = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!k || i + k > n || (c < 0x80 && c == 0)) return 0;
        for (size_t j = 1; j < k; j++) if (((unsigned char)s[i + j] & 0xC0) != 0x80) return 0;
        i += k;
    }
    return 1;
}

static int window_op(int op) {
    return op == WSM_UI_CLICK || op == WSM_UI_DRAG || op == WSM_UI_TYPE || op == WSM_UI_KEY || op == WSM_UI_MOVE || op == WSM_UI_FPS;
}
#define WSM_UI_MAX_WINDOW 4294967295.0   // a CGWindowID is 32 bits

static int req_valid(const wsm_ui_req *r) {
    if (!wsm_id_valid(r->id) || r->op < 0 || r->op >= WSM_UI_NOPS) return 0;
    if (r->app[0] && !wsm_bundle_valid(r->app)) return 0;
    // A window is always one of the named app's, and only the pointer and keyboard ops raise one.
    if (r->window < 0 || (double)r->window > WSM_UI_MAX_WINDOW || (r->window && (!r->app[0] || !window_op(r->op)))) return 0;
    if (r->keycodes && r->op != WSM_UI_TYPE) return 0;
    if (r->op != WSM_UI_DRAG && (r->npath || r->hz || r->ease != -1 || r->retry || r->for_ms || r->bounce || r->pause_ms)) return 0;
    if (r->op != WSM_UI_DRAG && r->op != WSM_UI_FPS && r->ms) return 0;
    if (r->capture < 0 || r->capture >= WSM_CAPTURE_N || (r->capture && r->op != WSM_UI_FPS)) return 0;
    if (r->op != WSM_UI_CLICK && r->op != WSM_UI_MOVE && r->has_xy) return 0;
    switch (r->op) {
        case WSM_UI_TREE: return r->depth >= 1 && r->depth <= 30 && r->max_nodes >= 1 && r->max_nodes <= 3000;
        case WSM_UI_CLICK:
            if (r->target[0]) return wsm_ui_target_valid(r->target) && !r->has_xy;
            return r->has_xy && isfinite(r->x) && isfinite(r->y) && in_screen(r->x) && in_screen(r->y);
        case WSM_UI_TYPE: {
            size_t n = r->text ? strlen(r->text) : 0;
            return n > 0 && n <= WSM_UI_MAX_TEXT && utf8_ok(r->text, n);
        }
        case WSM_UI_KEY: { uint16_t k; uint32_t f; return wsm_key_parse(r->keys, &k, &f) == 0; }
        case WSM_UI_SHOT: return r->max_px >= 200 && r->max_px <= 4096;
        case WSM_UI_WINDOWS: return r->app[0] != 0;
        case WSM_UI_DRAG:
            if (r->npath < 1 || r->npath > WSM_UI_MAX_PATH || r->ms < 0 || r->ms > WSM_UI_MAX_DRAG_MS) return 0;
            for (int i = 0; i < r->npath; i++)
                if (!isfinite(r->path[i][0]) || !isfinite(r->path[i][1]) || !in_screen(r->path[i][0]) || !in_screen(r->path[i][1])) return 0;
            if (!wsm_motion_hz_valid(r->hz) || r->ease < -1 || r->ease >= WSM_EASE_N) return 0;
            if (r->for_ms < 0 || r->for_ms > WSM_UI_MAX_DRAG_MS || r->pause_ms < 0 || r->pause_ms > WSM_UI_MAX_PAUSE_MS) return 0;
            if (r->for_ms && (r->npath < 2 || r->retry || r->ms < 1)) return 0;
            if (!r->for_ms && (r->bounce || r->pause_ms)) return 0;
            return !r->retry || (r->npath == 1 && r->window);
        case WSM_UI_MOVE:
            return r->window && r->has_xy && isfinite(r->x) && isfinite(r->y) && in_screen(r->x) && in_screen(r->y);
        case WSM_UI_FPS:
            return r->window && r->ms >= WSM_UI_FPS_MIN_MS && r->ms <= WSM_UI_FPS_MAX_MS;
    }
    return 0;
}

static void put_num(wsm_buf *b, const char *key, double v) {
    char t[80];
    snprintf(t, sizeof t, ",\"%s\":%.10g", key, v);
    wsm_buf_puts(b, t);
}

char *wsm_ui_req_json(const wsm_ui_req *r) {
    if (!req_valid(r)) return NULL;
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1");
    wsm_buf_json_kv(&b, 1, "id", r->id);
    wsm_buf_json_kv(&b, 1, "op", kOps[r->op]);
    if (r->app[0]) wsm_buf_json_kv(&b, 1, "app", r->app);
    switch (r->op) {
        case WSM_UI_TREE: put_num(&b, "depth", r->depth); put_num(&b, "max", r->max_nodes); break;
        case WSM_UI_MOVE: put_num(&b, "x", r->x); put_num(&b, "y", r->y); break;
        case WSM_UI_FPS:
            put_num(&b, "ms", r->ms);
            if (r->capture) wsm_buf_json_kv(&b, 1, "capture", wsm_capture_name(r->capture));
            break;
        case WSM_UI_CLICK:
            if (r->target[0]) wsm_buf_json_kv(&b, 1, "target", r->target);
            else { put_num(&b, "x", r->x); put_num(&b, "y", r->y); }
            if (r->right) wsm_buf_puts(&b, ",\"right\":true");
            if (r->dbl) wsm_buf_puts(&b, ",\"double\":true");
            break;
        case WSM_UI_TYPE: wsm_buf_json_kv(&b, 1, "text", r->text); break;
        case WSM_UI_KEY: wsm_buf_json_kv(&b, 1, "keys", r->keys); break;
        case WSM_UI_SHOT: put_num(&b, "max_px", r->max_px); break;
        case WSM_UI_WINDOWS: break;
        case WSM_UI_DRAG: {
            wsm_buf_puts(&b, ",\"path\":[");
            for (int i = 0; i < r->npath; i++) {
                char t[80];
                snprintf(t, sizeof t, "%s[%.10g,%.10g]", i ? "," : "", r->path[i][0], r->path[i][1]);
                wsm_buf_puts(&b, t);
            }
            wsm_buf_puts(&b, "]");
            put_num(&b, "ms", r->ms);
            if (r->hz) put_num(&b, "hz", r->hz);
            if (r->ease >= 0) wsm_buf_json_kv(&b, 1, "ease", wsm_ease_name(r->ease));
            if (r->retry) wsm_buf_puts(&b, ",\"retry\":true");
            if (r->for_ms) put_num(&b, "for_ms", r->for_ms);
            if (r->bounce) wsm_buf_puts(&b, ",\"bounce\":true");
            if (r->pause_ms) put_num(&b, "pause_ms", r->pause_ms);
            break;
        }
    }
    if (r->window) put_num(&b, "window", (double)r->window);
    if (r->keycodes) wsm_buf_puts(&b, ",\"keycodes\":true");
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

static int copy_str(char *dst, size_t cap, const wj *v) {
    const char *s = wj_str(v);
    if (!s || v->len >= cap || strlen(s) != v->len) return -1;
    memcpy(dst, s, v->len + 1);
    return 0;
}
static int get_int(const wj *o, const char *k, int *out) {
    const wj *v = wj_get(o, k);
    if (!v) return 0;
    if (v->t != WJ_NUM || !(v->n >= -1e6 && v->n <= 1e6) || (double)(long)v->n != v->n) return -1;
    *out = (int)v->n;
    return 0;
}
static int get_bool(const wj *o, const char *k, int *out) {
    const wj *v = wj_get(o, k);
    if (!v) return 0;
    if (v->t != WJ_BOOL) return -1;
    *out = v->b;
    return 0;
}

int wsm_ui_req_parse(const char *json, size_t len, wsm_ui_req *r) {
    wsm_ui_req_init(r);
    if (!json || len == 0 || len > WSM_UI_MAX_REQ || memchr(json, 0, len)) return -1;
    char err[80];
    wj *v = wj_parse(json, len, err, sizeof err);
    if (!v) return -1;
    int ok = -1;
    const wj *ver = wj_get(v, "v"), *id = wj_get(v, "id"), *op = wj_get(v, "op"), *app = wj_get(v, "app");
    if (v->t != WJ_OBJ || !ver || ver->t != WJ_NUM || ver->n != 1 || copy_str(r->id, sizeof r->id, id)) goto out;
    r->op = wsm_ui_op_from_name(wj_str(op));
    if (app && copy_str(r->app, sizeof r->app, app)) goto out;
    if (get_int(v, "depth", &r->depth) || get_int(v, "max", &r->max_nodes) || get_int(v, "max_px", &r->max_px) ||
        get_bool(v, "right", &r->right) || get_bool(v, "double", &r->dbl) || get_int(v, "ms", &r->ms) ||
        get_bool(v, "keycodes", &r->keycodes) || get_int(v, "hz", &r->hz) || get_bool(v, "retry", &r->retry) ||
        get_int(v, "for_ms", &r->for_ms) || get_bool(v, "bounce", &r->bounce) || get_int(v, "pause_ms", &r->pause_ms))
        goto out;
    const wj *ease = wj_get(v, "ease"), *cap = wj_get(v, "capture");
    if (ease && (r->ease = wsm_ease_from_name(wj_str(ease))) < 0) goto out;
    if (cap && (r->capture = wsm_capture_from_name(wj_str(cap))) < 0) goto out;
    const wj *win = wj_get(v, "window"), *path = wj_get(v, "path");
    if (win) {
        if (win->t != WJ_NUM || !(win->n >= 0 && win->n <= WSM_UI_MAX_WINDOW) || (double)(long)win->n != win->n) goto out;
        r->window = (long)win->n;
    }
    if (path) {
        if (path->t != WJ_ARR || path->count < 1 || path->count > WSM_UI_MAX_PATH) goto out;
        for (size_t i = 0; i < path->count; i++) {
            const wj *pt = path->items[i];
            if (pt->t != WJ_ARR || pt->count != 2 || pt->items[0]->t != WJ_NUM || pt->items[1]->t != WJ_NUM) goto out;
            r->path[i][0] = pt->items[0]->n;
            r->path[i][1] = pt->items[1]->n;
        }
        r->npath = (int)path->count;
    }
    const wj *t = wj_get(v, "target"), *x = wj_get(v, "x"), *y = wj_get(v, "y"), *text = wj_get(v, "text"), *keys = wj_get(v, "keys");
    if (t && copy_str(r->target, sizeof r->target, t)) goto out;
    if (x || y) {
        if (!x || !y || x->t != WJ_NUM || y->t != WJ_NUM) goto out;
        r->has_xy = 1;
        r->x = x->n;
        r->y = y->n;
    }
    if (keys && copy_str(r->keys, sizeof r->keys, keys)) goto out;
    if (text) {
        const char *s = wj_str(text);
        if (!s || text->len > WSM_UI_MAX_TEXT || strlen(s) != text->len) goto out;
        if (!(r->text = strdup(s))) goto out;
    }
    ok = req_valid(r) ? 0 : -1;
out:
    wj_free(v);
    if (ok) { wsm_ui_req_free(r); r->op = -1; }
    return ok;
}

static int set_err(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}

int wsm_ui_parse_args(int argc, const char *const *argv, wsm_ui_req *r, int *wants_stdin, int *out_mode,
                      char *out_file, size_t out_file_len, char *err, size_t errlen) {
    wsm_ui_req_init(r);
    *wants_stdin = 0;
    *out_mode = 0;
    if (out_file && out_file_len) out_file[0] = 0;
    if (argc < 1) return set_err(err, errlen, "usage: wsm_apps ui tree|click|type|key|screenshot|windows|drag|move|fps ...");
    r->op = wsm_ui_op_from_name(argv[0]);
    if (r->op < 0) return set_err(err, errlen, "unknown ui command (tree, click, type, key, screenshot, windows, drag, move, fps)");
    const char *positional = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *next = i + 1 < argc ? argv[i + 1] : NULL;
        char *end;
        if (!strcmp(a, "--app") && next) {
            if (!wsm_bundle_valid(next) || strlen(next) >= sizeof r->app) return set_err(err, errlen, "--app takes a bundle id");
            snprintf(r->app, sizeof r->app, "%s", next);
            i++;
        } else if (!strcmp(a, "--depth") && next && r->op == WSM_UI_TREE) {
            r->depth = (int)strtol(next, &end, 10);
            if (*end || end == next) return set_err(err, errlen, "--depth takes a number");
            i++;
        } else if (!strcmp(a, "--max") && next && (r->op == WSM_UI_TREE || r->op == WSM_UI_SHOT)) {
            long v = strtol(next, &end, 10);
            if (*end || end == next || v < 0 || v > 100000) return set_err(err, errlen, "--max takes a number");
            if (r->op == WSM_UI_TREE) r->max_nodes = (int)v; else r->max_px = (int)v;
            i++;
        } else if (!strcmp(a, "--id") && next && r->op == WSM_UI_CLICK) {
            if (!wsm_ui_target_valid(next)) return set_err(err, errlen, "--id takes an id from `ui tree`, like 0.2.5");
            snprintf(r->target, sizeof r->target, "%s", next);
            i++;
        } else if (((!strcmp(a, "--at") && (r->op == WSM_UI_CLICK || r->op == WSM_UI_DRAG)) || (!strcmp(a, "--to") && r->op == WSM_UI_MOVE)) && next) {
            double x = strtod(next, &end);
            if (end == next || *end != ',') return set_err(err, errlen, "--at takes X,Y");
            const char *ys = end + 1;
            double y = strtod(ys, &end);
            if (end == ys || *end) return set_err(err, errlen, "--at takes X,Y");
            if (r->op != WSM_UI_DRAG) {
                r->x = x;
                r->y = y;
                r->has_xy = 1;
            } else {
                if (r->npath >= WSM_UI_MAX_PATH) return set_err(err, errlen, "drag takes at most 16 points");
                r->path[r->npath][0] = x;
                r->path[r->npath][1] = y;
                r->npath++;
            }
            i++;
        } else if (!strcmp(a, "--ms") && next && (r->op == WSM_UI_DRAG || r->op == WSM_UI_FPS)) {
            long v = strtol(next, &end, 10);
            if (r->op == WSM_UI_FPS && (*end || end == next || v < WSM_UI_FPS_MIN_MS || v > WSM_UI_FPS_MAX_MS))
                return set_err(err, errlen, "fps --ms is 500..25000");
            if (r->op == WSM_UI_DRAG && (*end || end == next || v < 0 || v > WSM_UI_MAX_DRAG_MS)) return set_err(err, errlen, "--ms is 0..10000");
            r->ms = (int)v;
            i++;
        } else if (!strcmp(a, "--hz") && next && r->op == WSM_UI_DRAG) {
            long v = !strcmp(next, "display") ? WSM_MOTION_HZ_DISPLAY : strtol(next, &end, 10);
            if ((strcmp(next, "display") && (*end || end == next)) || v == 0 || v < -1 || v > WSM_MOTION_HZ_MAX || !wsm_motion_hz_valid((int)v))
                return set_err(err, errlen, "--hz is 10..480, or display");
            r->hz = (int)v;
            i++;
        } else if (!strcmp(a, "--ease") && next && r->op == WSM_UI_DRAG) {
            if ((r->ease = wsm_ease_from_name(next)) < 0) return set_err(err, errlen, "--ease is linear, in-out, out or fling");
            i++;
        } else if (!strcmp(a, "--capture") && next && r->op == WSM_UI_FPS) {
            if ((r->capture = wsm_capture_from_name(next)) < 0)
                return set_err(err, errlen, "--capture is auto, screencapturekit (sck), display-stream, window-server or window-poll");
            i++;
        } else if ((!strcmp(a, "--for") || !strcmp(a, "--pause")) && next && r->op == WSM_UI_DRAG) {
            const int is_for = !strcmp(a, "--for");
            long v = strtol(next, &end, 10);
            if (*end || end == next || v < 0 || v > (is_for ? WSM_UI_MAX_DRAG_MS : WSM_UI_MAX_PAUSE_MS))
                return set_err(err, errlen, is_for ? "--for is 0..10000 (ms)" : "--pause is 0..2000 (ms)");
            if (is_for) r->for_ms = (int)v; else r->pause_ms = (int)v;
            i++;
        } else if (!strcmp(a, "--bounce") && r->op == WSM_UI_DRAG) {
            r->bounce = 1;
        } else if (!strcmp(a, "--retry") && r->op == WSM_UI_DRAG) {
            r->retry = 1;
        } else if (!strcmp(a, "--window") && next && window_op(r->op)) {
            long long v = strtoll(next, &end, 10);
            if (*end || end == next || v < 1 || (double)v > WSM_UI_MAX_WINDOW) return set_err(err, errlen, "--window takes a window number (ui windows)");
            r->window = (long)v;
            i++;
        } else if (!strcmp(a, "--keycodes") && r->op == WSM_UI_TYPE) {
            r->keycodes = 1;
        } else if (!strcmp(a, "--right") && r->op == WSM_UI_CLICK) {
            r->right = 1;
        } else if (!strcmp(a, "--double") && r->op == WSM_UI_CLICK) {
            r->dbl = 1;
        } else if (!strcmp(a, "--stdin") && r->op == WSM_UI_TYPE) {
            *wants_stdin = 1;
        } else if (!strcmp(a, "--base64") && r->op == WSM_UI_SHOT) {
            *out_mode = 1;
        } else if (!strcmp(a, "--out") && next && r->op == WSM_UI_SHOT) {
            if (!out_file || strlen(next) >= out_file_len) return set_err(err, errlen, "--out: path too long");
            snprintf(out_file, out_file_len, "%s", next);
            *out_mode = 2;
            i++;
        } else if (a[0] != '-' && !positional && (r->op == WSM_UI_TYPE || r->op == WSM_UI_KEY)) {
            positional = a;
        } else {
            char m[200];
            snprintf(m, sizeof m, "unexpected argument: %.120s", a);
            return set_err(err, errlen, m);
        }
    }
    switch (r->op) {
        case WSM_UI_TREE:
            if (r->depth < 1 || r->depth > 30 || r->max_nodes < 1 || r->max_nodes > 3000) return set_err(err, errlen, "--depth is 1..30, --max 1..3000");
            break;
        case WSM_UI_CLICK:
            if (!r->target[0] == !r->has_xy) return set_err(err, errlen, "click takes --id ID or --at X,Y");
            if (r->has_xy && !(isfinite(r->x) && isfinite(r->y) && in_screen(r->x) && in_screen(r->y)))
                return set_err(err, errlen, "--at is off the screen");
            break;
        case WSM_UI_TYPE:
            if (!positional == !*wants_stdin) return set_err(err, errlen, "type takes TEXT or --stdin");
            if (positional) {
                if (strlen(positional) > WSM_UI_MAX_TEXT || !utf8_ok(positional, strlen(positional))) return set_err(err, errlen, "text is too long or not UTF-8");
                if (!(r->text = strdup(positional))) return set_err(err, errlen, "out of memory");
            }
            break;
        case WSM_UI_KEY: {
            uint16_t k;
            uint32_t f;
            if (!positional || strlen(positional) >= sizeof r->keys || wsm_key_parse(positional, &k, &f))
                return set_err(err, errlen, "key takes a combination like cmd+shift+t, return or f5");
            snprintf(r->keys, sizeof r->keys, "%s", positional);
            break;
        }
        case WSM_UI_SHOT:
            if (r->max_px < 200 || r->max_px > 4096) return set_err(err, errlen, "--max is 200..4096");
            break;
        case WSM_UI_WINDOWS:
            if (!r->app[0]) return set_err(err, errlen, "windows takes --app BUNDLE");
            break;
        case WSM_UI_DRAG:
            if (r->npath < 1) return set_err(err, errlen, "drag takes --at X,Y (one point: press and hold; more: a path)");
            for (int i = 0; i < r->npath; i++)
                if (!(isfinite(r->path[i][0]) && isfinite(r->path[i][1]) && in_screen(r->path[i][0]) && in_screen(r->path[i][1])))
                    return set_err(err, errlen, "--at is off the screen");
            if (r->retry && (r->npath != 1 || !r->window)) return set_err(err, errlen, "--retry is for a tap (one --at) in a --window");
            if (r->for_ms && (r->npath < 2 || r->retry || r->ms < 1)) return set_err(err, errlen, "--for repeats a stroke: two or more --at, and --ms");
            if (!r->for_ms && (r->bounce || r->pause_ms)) return set_err(err, errlen, "--bounce and --pause go with --for");
            break;
        case WSM_UI_MOVE:
            if (!r->app[0] || !r->window || !r->has_xy) return set_err(err, errlen, "move takes --app B --window N --to X,Y");
            if (!(isfinite(r->x) && isfinite(r->y) && in_screen(r->x) && in_screen(r->y))) return set_err(err, errlen, "--to is off any screen");
            break;
        case WSM_UI_FPS:
            if (!r->app[0] || !r->window) return set_err(err, errlen, "fps takes --app B --window N [--ms N] [--capture C]");
            if (!r->ms) r->ms = 5000;
            break;
    }
    if (r->window && !r->app[0]) return set_err(err, errlen, "--window needs --app");
    return 0;
}

// ------------------------------------------------------------------ the capturing process

int wsm_ui_proc_gui(const wsm_ui_proc *p) {
    // Both signs must say no: one wrong reading should not stop a capture that would work.
    const int no_access = !p->audit_ok || !(p->aflags & WSM_AU_GRAPHIC_ACCESS);
    return !(p->cg_session != 1 && no_access);
}

static const char *yes_no(int v) { return v < 0 ? "?" : v ? "yes" : "no"; }

void wsm_ui_proc_text(const wsm_ui_proc *p, char *out, size_t n) {
    if (!out || !n) return;
    char job[220], au[200], cg[120];
    if (!p->label[0]) snprintf(job, sizeof job, "not a launchd job");
    else if (p->gui_domain == 1) snprintf(job, sizeof job, "launchd job %s in gui/%d", p->label, p->uid);
    else if (p->gui_domain == 0) snprintf(job, sizeof job, "launchd job %s, but NOT the one in gui/%d", p->label, p->uid);
    else snprintf(job, sizeof job, "launchd job %s (domain unknown)", p->label);
    if (p->audit_ok)
        snprintf(au, sizeof au, "audit session %u (window server: %s, console: %s, remote: %s, tty: %s)", p->asid,
                 yes_no(!!(p->aflags & WSM_AU_GRAPHIC_ACCESS)), yes_no(!!(p->aflags & WSM_AU_CONSOLE_ACCESS)),
                 yes_no(!!(p->aflags & WSM_AU_REMOTE)), yes_no(!!(p->aflags & WSM_AU_TTY)));
    else snprintf(au, sizeof au, "audit session unknown");
    if (p->cg_session == 1) snprintf(cg, sizeof cg, "GUI session: on console %s, login done %s", yes_no(p->on_console), yes_no(p->login_done));
    else snprintf(cg, sizeof cg, "GUI session: none");
    snprintf(out, n, "pid %d (parent %d, uid %d), %s; %s; %s; Screen Recording: %s", p->pid, p->ppid, p->uid, job, au, cg,
             p->screen_capture < 0 ? "?" : p->screen_capture ? "allowed" : "not allowed");
}

static void put_tri(wsm_buf *b, const char *key, int v) {
    char t[80];
    snprintf(t, sizeof t, ",\"%s\":%s", key, v < 0 ? "null" : v ? "true" : "false");
    wsm_buf_puts(b, t);
}

void wsm_ui_proc_json(const wsm_ui_proc *p, wsm_buf *b) {
    char t[160];
    snprintf(t, sizeof t, ",\"capture_process\":{\"pid\":%d,\"ppid\":%d,\"uid\":%d", p->pid, p->ppid, p->uid);
    wsm_buf_puts(b, t);
    if (p->label[0]) wsm_buf_json_kv(b, 1, "launchd_job", p->label);
    else wsm_buf_puts(b, ",\"launchd_job\":null");
    put_tri(b, "gui_domain", p->gui_domain);
    if (p->audit_ok) {
        snprintf(t, sizeof t, ",\"audit_session\":%u,\"audit_flags\":%llu", p->asid, p->aflags);
        wsm_buf_puts(b, t);
    }
    put_tri(b, "window_server_access", p->audit_ok ? !!(p->aflags & WSM_AU_GRAPHIC_ACCESS) : -1);
    put_tri(b, "gui_session", p->cg_session);
    put_tri(b, "on_console", p->on_console);
    put_tri(b, "screen_recording", p->screen_capture);
    put_tri(b, "can_capture", wsm_ui_proc_gui(p));
    wsm_buf_puts(b, "}");
}

int wsm_ui_launchctl_pid(const char *text) {
    if (!text) return 0;
    for (const char *s = text; (s = strstr(s, "pid = ")) != NULL; s++) {
        if (s != text && s[-1] != '\t' && s[-1] != ' ' && s[-1] != '\n') continue;   // not "ppid = " or "lastpid"
        char *end;
        long v = strtol(s + 6, &end, 10);
        if (end != s + 6 && (*end == '\n' || *end == 0 || *end == '\r') && v > 0 && v < 1000000000) return (int)v;
    }
    return 0;
}

// ------------------------------------------------------------------ the spool

static int ui_dir(char *out, size_t n, const char *support) {
    return snprintf(out, n, "%s/ui", support) >= (int)n ? -1 : 0;
}
static int ui_file(char *out, size_t n, const char *support, const char *id, const char *ext) {
    if (!wsm_id_valid(id)) return -1;
    return snprintf(out, n, "%s/ui/%s.%s", support, id, ext) >= (int)n ? -1 : 0;
}
static int mkdir_p(const char *path) {
    char tmp[1100];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}
static int write_atomic(const char *path, const char *data, size_t len) {
    char tmp[1300];
    if (snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof tmp) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}
static char *read_small(const char *path, size_t max, size_t *len) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > max) { close(fd); return NULL; }
    char *p = (char *)malloc((size_t)st.st_size + 1);
    size_t off = 0;
    while (p && off < (size_t)st.st_size) {
        ssize_t r = read(fd, p + off, (size_t)st.st_size - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    if (!p) return NULL;
    p[off] = 0;
    *len = off;
    return p;
}

int wsm_ui_put(const char *support, const wsm_ui_req *r) {
    char dir[1100], path[1300];
    char *json = wsm_ui_req_json(r);
    if (!json) return -1;
    int rc = -1;
    if (!ui_dir(dir, sizeof dir, support) && !mkdir_p(dir) && !ui_file(path, sizeof path, support, r->id, "req"))
        rc = write_atomic(path, json, strlen(json));
    free(json);
    return rc;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int wsm_ui_take(const char *support, int64_t now_ms, wsm_ui_req *r) {
    char dir[1100];
    wsm_ui_req_init(r);
    if (ui_dir(dir, sizeof dir, support)) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    char **names = NULL;
    size_t k = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) && k < 4096) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.' || l < 5 || strcmp(e->d_name + l - 4, ".req") != 0) continue;
        if (k == cap) {
            cap = cap ? cap * 2 : 8;
            char **v = (char **)realloc(names, cap * sizeof *v);
            if (!v) break;
            names = v;
        }
        if (!(names[k] = strdup(e->d_name))) break;
        k++;
    }
    closedir(d);
    // Oldest first by the time the client wrote it (the file's mtime), then by name.
    int64_t best_t = 0;
    int got = 0;
    if (k) qsort(names, k, sizeof *names, cmp_str);
    for (size_t i = 0; i < k; i++) {
        char p[1400];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (lstat(p, &st) != 0) continue;
        int64_t t = (int64_t)st.st_mtime * 1000;
        if (!S_ISREG(st.st_mode) || now_ms - t > WSM_UI_TTL_MS) { unlink(p); continue; }
        if (got && t >= best_t) continue;
        size_t len = 0;
        char *body = read_small(p, WSM_UI_MAX_REQ, &len);
        wsm_ui_req cand;
        int ok = body && wsm_ui_req_parse(body, len, &cand) == 0;
        free(body);
        // The file name must be the id inside: a request can't answer under another one's name.
        if (ok && (strlen(names[i]) != strlen(cand.id) + 4 || strncmp(names[i], cand.id, strlen(cand.id)) != 0)) { wsm_ui_req_free(&cand); ok = 0; }
        if (!ok) { unlink(p); continue; }
        if (got) wsm_ui_req_free(r);
        *r = cand;
        best_t = t;
        got = 1;
    }
    for (size_t i = 0; i < k; i++) free(names[i]);
    free(names);
    if (got) {
        char p[1300];
        if (!ui_file(p, sizeof p, support, r->id, "req")) unlink(p);
    }
    return got;
}

int wsm_ui_respond(const char *support, const char *id, const char *json, size_t len) {
    char path[1300];
    if (!json || len > WSM_UI_MAX_RESP || ui_file(path, sizeof path, support, id, "resp")) return -1;
    return write_atomic(path, json, len);
}

int wsm_ui_respond_error(const char *support, const char *id, int code, const char *message) {
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"ok\":false");
    wsm_buf_json_kv(&b, 1, "error", message ? message : "failed");
    char t[40];
    snprintf(t, sizeof t, ",\"code\":%d}", code);
    wsm_buf_puts(&b, t);
    int rc = b.oom ? -1 : wsm_ui_respond(support, id, b.p, b.len);
    wsm_buf_free(&b);
    return rc;
}

int wsm_ui_poll(const char *support, const char *id, char **out, size_t *len) {
    char path[1300];
    *out = NULL;
    *len = 0;
    if (ui_file(path, sizeof path, support, id, "resp")) return -1;
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    char *body = read_small(path, WSM_UI_MAX_RESP, len);
    unlink(path);
    if (!ui_file(path, sizeof path, support, id, "started")) unlink(path);
    if (!body) return -1;
    *out = body;
    return 1;
}

void wsm_ui_cancel(const char *support, const char *id) {
    char path[1300];
    if (!ui_file(path, sizeof path, support, id, "req")) unlink(path);
    if (!ui_file(path, sizeof path, support, id, "resp")) unlink(path);
    if (!ui_file(path, sizeof path, support, id, "png")) unlink(path);
    if (!ui_file(path, sizeof path, support, id, "started")) unlink(path);
}

int wsm_ui_mark_started(const char *support, const char *id) {
    char path[1300];
    if (ui_file(path, sizeof path, support, id, "started")) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    return close(fd);
}

int wsm_ui_started(const char *support, const char *id) {
    char path[1300];
    struct stat st;
    return !ui_file(path, sizeof path, support, id, "started") && lstat(path, &st) == 0;
}

void wsm_ui_new_id(char *out, size_t n, int64_t now_ms) {
    static unsigned seq;
    snprintf(out, n, "%lld-%ld-%u", (long long)now_ms, (long)getpid(), (unsigned)(++seq * 7919u + (unsigned)(now_ms % 1000)) % 100000u);
}

int wsm_ui_start(const char *support, wsm_ui_req *r, char *err, size_t errlen) {
    int64_t now = wsm_now_ms(), age = wsm_apps_agent_age_ms(support, now);
    if (age < 0 || age > 15000) {
        set_err(err, errlen, "WSM's helper is not running in the Mac session (is someone logged in? `wsmg agents enable apps`)");
        return WSM_UI_EXIT_NOAGENT;
    }
    wsm_ui_new_id(r->id, sizeof r->id, now);
    if (wsm_ui_put(support, r)) { set_err(err, errlen, "could not write the request"); return WSM_UI_EXIT_FAIL; }
    return 0;
}

int wsm_ui_call(const char *support, wsm_ui_req *r, int timeout_ms, char **out, size_t *len, char *err, size_t errlen) {
    *out = NULL;
    *len = 0;
    int rc = wsm_ui_start(support, r, err, errlen);
    if (rc) return rc;
    // The agent drops requests after WSM_UI_TTL_MS: waiting longer is pointless.
    if (timeout_ms <= 0 || timeout_ms > WSM_UI_TTL_MS) timeout_ms = (int)WSM_UI_TTL_MS;
    for (int waited = 0; waited <= timeout_ms; waited += 50) {
        int got = wsm_ui_poll(support, r->id, out, len);
        if (got == 1) return 0;
        if (got < 0) break;
        usleep(50000);
    }
    wsm_ui_cancel(support, r->id);
    set_err(err, errlen, "WSM's helper did not answer");
    return WSM_UI_EXIT_NOAGENT;
}

int wsm_ui_png_path(char *out, size_t outlen, const char *support, const char *id) {
    return ui_file(out, outlen, support, id, "png");
}

int wsm_ui_prune(const char *support, int64_t now_ms, int64_t max_age_ms) {
    char dir[1100];
    if (ui_dir(dir, sizeof dir, support)) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        int png = l > 4 && !strcmp(e->d_name + l - 4, ".png");
        int resp = l > 5 && !strcmp(e->d_name + l - 5, ".resp");
        int started = l > 8 && !strcmp(e->d_name + l - 8, ".started");
        int tmp = strstr(e->d_name, ".tmp.") != NULL;
        if (e->d_name[0] == '.' || !(png || resp || started || tmp)) continue;
        char p[1400];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) == 0 && now_ms - (int64_t)st.st_mtime * 1000 > max_age_ms && unlink(p) == 0) n++;
    }
    closedir(d);
    return n;
}

// ------------------------------------------------------------------ keys

static const struct { const char *name; uint16_t code; } kKeys[] = {
    {"a", 0}, {"s", 1}, {"d", 2}, {"f", 3}, {"h", 4}, {"g", 5}, {"z", 6}, {"x", 7}, {"c", 8}, {"v", 9},
    {"b", 11}, {"q", 12}, {"w", 13}, {"e", 14}, {"r", 15}, {"y", 16}, {"t", 17}, {"1", 18}, {"2", 19},
    {"3", 20}, {"4", 21}, {"6", 22}, {"5", 23}, {"equal", 24}, {"9", 25}, {"7", 26}, {"minus", 27},
    {"-", 27}, {"8", 28}, {"0", 29}, {"rightbracket", 30}, {"o", 31}, {"u", 32}, {"leftbracket", 33},
    {"i", 34}, {"p", 35}, {"return", 36}, {"enter", 36}, {"l", 37}, {"j", 38}, {"quote", 39}, {"k", 40},
    {"semicolon", 41}, {"backslash", 42}, {"comma", 43}, {"slash", 44}, {"n", 45}, {"m", 46},
    {"period", 47}, {"tab", 48}, {"space", 49}, {"grave", 50}, {"delete", 51}, {"backspace", 51},
    {"escape", 53}, {"esc", 53}, {"f5", 96}, {"f6", 97}, {"f7", 98}, {"f3", 99}, {"f8", 100},
    {"f9", 101}, {"f11", 103}, {"f10", 109}, {"f12", 111}, {"home", 115}, {"pageup", 116},
    {"forwarddelete", 117}, {"f4", 118}, {"end", 119}, {"f2", 120}, {"pagedown", 121}, {"f1", 122},
    {"left", 123}, {"right", 124}, {"down", 125}, {"up", 126},
};
static const struct { const char *name; uint32_t flag; } kMods[] = {
    {"cmd", WSM_MOD_CMD}, {"command", WSM_MOD_CMD}, {"shift", WSM_MOD_SHIFT}, {"opt", WSM_MOD_OPT},
    {"option", WSM_MOD_OPT}, {"alt", WSM_MOD_OPT}, {"ctrl", WSM_MOD_CTRL}, {"control", WSM_MOD_CTRL},
    {"fn", WSM_MOD_FN},
};

int wsm_key_parse(const char *combo, uint16_t *keycode, uint32_t *flags) {
    size_t n = combo ? strlen(combo) : 0;
    if (n == 0 || n > 64) return -1;
    char buf[65];
    memcpy(buf, combo, n + 1);
    for (size_t i = 0; i < n; i++) buf[i] = (char)tolower((unsigned char)buf[i]);
    uint32_t f = 0;
    int have_key = 0;
    uint16_t code = 0;
    // Split on '+', but a trailing "+-" or a lone "-" is the minus key.
    char *p = buf;
    while (*p) {
        char *plus = strchr(p, '+');
        if (plus == p) return -1;   // "+" alone or "cmd++"
        if (plus) *plus = 0;
        int found = 0;
        for (size_t i = 0; i < sizeof kMods / sizeof kMods[0]; i++)
            if (!strcmp(p, kMods[i].name)) {
                if (f & kMods[i].flag) return -1;
                f |= kMods[i].flag;
                found = 1;
                break;
            }
        if (!found) {
            if (have_key) return -1;
            for (size_t i = 0; i < sizeof kKeys / sizeof kKeys[0]; i++)
                if (!strcmp(p, kKeys[i].name)) { code = kKeys[i].code; found = have_key = 1; break; }
            if (!found) return -1;
        }
        if (!plus) break;
        p = plus + 1;
        if (!*p) return -1;   // "cmd+"
    }
    if (!have_key) return -1;
    *keycode = code;
    *flags = f;
    return 0;
}

int wsm_char_key(unsigned ch, uint16_t *keycode, uint32_t *flags) {
    // US ANSI: the unshifted character of each key, then the shifted one.
    static const struct { char plain, shifted; uint16_t code; } kChars[] = {
        {'1', '!', 18}, {'2', '@', 19}, {'3', '#', 20}, {'4', '$', 21}, {'5', '%', 23}, {'6', '^', 22},
        {'7', '&', 26}, {'8', '*', 28}, {'9', '(', 25}, {'0', ')', 29}, {'-', '_', 27}, {'=', '+', 24},
        {'[', '{', 33}, {']', '}', 30}, {'\\', '|', 42}, {';', ':', 41}, {'\'', '"', 39}, {',', '<', 43},
        {'.', '>', 47}, {'/', '?', 44}, {'`', '~', 50}, {' ', 0, 49}, {'\n', 0, 36}, {'\r', 0, 36}, {'\t', 0, 48},
    };
    if (ch >= 'a' && ch <= 'z') {
        char name[2] = {(char)ch, 0};
        uint32_t f;
        if (wsm_key_parse(name, keycode, &f)) return -1;
        *flags = 0;
        return 0;
    }
    if (ch >= 'A' && ch <= 'Z') {
        if (wsm_char_key(ch - 'A' + 'a', keycode, flags)) return -1;
        *flags = WSM_MOD_SHIFT;
        return 0;
    }
    for (size_t i = 0; i < sizeof kChars / sizeof kChars[0]; i++) {
        if ((unsigned char)kChars[i].plain == ch) { *keycode = kChars[i].code; *flags = 0; return 0; }
        if (kChars[i].shifted && (unsigned char)kChars[i].shifted == ch) { *keycode = kChars[i].code; *flags = WSM_MOD_SHIFT; return 0; }
    }
    return -1;
}

// ------------------------------------------------------------------ the tree

static void kv_cut(wsm_buf *b, const char *key, const char *v) {
    if (!v || !*v) return;
    size_t n = strlen(v);
    if (n > 300) {   // cut at a character boundary
        n = 300;
        while (n > 0 && ((unsigned char)v[n] & 0xC0) == 0x80) n--;
    }
    wsm_buf_puts(b, ",\"");
    wsm_buf_puts(b, key);
    wsm_buf_puts(b, "\":");
    wsm_buf_json_string(b, v, n);
}

static void node_json(wsm_buf *b, const wsm_ui_node *nd, const char *parent_id, int level, int depth, int *budget, int *count, int *cut) {
    char id[160];
    if (parent_id[0]) snprintf(id, sizeof id, "%s.%d", parent_id, nd->index);
    else snprintf(id, sizeof id, "%d", nd->index);
    (*budget)--;
    (*count)++;
    wsm_buf_puts(b, "{");
    wsm_buf_json_kv(b, 0, "id", id);
    kv_cut(b, "role", nd->role);
    kv_cut(b, "subrole", nd->subrole);
    kv_cut(b, "title", nd->title);
    kv_cut(b, "value", nd->value);
    kv_cut(b, "desc", nd->desc);
    kv_cut(b, "ident", nd->ident);
    if (nd->has_frame && isfinite(nd->x) && isfinite(nd->y) && isfinite(nd->w) && isfinite(nd->h)) {
        char t[160];
        snprintf(t, sizeof t, ",\"frame\":[%.0f,%.0f,%.0f,%.0f]", nd->x, nd->y, nd->w, nd->h);
        wsm_buf_puts(b, t);
    }
    if (!nd->enabled) wsm_buf_puts(b, ",\"enabled\":false");
    if (nd->focused) wsm_buf_puts(b, ",\"focused\":true");
    if (nd->n) {
        if (level + 1 >= depth || *budget <= 0 || !nd->kids || strlen(id) > 120) {   // no kids: not looked into
            *cut = 1;
            char t[64];
            snprintf(t, sizeof t, ",\"more\":%zu", nd->n);
            wsm_buf_puts(b, t);
        } else {
            wsm_buf_puts(b, ",\"children\":[");
            size_t i = 0;
            for (; i < nd->n && *budget > 0; i++) {
                if (i) wsm_buf_puts(b, ",");
                node_json(b, &nd->kids[i], id, level + 1, depth, budget, count, cut);
            }
            wsm_buf_puts(b, "]");
            if (i < nd->n) *cut = 1;
        }
    }
    wsm_buf_puts(b, "}");
}

char *wsm_ui_tree_json(const char *app, long pid, const wsm_ui_node *top, size_t n, int depth, int max_nodes) {
    wsm_buf b, t;
    wsm_buf_init(&b);
    wsm_buf_init(&t);
    int budget = max_nodes, count = 0, cut = 0;
    size_t i = 0;
    for (; i < n && budget > 0; i++) {
        if (i) wsm_buf_puts(&t, ",");
        node_json(&t, &top[i], "", 0, depth, &budget, &count, &cut);
    }
    if (i < n) cut = 1;
    wsm_buf_puts(&b, "{");
    wsm_buf_json_kv(&b, 0, "app", app ? app : "");
    char h[120];
    snprintf(h, sizeof h, ",\"pid\":%ld,\"nodes\":%d,\"truncated\":%s,\"tree\":[", pid, count, cut ? "true" : "false");
    wsm_buf_puts(&b, h);
    if (t.p) wsm_buf_append(&b, t.p, t.len);
    wsm_buf_puts(&b, "]}");
    int oom = b.oom || t.oom;
    wsm_buf_free(&t);
    if (oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}
