#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "wsm_link.h"
#include "../common/wsm_json.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }
static int is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_digit(char c) { return c >= '0' && c <= '9'; }

static int ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) if (lower(*a) != lower(*b)) return 0;
    return *a == *b;
}

static void copy(char *dst, size_t n, const char *src) {
    if (!n) return;
    size_t k = strlen(src);
    if (k >= n) k = n - 1;
    memcpy(dst, src, k);
    dst[k] = 0;
}

static void warn(wl_config *c, const char *fmt, ...) {
    size_t used = strlen(c->warnings);
    if (used + 2 >= sizeof c->warnings) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->warnings + used, sizeof c->warnings - used, fmt, ap);
    va_end(ap);
    used = strlen(c->warnings);
    if (used + 2 < sizeof c->warnings) { c->warnings[used] = ';'; c->warnings[used + 1] = ' '; c->warnings[used + 2] = 0; }
}

// ---------------------------------------------------------------------------------------------
// URLs

int wl_url_clean(const char *url) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)url; *p; p++, n++) {
        if (*p < 0x21 || *p > 0x7e) return 0;
        if (n >= WL_MAX_URL) return 0;
    }
    return n > 0;
}

// Length of the scheme (without ':'), or 0 if url does not start with a valid one.
static size_t scheme_len(const char *url) {
    if (!is_alpha(url[0])) return 0;
    size_t i = 1;
    while (is_alpha(url[i]) || is_digit(url[i]) || url[i] == '+' || url[i] == '-' || url[i] == '.') i++;
    if (url[i] != ':' || i >= WL_SCHEME_LEN) return 0;
    return i;
}

// Host span inside url (after "scheme://" and any userinfo, before port/path). *len = 0 if none.
static void host_span(const char *url, size_t slen, size_t *start, size_t *len) {
    *start = *len = 0;
    const char *a = url + slen + 1;
    if (a[0] != '/' || a[1] != '/') return;
    a += 2;
    size_t alen = strcspn(a, "/?#");
    const char *at = NULL;
    for (size_t i = 0; i < alen; i++) if (a[i] == '@') at = a + i;
    const char *h = at ? at + 1 : a;
    size_t rest = alen - (size_t)(h - a);
    size_t hl;
    if (rest && h[0] == '[') {
        const char *close = memchr(h, ']', rest);
        hl = close ? (size_t)(close - h) + 1 : rest;
    } else {
        hl = 0;
        while (hl < rest && h[hl] != ':') hl++;
    }
    *start = (size_t)(h - url);
    *len = hl;
}

int wl_url_parse(const char *url, wl_url *out) {
    memset(out, 0, sizeof *out);
    size_t s = scheme_len(url);
    if (!s) return -1;
    for (size_t i = 0; i < s; i++) out->scheme[i] = lower(url[i]);
    size_t hs, hl;
    host_span(url, s, &hs, &hl);
    const char *h = url + hs;
    if (hl >= 2 && h[0] == '[') { h++; hl -= 2; }      // [v6] -> v6
    if (hl >= sizeof out->host) return -1;
    for (size_t i = 0; i < hl; i++) out->host[i] = lower(h[i]);
    return 0;
}

// The URL with scheme and host lower-cased; strip = remove one trailing '/'.
static int normalize(const char *url, char *out, size_t outlen, int strip) {
    size_t n = strlen(url);
    if (n + 1 > outlen) return -1;
    memcpy(out, url, n + 1);
    size_t s = scheme_len(url);
    if (!s) return -1;
    for (size_t i = 0; i < s; i++) out[i] = lower(out[i]);
    size_t hs, hl;
    host_span(url, s, &hs, &hl);
    for (size_t i = hs; i < hs + hl; i++) out[i] = lower(out[i]);
    if (strip && n > 0 && out[n - 1] == '/') out[n - 1] = 0;
    return 0;
}

int wl_loop_key(const char *url, char *out, size_t outlen) { return normalize(url, out, outlen, 1); }

