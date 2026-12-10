/*
 * macfsd_core.c - the portable part of wsm-macfsd (see macfsd.h): plan, status text, config peek, change-feed
 * translation. No macOS API here, so src/wsm-macfs/tests/test_macfsd_core.cpp runs it on Linux.
 */
#include "macfsd.h"
#include "wsm_rev_ring.h"

#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ---- logging ------------------------------------------------------------------------------------------------------- */
void macfsd_log(const char *fmt, ...)
{
    char ts[32], line[1024];
    struct timeval tv;
    struct tm tm;
    va_list ap;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s.%03d wsm-macfsd: %s\n", ts, (int)(tv.tv_usec / 1000), line);
    fflush(stderr);
}

/* ---- users ---------------------------------------------------------------------------------------------------------- */
static int all_digits(const char *s)
{
    if (!*s) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

int macfsd_user_lookup(const char *spec, struct macfsd_user *out)
{
    struct passwd pw, *res = NULL;
    char buf[4096];
    memset(out, 0, sizeof(*out));
    if (!spec || !*spec) return -1;
    if (all_digits(spec)) {
        unsigned long v;
        errno = 0;
        v = strtoul(spec, NULL, 10);
        if (errno || v > 0xFFFFFFFEul) return -1;
        if (getpwuid_r((uid_t)v, &pw, buf, sizeof(buf), &res) != 0 || !res) return -1;
    } else {
        if (getpwnam_r(spec, &pw, buf, sizeof(buf), &res) != 0 || !res) return -1;
    }
    if (!pw.pw_dir || pw.pw_dir[0] != '/' || strlen(pw.pw_dir) >= sizeof(out->home)) return -1;
    out->known = 1;
    out->uid = (uint32_t)pw.pw_uid;
    out->gid = (uint32_t)pw.pw_gid;
    snprintf(out->home, sizeof(out->home), "%s", pw.pw_dir);
    return 0;
}

/* ---- plan ----------------------------------------------------------------------------------------------------------- */
int macfsd_make_plan(const char *cfg, int console_known, uint32_t console_uid, struct macfsd_plan *out,
                     char *err, size_t ecap)
{
    struct macfs_export scratch[MACFS_MAX_EXPORTS];          /* first pass only checks syntax and reads user= */
    char user[256], *u;
    int n;
    memset(out, 0, sizeof(*out));
    if (err && ecap) err[0] = 0;
    if (!cfg) cfg = "";
    if (macfs_parse_config(cfg, NULL, scratch, MACFS_MAX_EXPORTS, user, sizeof(user), err, ecap) < 0) return -1;
    u = user;
    while (*u == ' ' || *u == '\t') u++;

    if (*u) {
        if (macfsd_user_lookup(u, &out->user) != 0) {
            if (err) snprintf(err, ecap, "user=%.64s: no such user on this Mac", u);
            memset(&out->user, 0, sizeof(out->user));
            return -1;
        }
        if (out->user.uid == 0) {
            if (err) snprintf(err, ecap, "user= must not be root");
            memset(&out->user, 0, sizeof(out->user));
            return -1;
        }
    } else if (console_known && console_uid != 0) {
        char num[16];
        snprintf(num, sizeof(num), "%u", console_uid);
        if (macfsd_user_lookup(num, &out->user) != 0 || out->user.uid == 0) memset(&out->user, 0, sizeof(out->user));
    }

    if (!out->user.known) {
        /* nobody to act for: the Mac disk, read-only, as "nobody" */
        out->user.uid = out->user.gid = MACFSD_NOBODY;
        snprintf(out->ex[0].name, sizeof(out->ex[0].name), "Macintosh HD");
        snprintf(out->ex[0].path, sizeof(out->ex[0].path), "/");
        out->ex[0].read_only = 1;
        out->nex = 1;
        return 0;
    }
    n = macfs_parse_config(cfg, out->user.home, out->ex, MACFS_MAX_EXPORTS, user, sizeof(user), err, ecap);
    if (n < 0) return -1;
    out->nex = n;
    return 0;
}

int macfsd_plan_same_user(const struct macfsd_plan *a, const struct macfsd_plan *b)
{
    return a->user.known == b->user.known && a->user.uid == b->user.uid && a->user.gid == b->user.gid;
}

int macfsd_plan_same_exports(const struct macfsd_plan *a, const struct macfsd_plan *b)
{
    int i;
    if (a->nex != b->nex) return 0;
    for (i = 0; i < a->nex; i++) {
        if (strcmp(a->ex[i].name, b->ex[i].name) != 0 || strcmp(a->ex[i].path, b->ex[i].path) != 0 ||
            (a->ex[i].read_only != 0) != (b->ex[i].read_only != 0))
            return 0;
    }
    return 1;
}

/* ---- status text ---------------------------------------------------------------------------------------------------- */
static void append(char *buf, size_t cap, const char *s)
{
    size_t l = strnlen(buf, cap);
    if (l + 1 >= cap) return;
    snprintf(buf + l, cap - l, "%s", s);
}

void macfsd_format_info(char *buf, size_t cap, const struct macfsd_plan *p, const char *cache_mode)
{
    int i;
    if (!cap) return;
    snprintf(buf, cap, "wsm-macfsd %s; exports ", MACFSD_VERSION);
    if (!p || p->nex == 0) append(buf, cap, "none");
    for (i = 0; p && i < p->nex; i++) {
        if (i) append(buf, cap, ", ");
        append(buf, cap, p->ex[i].name);
        if (p->ex[i].read_only) append(buf, cap, " (read-only)");
    }
    append(buf, cap, "; cache ");
    append(buf, cap, cache_mode && *cache_mode ? cache_mode : "unknown");
}

uint32_t macfsd_compose_status(int serving, int need_fda, int no_user, const char *cfg_err, char *msg, size_t cap)
{
    uint32_t st = 0;
    if (cap) msg[0] = 0;
    if (serving) st |= WSMFS_REV_GS_SERVING;
    if (no_user) st |= WSMFS_REV_GS_NO_USER;
    if (need_fda) {
        st |= WSMFS_REV_GS_NEED_FDA;
        append(msg, cap, MACFSD_FDA_MSG);
    }
    if (cfg_err && *cfg_err) {
        char t[300];
        st |= WSMFS_REV_GS_CONFIG_BAD;
        snprintf(t, sizeof(t), "%sThe Mac rejected the Mac files settings (%.200s); it keeps the previous ones.",
                 cap && msg[0] ? " " : "", cfg_err);
        append(msg, cap, t);
    }
    return st;
}

/* ---- config peek (mirrors macfs_guest_take_config) ---------------------------------------------------------------- */
int macfsd_peek_config(void *base, uint32_t *gen, char *buf, size_t cap)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t cg = wsmr_ld32(&h->config_gen), again;
    size_t n;
    int tries = 0;
    if (cg == *gen || cap == 0) return 0;
    do {
        if (++tries > 100) return 0;      /* the host keeps rewriting it: try again on the next tick */
        cg = wsmr_ld32(&h->config_gen);
        n = 0;
        while (n + 1 < cap && n < WSMFS_REV_CONFIG_MAX && h->config[n]) { buf[n] = h->config[n]; n++; }
        buf[n] = 0;
        wsmr_fence();
        again = wsmr_ld32(&h->config_gen);
    } while (again != cg);
    *gen = cg;
    return 1;
}

/* ---- change feed ---------------------------------------------------------------------------------------------------- */
static int is_under(const char *p, const char *root)
{
    size_t rl = strlen(root);
    if (rl == 1 && root[0] == '/') return p[0] == '/';
    return strncmp(p, root, rl) == 0 && (p[rl] == 0 || p[rl] == '/');
}

void macfsd_watchset_build(struct macfsd_watchset *ws, const struct macfs_export *ex, int n)
{
    int i;
    memset(ws, 0, sizeof(*ws));
    for (i = 0; i < n && i < MACFS_MAX_EXPORTS; i++) {
        char rb[PATH_MAX];
        size_t l;
        snprintf(ws->path[i], sizeof(ws->path[i]), "%s", ex[i].path);
        l = strlen(ws->path[i]);
        while (l > 1 && ws->path[i][l - 1] == '/') ws->path[i][--l] = 0;
        if (realpath(ws->path[i], rb) && (l = strlen(rb)) < sizeof(ws->real[i])) memcpy(ws->real[i], rb, l + 1);
        else memcpy(ws->real[i], ws->path[i], sizeof(ws->real[i]));
    }
    ws->n = i;
}

int macfsd_watch_roots(const struct macfsd_watchset *ws, const char **roots, int max)
{
    int i, j, n = 0;
    for (i = 0; i < ws->n && n < max; i++) {
        const char *r = ws->real[i];
        int covered = 0;
        if (r[0] != '/') continue;
        for (j = 0; j < ws->n && !covered; j++) {
            const char *o = ws->real[j];
            if (j == i || o[0] != '/') continue;
            if (strcmp(o, r) == 0) covered = j < i;             /* the same root twice: keep the first */
            else if (is_under(r, o)) covered = 1;              /* below another root */
        }
        if (!covered) roots[n++] = r;
    }
    return n;
}