int wl_openurl_allowed(const char *url) {
    static const char *const ok[] = { "http", "https", "mailto", "tel", "itms-apps", "itms-beta",
                                      "macappstore", "x-apple.systempreferences" };
    wl_url u;
    if (!wl_url_clean(url) || wl_url_parse(url, &u)) return 0;
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) if (!strcmp(u.scheme, ok[i])) return 1;
    return 0;
}

int wl_bundle_valid(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= WL_BUNDLE_LEN || s[0] == '.') return 0;
    for (size_t i = 0; i < n; i++)
        if (!(is_alpha(s[i]) || is_digit(s[i]) || s[i] == '.' || s[i] == '-')) return 0;
    return 1;
}

static int scheme_valid(const char *s) {
    size_t n = strlen(s);
    if (!n || n >= WL_SCHEME_LEN || !is_alpha(s[0])) return 0;
    for (size_t i = 1; i < n; i++)
        if (!(is_alpha(s[i]) || is_digit(s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.')) return 0;
    return 1;
}

// ---------------------------------------------------------------------------------------------
// Configuration

void wl_config_defaults(wl_config *c) {
    memset(c, 0, sizeof *c);
    c->default_action.kind = WL_ACT_WINDOWS;
    c->loop_guard_seconds = 15;
    copy(c->windows_schemes[0], WL_SCHEME_LEN, "http");
    copy(c->windows_schemes[1], WL_SCHEME_LEN, "https");
    copy(c->windows_schemes[2], WL_SCHEME_LEN, "mailto");
    copy(c->windows_schemes[3], WL_SCHEME_LEN, "tel");
    c->nwindows_schemes = 4;
}

void wl_config_free(wl_config *c) {
    for (size_t i = 0; i < c->nrules; i++) {
        free(c->rules[i].scheme); free(c->rules[i].host); free(c->rules[i].prefix); free(c->rules[i].contains);
    }
    c->nrules = 0;
}

static int parse_action(const char *s, wl_action *a) {
    memset(a, 0, sizeof *a);
    if (!s) return -1;
    if (!strcmp(s, "windows")) { a->kind = WL_ACT_WINDOWS; return 0; }
    if (!strcmp(s, "mac")) { a->kind = WL_ACT_MAC; return 0; }
    if (!strncmp(s, "app:", 4) && wl_bundle_valid(s + 4)) { a->kind = WL_ACT_APP; copy(a->bundle, sizeof a->bundle, s + 4); return 0; }
    return -1;
}

static int ignored_key(const char *k) { return k[0] == '_' || !strcmp(k, "comment") || !strcmp(k, "note"); }

static char *dup_lower(const char *s, int lower_it) {
    size_t n = strlen(s);
    char *d = (char *)malloc(n + 1);
    if (!d) return NULL;
    for (size_t i = 0; i <= n; i++) d[i] = lower_it ? lower(s[i]) : s[i];
    return d;
}

static void free_rule(wl_rule *r) { free(r->scheme); free(r->host); free(r->prefix); free(r->contains); memset(r, 0, sizeof *r); }

static void parse_rule(wl_config *c, const wj *o, size_t idx) {
    if (o->t != WJ_OBJ) { warn(c, "rule %zu: not an object", idx + 1); return; }
    if (c->nrules >= WL_MAX_RULES) { warn(c, "rule %zu: more than %d rules", idx + 1, WL_MAX_RULES); return; }
    wl_rule r;
    memset(&r, 0, sizeof r);
    int have_action = 0, fields = 0;
    for (size_t i = 0; i < o->count; i++) {
        const char *k = o->keys[i];
        const char *v = wj_str(o->items[i]);
        if (ignored_key(k)) continue;
        char **slot = NULL;
        int lc = 0;
        if (!strcmp(k, "scheme")) { slot = &r.scheme; lc = 1; }
        else if (!strcmp(k, "host") || !strcmp(k, "match")) { slot = &r.host; lc = 1; }   // "match": host's name
        else if (!strcmp(k, "prefix")) slot = &r.prefix;
        else if (!strcmp(k, "contains")) slot = &r.contains;
        else if (!strcmp(k, "action") || !strcmp(k, "target")) {   // "target": host's name
            if (parse_action(v, &r.action)) { warn(c, "rule %zu: bad action", idx + 1); free_rule(&r); return; }
            have_action = 1;
            continue;
        } else { warn(c, "rule %zu: unknown key \"%.40s\"", idx + 1, k); free_rule(&r); return; }
        if (!v || !*v || strlen(v) != o->items[i]->len || *slot) {
            warn(c, "rule %zu: \"%s\" must be one non-empty string", idx + 1, k); free_rule(&r); return;
        }
        *slot = dup_lower(v, lc);
        if (!*slot) { free_rule(&r); return; }
        fields++;
    }
    if (r.scheme && !scheme_valid(r.scheme)) { warn(c, "rule %zu: bad scheme", idx + 1); free_rule(&r); return; }
    if (r.host && !r.host[strspn(r.host, "*.=")]) {   // "*", "*.", "=": no host left to match
        warn(c, "rule %zu: host \"%s\" matches nothing useful, use \"default\"", idx + 1, r.host);
        free_rule(&r);
        return;
    }
    if (!have_action) { warn(c, "rule %zu: no action", idx + 1); free_rule(&r); return; }
    if (!fields) { warn(c, "rule %zu: no match field (scheme/host/prefix/contains)", idx + 1); free_rule(&r); return; }
    c->rules[c->nrules++] = r;
}

static int add_handler(wl_config *c, const char *scheme, const char *bundle, int override) {
    if (!scheme_valid(scheme) || !wl_bundle_valid(bundle) || ieq(bundle, WL_SELF_BUNDLE)) return -1;
    char s[WL_SCHEME_LEN];
    for (size_t i = 0; i <= strlen(scheme); i++) s[i] = lower(scheme[i]);
    for (size_t i = 0; i < c->nhandlers; i++)
        if (!strcmp(c->handler_scheme[i], s)) {
            if (override) copy(c->handler_bundle[i], WL_BUNDLE_LEN, bundle);
            return 0;
        }
    if (c->nhandlers >= sizeof c->handler_scheme / sizeof c->handler_scheme[0]) return -1;
    copy(c->handler_scheme[c->nhandlers], WL_SCHEME_LEN, s);
    copy(c->handler_bundle[c->nhandlers], WL_BUNDLE_LEN, bundle);
    c->nhandlers++;
    return 0;
}

int wl_config_parse(wl_config *c, const char *json, size_t n, char *err, size_t errlen) {
    wj *root = wj_parse(json, n, err, errlen);
    if (!root) return -1;
    if (root->t != WJ_OBJ) { wj_free(root); if (errlen) snprintf(err, errlen, "top level is not an object"); return -1; }
    for (size_t i = 0; i < root->count; i++) {
        const char *k = root->keys[i];
        const wj *v = root->items[i];
        if (ignored_key(k)) continue;
        if (!strcmp(k, "version")) {
            if (v->t != WJ_NUM || v->n != 1) warn(c, "version should be 1");
        } else if (!strcmp(k, "default")) {
            wl_action a;
            if (parse_action(wj_str(v), &a)) warn(c, "bad default action");
            else c->default_action = a;
        } else if (!strcmp(k, "loop_guard_seconds")) {
            if (v->t != WJ_NUM || v->n < 0 || v->n > 3600) warn(c, "loop_guard_seconds must be 0..3600");
            else c->loop_guard_seconds = (int)v->n;
        } else if (!strcmp(k, "when_disconnected")) {
            const char *s = wj_str(v);
            if (s && !strcmp(s, "mac")) c->queue_when_disconnected = 0;
            else if (s && !strcmp(s, "queue")) c->queue_when_disconnected = 1;
            else warn(c, "when_disconnected must be \"mac\" or \"queue\"");
        } else if (!strcmp(k, "mac_browser")) {
            const char *s = wj_str(v);
            if (s && wl_bundle_valid(s) && !ieq(s, WL_SELF_BUNDLE)) copy(c->mac_browser, sizeof c->mac_browser, s);
            else warn(c, "bad mac_browser");
        } else if (!strcmp(k, "windows_schemes")) {
            if (v->t != WJ_ARR || v->count > 8) { warn(c, "windows_schemes must be a list of at most 8 schemes"); continue; }
            size_t m = 0;
            for (size_t j = 0; j < v->count; j++) {
                const char *s = wj_str(v->items[j]);
                if (!s || !scheme_valid(s)) { warn(c, "windows_schemes: bad entry %zu", j + 1); continue; }
                for (size_t q = 0; q <= strlen(s); q++) c->windows_schemes[m][q] = lower(s[q]);
                m++;
            }
            c->nwindows_schemes = m;
        } else if (!strcmp(k, "mac_handlers")) {
            if (v->t != WJ_OBJ) { warn(c, "mac_handlers must be an object"); continue; }
            for (size_t j = 0; j < v->count; j++) {
                const char *b = wj_str(v->items[j]);
                if (!b || add_handler(c, v->keys[j], b, 1)) warn(c, "mac_handlers: bad entry \"%.32s\"", v->keys[j]);
            }
        } else if (!strcmp(k, "rules")) {
            if (v->t != WJ_ARR) { warn(c, "rules must be a list"); continue; }
            for (size_t j = 0; j < v->count; j++) parse_rule(c, v->items[j], j);
        } else {
            warn(c, "unknown setting \"%.40s\"", k);
        }
    }
    wj_free(root);
    return 0;
}

int wl_handlers_parse(wl_config *c, const char *json, size_t n) {
    char err[128];
    wj *root = wj_parse(json, n, err, sizeof err);
    if (!root) return -1;
    if (root->t == WJ_OBJ)
        for (size_t j = 0; j < root->count; j++) {
            const char *b = wj_str(root->items[j]);
            if (b) add_handler(c, root->keys[j], b, 0);
        }
    wj_free(root);
    return 0;
}

static char *read_file(const char *path, size_t *len, int *missing) {
    *missing = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) { *missing = errno == ENOENT; return NULL; }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > (1 << 20)) { close(fd); return NULL; }
    char *b = (char *)malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (b && got < (size_t)st.st_size) {
        ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!b) return NULL;
    b[got] = 0;
    *len = got;
    return b;
}

int wl_config_load(wl_config *c, const char *support, char *err, size_t errlen) {
    char p[1200];
    size_t n;
    int missing, rc = 0;
    wl_config_defaults(c);
    if (errlen) err[0] = 0;
    snprintf(p, sizeof p, "%s/link-rules.json", support);
    char *t = read_file(p, &n, &missing);
    if (t) {
        if (wl_config_parse(c, t, n, err, errlen)) { wl_config_free(c); wl_config_defaults(c); rc = -1; }
        free(t);
    } else if (!missing) {
        if (errlen) snprintf(err, errlen, "cannot read %s", p);
        rc = -1;
    }
    snprintf(p, sizeof p, "%s/link-handlers.json", support);
    t = read_file(p, &n, &missing);
    if (t) { wl_handlers_parse(c, t, n); free(t); }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Decisions

// Same meaning as the host's link rules (link_rules.hpp): "example.com" = that host and its
// subdomains, "*.example.com" = subdomains only, "=example.com" = that host only.
static int host_matches(const char *pattern, const char *host) {
    if (pattern[0] == '=') return !strcmp(pattern + 1, host);
    int sub_only = !strncmp(pattern, "*.", 2);
    const char *base = sub_only ? pattern + 2 : pattern;
    size_t hl = strlen(host), bl = strlen(base);
    if (!sub_only && !strcmp(host, base)) return 1;
    return hl > bl && host[hl - bl - 1] == '.' && !strcmp(host + hl - bl, base);
}

static int icontains(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && lower(hay[i]) == lower(needle[i])) i++;
        if (i == nl) return 1;
    }
    return nl == 0;
}

static const wl_rule *match_rule(const wl_config *c, const char *url, const wl_url *u, size_t *index) {
    size_t n = strlen(url) + 1;
    char *norm = (char *)malloc(n);
    if (!norm || normalize(url, norm, n, 0)) { free(norm); return NULL; }
    const wl_rule *hit = NULL;
    for (size_t i = 0; i < c->nrules && !hit; i++) {
        const wl_rule *r = &c->rules[i];
        if (r->scheme && strcmp(r->scheme, u->scheme)) continue;
        if (r->host && !host_matches(r->host, u->host)) continue;
        if (r->prefix && strncmp(norm, r->prefix, strlen(r->prefix))) continue;
        if (r->contains && !icontains(norm, r->contains)) continue;
        hit = r;
        *index = i;
    }
    free(norm);
    return hit;
}

static const char *handler_for(const wl_config *c, const char *scheme) {
    for (size_t i = 0; i < c->nhandlers; i++) if (!strcmp(c->handler_scheme[i], scheme)) return c->handler_bundle[i];
    return NULL;
}

// The Mac app for "mac" on this scheme; never the router. "" = let LaunchServices choose (the
// caller must then skip the router when it asks LaunchServices).
static void mac_bundle(const wl_config *c, const char *scheme, char *out) {
    int web = !strcmp(scheme, "http") || !strcmp(scheme, "https") || !strcmp(scheme, "file");
    const char *cand[4] = { NULL, NULL, NULL, NULL };
    size_t k = 0;
    if (web && c->mac_browser[0]) cand[k++] = c->mac_browser;
    cand[k++] = handler_for(c, web && !strcmp(scheme, "file") ? "http" : scheme);
    if (web) cand[k++] = handler_for(c, !strcmp(scheme, "https") ? "http" : "https");
    if (web) cand[k++] = "com.apple.Safari";
    else if (!strcmp(scheme, "mailto")) cand[k++] = "com.apple.mail";
    else if (!strcmp(scheme, "tel")) cand[k++] = "com.apple.FaceTime";
    out[0] = 0;
    for (size_t i = 0; i < k; i++)
        if (cand[i] && cand[i][0] && !ieq(cand[i], WL_SELF_BUNDLE)) { copy(out, WL_BUNDLE_LEN, cand[i]); return; }
}