struct tr {
    struct macfs_server *srv;
    const struct macfsd_watchset *ws;
    macfsd_post_fn post;
    void *ctx;
    size_t posted;
    int nex;
    uint32_t last_kind;
    char last[WSMFS_REV_EV_PATH_MAX + 1];
};

static void post_one(struct tr *t, uint32_t kind, const char *path, size_t len, uint32_t raw)
{
    if (kind == t->last_kind && strlen(t->last) == len && memcmp(t->last, path, len) == 0) return;   /* repeat */
    t->last_kind = kind;
    memcpy(t->last, path, len);
    t->last[len] = 0;
    t->post(t->ctx, kind, path, len, raw);
    t->posted++;
}

static void post_abs(struct tr *t, const char *p, uint32_t kind, uint32_t raw)
{
    int e;
    for (e = 0; e < t->nex; e++) {
        const char *real = t->ws->real[e], *base = t->ws->path[e], *rest;
        char abs[2048], out[4096];
        size_t rl, bl;
        int len;
        uint32_t k = kind;
        if (!is_under(p, real)) continue;
        rl = strlen(real);
        if (rl == 1) rl = 0;                         /* root "/": the whole path is the rest */
        rest = p + rl;                               /* "" or "/..." */
        bl = strlen(base);
        if (bl == 1) bl = 0;
        if (bl + strlen(rest) + 1 > sizeof(abs)) continue;
        memcpy(abs, base, bl);
        snprintf(abs + bl, sizeof(abs) - bl, "%s", rest);
        if (!abs[0]) snprintf(abs, sizeof(abs), "/");
        len = macfs_server_client_path(t->srv, e, abs, out, sizeof(out));
        if (len < 0) continue;
        if ((size_t)len > WSMFS_REV_EV_PATH_MAX) {
            /* too long for an event: invalidate the deepest ancestor that fits */
            int cut = WSMFS_REV_EV_PATH_MAX;
            while (cut > 0 && out[cut] != '/') cut--;
            if (cut <= 0) continue;
            len = cut;
            out[len] = 0;
            k = WSMFS_REV_EV_SUBTREE;
        }
        post_one(t, k, out, (size_t)len, raw);
    }
}

size_t macfsd_translate_events(struct macfs_server *srv, const struct macfsd_watchset *ws, size_t n,
                               const char *const *paths, const uint32_t *evf, const uint32_t *raw,
                               macfsd_post_fn post, void *ctx)
{
    static const char data_prefix[] = "/System/Volumes/Data";
    struct tr t;
    const char *prev = NULL;
    uint32_t prev_kind = 0;
    size_t i;
    if (!srv || !ws || !post || n == 0) return 0;
    if (n > MACFSD_COALESCE_MAX || !paths || !evf) {
        post(ctx, WSMFS_REV_EV_ALL, "", 0, 0);
        return 1;
    }
    for (i = 0; i < n; i++) {
        if (evf[i] & (MACFSD_EVF_DROPPED | MACFSD_EVF_ROOT)) {
            post(ctx, WSMFS_REV_EV_ALL, "", 0, raw ? raw[i] : 0);
            return 1;
        }
    }
    memset(&t, 0, sizeof(t));
    t.srv = srv;
    t.ws = ws;
    t.post = post;
    t.ctx = ctx;
    t.nex = macfs_server_export_count(srv);
    if (t.nex > ws->n) t.nex = ws->n;
    for (i = 0; i < n; i++) {
        const char *p = paths[i];
        uint32_t kind, r = raw ? raw[i] : 0;
        if ((evf[i] & MACFSD_EVF_IGNORE) || !p || p[0] != '/') continue;
        kind = (evf[i] & (MACFSD_EVF_SUBTREE | MACFSD_EVF_MOUNT)) ? WSMFS_REV_EV_SUBTREE : WSMFS_REV_EV_CHANGED;
        if (prev && prev_kind == kind && strcmp(prev, p) == 0) continue;   /* FSEvents often repeats a path */
        prev = p;
        prev_kind = kind;
        post_abs(&t, p, kind, r);
        /* the Data volume seen through its own mount point: also under the firmlinked path ("/Users/...") */
        if (strncmp(p, data_prefix, sizeof(data_prefix) - 1) == 0 && p[sizeof(data_prefix) - 1] == '/')
            post_abs(&t, p + sizeof(data_prefix) - 1, kind, r);
    }
    return t.posted;
}