static int windows_scheme(const wl_config *c, const char *scheme) {
    for (size_t i = 0; i < c->nwindows_schemes; i++) if (!strcmp(c->windows_schemes[i], scheme)) return 1;
    return 0;
}

static void to_mac(const wl_config *c, const char *scheme, const wl_action *a, wl_decision *d, const char *why) {
    d->target = WL_TO_MAC;
    if (a && a->kind == WL_ACT_APP && !ieq(a->bundle, WL_SELF_BUNDLE)) copy(d->bundle, sizeof d->bundle, a->bundle);
    else mac_bundle(c, scheme, d->bundle);
    copy(d->reason, sizeof d->reason, why);
}

void wl_decide(const wl_config *c, const char *url, int guard_hit, int host_connected, wl_decision *d) {
    memset(d, 0, sizeof *d);
    wl_url u;
    if (!wl_url_clean(url) || wl_url_parse(url, &u)) { to_mac(c, "", NULL, d, "not a routable URL"); return; }
    if (!strcmp(u.scheme, "file")) { to_mac(c, "file", NULL, d, "local file"); return; }
    if (guard_hit) { to_mac(c, u.scheme, NULL, d, "just arrived from Windows (loop guard)"); return; }
    size_t idx = 0;
    const wl_rule *r = match_rule(c, url, &u, &idx);
    wl_action act;
    char why[160];
    if (r) { act = r->action; snprintf(why, sizeof why, "rule %zu", idx + 1); }
    else if (windows_scheme(c, u.scheme)) { act = c->default_action; snprintf(why, sizeof why, "default"); }
    else { act.kind = WL_ACT_MAC; act.bundle[0] = 0; snprintf(why, sizeof why, "%s: links stay in the Mac", u.scheme); }
    if (act.kind == WL_ACT_WINDOWS) {
        if (!windows_scheme(c, u.scheme)) { snprintf(why, sizeof why, "Windows does not open %s: links", u.scheme); act.kind = WL_ACT_MAC; }
        else if (strlen(url) > WL_MAX_WINDOWS_URL) { snprintf(why, sizeof why, "longer than Windows accepts"); act.kind = WL_ACT_MAC; }
        else if (!host_connected && !c->queue_when_disconnected) { snprintf(why, sizeof why, "no Windows host connected"); act.kind = WL_ACT_MAC; }
        else { d->target = WL_TO_WINDOWS; copy(d->reason, sizeof d->reason, why); return; }
    }
    to_mac(c, u.scheme, &act, d, why);
}

void wl_decide_openurl(const wl_config *c, const char *url, wl_decision *d) {
    memset(d, 0, sizeof *d);
    wl_url u;
    if (wl_url_parse(url, &u)) { to_mac(c, "", NULL, d, "not a URL"); return; }
    size_t idx = 0;
    const wl_rule *r = match_rule(c, url, &u, &idx);
    if (r && r->action.kind == WL_ACT_APP) {
        char why[64];
        snprintf(why, sizeof why, "rule %zu", idx + 1);
        to_mac(c, u.scheme, &r->action, d, why);
    } else {
        to_mac(c, u.scheme, NULL, d, "from Windows");
    }
}

// ---------------------------------------------------------------------------------------------
// Loop guard: "<ms> <fnv1a64 of key>" lines (no URLs on disk).

static uint64_t fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

typedef struct { long long ms; unsigned long long h; } guard_entry;

static size_t guard_read(const char *support, guard_entry *e, size_t max) {
    char p[1200];
    snprintf(p, sizeof p, "%s/link-guard", support);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    size_t n = 0;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        long long ms; unsigned long long h;
        if (sscanf(line, "%lld %llx", &ms, &h) != 2) continue;
        if (n == max) { memmove(e, e + 1, (max - 1) * sizeof *e); n--; }
        e[n].ms = ms; e[n].h = h; n++;
    }
    fclose(f);
    return n;
}

static int live(long long ms, int64_t now_ms, int window_s) {
    return ms <= now_ms + 60000 && now_ms - ms <= (int64_t)window_s * 1000;   // tolerate a small clock step
}

int wl_guard_check(const char *support, const char *key, int64_t now_ms, int window_s) {
    if (window_s <= 0) return 0;
    guard_entry e[64];
    size_t n = guard_read(support, e, 64);
    unsigned long long h = fnv1a(key);
    for (size_t i = 0; i < n; i++) if (e[i].h == h && live(e[i].ms, now_ms, window_s)) return 1;
    return 0;
}

int wl_guard_record(const char *support, const char *key, int64_t now_ms, int window_s) {
    if (window_s <= 0) return 0;
    guard_entry e[64];
    size_t n = guard_read(support, e, 64);
    char p[1200], tmp[1240];
    snprintf(p, sizeof p, "%s/link-guard", support);
    snprintf(tmp, sizeof tmp, "%s.%ld.tmp", p, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    size_t keep = 0;
    for (size_t i = 0; i < n; i++) if (live(e[i].ms, now_ms, window_s)) keep++;
    size_t skip = keep > 63 ? keep - 63 : 0;
    for (size_t i = 0; i < n; i++) {
        if (!live(e[i].ms, now_ms, window_s)) continue;
        if (skip) { skip--; continue; }
        fprintf(f, "%lld %016llx\n", e[i].ms, e[i].h);
    }
    fprintf(f, "%lld %016llx\n", (long long)now_ms, (unsigned long long)fnv1a(key));
    if (fclose(f) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, p) != 0) { unlink(tmp); return -1; }
    return 0;
}
