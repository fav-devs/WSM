#define _POSIX_C_SOURCE 200809L
#include "wsm_notify_core.h"
#include "wsm_bplist.h"
#include "../common/wsm_b64.h"
#include "../common/wsm_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------- configuration

void wn_config_default(wn_config *c) {
    memset(c, 0, sizeof *c);
    c->content = WN_CONTENT_FULL;
    c->icons = 1;
    c->burst = 8;
    c->per_minute = 30;
    c->per_app_burst = 4;
    c->per_app_window_ms = 10000;
}

static void trim(const char **s, size_t *n) {
    while (*n && (**s == ' ' || **s == '\t' || **s == '\r')) { (*s)++; (*n)--; }
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t' || (*s)[*n - 1] == '\r')) (*n)--;
}

static int eq(const char *s, size_t n, const char *lit) { return strlen(lit) == n && strncmp(s, lit, n) == 0; }

static void parse_list(const char *v, size_t n, char out[][WN_MAX_BUNDLE], size_t *count) {
    *count = 0;
    while (n && *count < WN_MAX_LIST) {
        const char *comma = memchr(v, ',', n);
        size_t k = comma ? (size_t)(comma - v) : n;
        const char *item = v; size_t il = k;
        trim(&item, &il);
        if (il && il < WN_MAX_BUNDLE) { memcpy(out[*count], item, il); out[*count][il] = 0; (*count)++; }
        if (!comma) break;
        v += k + 1; n -= k + 1;
    }
}

int wn_config_parse(wn_config *c, const char *text, size_t n) {
    wn_config_default(c);
    int seen_switch = 0;
    while (n) {
        const char *nl = memchr(text, '\n', n);
        size_t k = nl ? (size_t)(nl - text) : n;
        const char *line = text; size_t ll = k;
        text += nl ? k + 1 : k; n -= nl ? k + 1 : k;
        trim(&line, &ll);
        if (ll == 0 || line[0] == '#') continue;
        const char *eqs = memchr(line, '=', ll);
        if (!eqs) {
            // Exactly "on", like wsm-trim.sh.
            if (!seen_switch) { c->enabled = eq(line, ll, "on"); seen_switch = 1; }
            continue;
        }
        const char *key = line; size_t kl = (size_t)(eqs - line);
        const char *val = eqs + 1; size_t vl = ll - kl - 1;
        trim(&key, &kl); trim(&val, &vl);
        if (!seen_switch && eq(key, kl, "notifications")) { c->enabled = eq(val, vl, "on"); seen_switch = 1; }
        else if (eq(key, kl, "content")) c->content = eq(val, vl, "none") ? WN_CONTENT_NONE : eq(val, vl, "title") ? WN_CONTENT_TITLE : WN_CONTENT_FULL;
        else if (eq(key, kl, "icons")) c->icons = !eq(val, vl, "off");
        else if (eq(key, kl, "deny")) parse_list(val, vl, c->deny, &c->ndeny);
        else if (eq(key, kl, "allow")) parse_list(val, vl, c->allow, &c->nallow);
        else if (eq(key, kl, "rate")) {
            char tmp[32]; int b = 0, m = 0;
            if (vl < sizeof tmp) {
                memcpy(tmp, val, vl); tmp[vl] = 0;
                if (sscanf(tmp, "%d/%d", &b, &m) == 2 && b >= 1 && b <= 100 && m >= 1 && m <= 600) { c->burst = b; c->per_minute = m; }
            }
        }
    }
    return 0;
}

int wn_app_allowed(const wn_config *c, const char *bundle) {
    const char *b = bundle ? bundle : "";
    for (size_t i = 0; i < c->ndeny; i++) if (strcmp(c->deny[i], b) == 0) return 0;
    if (c->nallow == 0) return 1;
    for (size_t i = 0; i < c->nallow; i++) if (strcmp(c->allow[i], b) == 0) return 1;
    return 0;
}

// ---------------------------------------------------------------- record decoding

typedef struct { const bp_node *objects; } arch;   // NSKeyedArchiver $objects, or NULL for a plain plist

static const bp_node *deref(const arch *a, const bp_node *n) {
    for (int hops = 0; n && n->type == BP_UID && a->objects && hops < 8; hops++) {
        if (n->i < 0 || (size_t)n->i >= a->objects->len) return NULL;
        n = a->objects->items[n->i];
    }
    return n;
}

static const char *as_str(const arch *a, const bp_node *n) {
    n = deref(a, n);
    if (!n) return NULL;
    if (n->type == BP_STRING) return n->len ? n->s : NULL;
    if (n->type == BP_DICT) {                     // archived NSString / NSMutableString
        const bp_node *s = deref(a, bp_dict_get(n, "NS.string"));
        if (s && s->type == BP_STRING && s->len) return s->s;
    }
    return NULL;
}

// Member lookup in a plain dict or an archived NSDictionary (NS.keys / NS.objects).
static const bp_node *kget(const arch *a, const bp_node *dict, const char *key) {
    dict = deref(a, dict);
    if (!dict || dict->type != BP_DICT) return NULL;
    const bp_node *ks = deref(a, bp_dict_get(dict, "NS.keys"));
    const bp_node *vs = deref(a, bp_dict_get(dict, "NS.objects"));
    if (ks && vs && ks->type == BP_ARRAY && vs->type == BP_ARRAY && ks->len == vs->len) {
        for (size_t i = 0; i < ks->len; i++) {
            const char *k = as_str(a, ks->items[i]);
            if (k && strcmp(k, key) == 0) return deref(a, vs->items[i]);
        }
        return NULL;
    }
    return deref(a, bp_dict_get(dict, key));
}

static const char *first_str(const arch *a, const bp_node *dict, const char *const *keys) {
    for (; *keys; keys++) { const char *s = as_str(a, kget(a, dict, *keys)); if (s) return s; }
    return NULL;
}

static int as_time(const arch *a, const bp_node *n, double *out) {
    n = deref(a, n);
    if (!n) return 0;
    if (n->type == BP_DATE || n->type == BP_REAL) { *out = n->r; return 1; }
    if (n->type == BP_INT) { *out = (double)n->i; return 1; }
    if (n->type == BP_DICT) {                     // archived NSDate
        const bp_node *t = deref(a, bp_dict_get(n, "NS.time"));
        if (t && (t->type == BP_REAL || t->type == BP_DATE)) { *out = t->r; return 1; }
    }
    return 0;
}

static char *dup_or_null(const char *s) { return s ? strdup(s) : NULL; }

int wn_record_from_plist(const uint8_t *buf, size_t len, wn_record *out) {
    static const char *const k_bundle[] = {"app", "bundle", "bundleIdentifier", "appIdentifier", NULL};
    static const char *const k_req[] = {"req", "request", "content", NULL};
    static const char *const k_title[] = {"titl", "title", NULL};
    static const char *const k_subtitle[] = {"subt", "subtitle", NULL};
    static const char *const k_body[] = {"body", "message", NULL};
    memset(out, 0, sizeof *out);
    bp_doc *d = bp_parse(buf, len);
    if (!d) return -1;
    arch a = { NULL };
    const bp_node *root = bp_root(d);
    const bp_node *objs = bp_dict_get(root, "$objects");
    const bp_node *top = bp_dict_get(root, "$top");
    if (objs && objs->type == BP_ARRAY && top) {  // NSKeyedArchiver
        a.objects = objs;
        root = deref(&a, bp_dict_get(top, "root"));
    }
    const bp_node *req = NULL;
    for (const char *const *k = k_req; *k && !req; k++) {
        const bp_node *r = kget(&a, root, *k);
        if (r && r->type == BP_DICT) req = r;
    }
    if (!req) req = root;
    out->bundle = dup_or_null(first_str(&a, root, k_bundle));
    out->title = dup_or_null(first_str(&a, req, k_title));
    out->subtitle = dup_or_null(first_str(&a, req, k_subtitle));
    out->body = dup_or_null(first_str(&a, req, k_body));
    out->has_date = as_time(&a, kget(&a, root, "date"), &out->date) || as_time(&a, kget(&a, req, "date"), &out->date);
    bp_free(d);
    if (!out->bundle && !out->title && !out->subtitle && !out->body) { wn_record_free(out); return -1; }
    return 0;
}

void wn_record_free(wn_record *r) {
    free(r->bundle); free(r->title); free(r->subtitle); free(r->body);
    memset(r, 0, sizeof *r);
}

static void dump_node(wsm_buf *b, const bp_node *n, int depth) {
    char tmp[64];
    if (depth > 32) { wsm_buf_puts(b, "\"...\""); return; }
    switch (n->type) {
    case BP_NULL: wsm_buf_puts(b, "null"); break;
    case BP_BOOL: wsm_buf_puts(b, n->i ? "true" : "false"); break;
    case BP_INT: snprintf(tmp, sizeof tmp, "%lld", (long long)n->i); wsm_buf_puts(b, tmp); break;
    case BP_REAL: snprintf(tmp, sizeof tmp, "%.6f", n->r); wsm_buf_puts(b, tmp); break;
    case BP_DATE: { char iso[32]; wn_iso8601(n->r, iso); snprintf(tmp, sizeof tmp, "{\"$date\":\"%s\"}", iso); wsm_buf_puts(b, tmp); break; }
    case BP_UID: snprintf(tmp, sizeof tmp, "{\"$uid\":%lld}", (long long)n->i); wsm_buf_puts(b, tmp); break;
    case BP_STRING: wsm_buf_json_string(b, n->s, n->len); break;
    case BP_DATA: {
        size_t k = n->len > 48 ? 48 : n->len;
        char *e = wsm_b64_encode_alloc(n->data, k);
        snprintf(tmp, sizeof tmp, "{\"$data\":%zu,\"head_b64\":\"", n->len);
        wsm_buf_puts(b, tmp); wsm_buf_puts(b, e ? e : ""); wsm_buf_puts(b, "\"}");
        free(e);
        break;
    }
    case BP_ARRAY:
    case BP_DICT:
        wsm_buf_puts(b, n->type == BP_ARRAY ? "[" : "{");
        for (size_t i = 0; i < n->len; i++) {
            if (i) wsm_buf_puts(b, ",");
            wsm_buf_puts(b, "\n");
            for (int k = 0; k <= depth; k++) wsm_buf_puts(b, "  ");
            if (n->type == BP_DICT) {
                if (n->keys[i]->type == BP_STRING) wsm_buf_json_string(b, n->keys[i]->s, n->keys[i]->len);
                else wsm_buf_puts(b, "\"?\"");
                wsm_buf_puts(b, ": ");
            }
            dump_node(b, n->items[i], depth + 1);
        }
        wsm_buf_puts(b, "\n");
        for (int k = 0; k < depth; k++) wsm_buf_puts(b, "  ");
        wsm_buf_puts(b, n->type == BP_ARRAY ? "]" : "}");
        break;
    }
}

char *wn_plist_dump(const uint8_t *buf, size_t len) {
    bp_doc *d = bp_parse(buf, len);
    if (!d) return strdup("(not a binary plist)");
    wsm_buf b; wsm_buf_init(&b);
    dump_node(&b, bp_root(d), 0);
    bp_free(d);
    return b.oom ? NULL : b.p;
}

// ---------------------------------------------------------------- JSON / line

void wn_iso8601(double mac_abs, char out[32]) {
    time_t t = (time_t)(mac_abs + WN_MAC_EPOCH);
    struct tm tm;
    if (!gmtime_r(&t, &tm)) { snprintf(out, 32, "1970-01-01T00:00:00Z"); return; }
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

// Copy of s cut to at most max bytes on a UTF-8 boundary, with "…" appended when cut.
static char *clip(const char *s, size_t max) {
    if (!s) return NULL;
    size_t n = strlen(s);
    if (n <= max) return strdup(s);
    size_t k = max;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
    char *o = (char *)malloc(k + 4);
    if (!o) return NULL;
    memcpy(o, s, k);
    memcpy(o + k, "\xE2\x80\xA6", 4);
    return o;
}

char *wn_build_json(const wn_config *c, const char *id, const wn_record *r, const char *app_name,
                    const char *icon_b64, double now_mac_abs) {
    const char *bundle = r->bundle ? r->bundle : "";
    const char *dot = strrchr(bundle, '.');
    const char *app = app_name && *app_name ? app_name : (dot && dot[1] ? dot + 1 : bundle);
    char *title = NULL, *subtitle = NULL, *body = NULL;
    if (c->content == WN_CONTENT_NONE) {
        title = strdup(app);
        body = strdup("New notification");
    } else {
        title = clip(r->title, 256);
        if (c->content == WN_CONTENT_FULL) { subtitle = clip(r->subtitle, 256); body = clip(r->body, 2048); }
    }
    char iso[32];
    wn_iso8601(r->has_date ? r->date : now_mac_abs, iso);
    wsm_buf b; wsm_buf_init(&b);
    wsm_buf_puts(&b, "{");
    wsm_buf_json_kv(&b, 0, "id", id);
    wsm_buf_json_kv(&b, 1, "bundle", bundle);
    wsm_buf_json_kv(&b, 1, "app", app);
    wsm_buf_json_kv(&b, 1, "title", title);
    wsm_buf_json_kv(&b, 1, "subtitle", subtitle);
    wsm_buf_json_kv(&b, 1, "body", body);
    wsm_buf_json_kv(&b, 1, "time_iso", iso);
    if (c->icons && icon_b64 && *icon_b64 && strlen(icon_b64) <= WN_MAX_ICON_B64)
        wsm_buf_json_kv(&b, 1, "icon_png_b64", icon_b64);
    wsm_buf_puts(&b, "}");
    free(title); free(subtitle); free(body);
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

char *wn_build_line(const char *json) {
    size_t n = strlen(json);
    char *line = (char *)malloc(2 + wsm_b64_encoded_len(n) + 1);
    if (!line) return NULL;
    line[0] = 'N'; line[1] = ' ';
    wsm_b64_encode(json, n, line + 2);
    return line;
}

// ---------------------------------------------------------------- rate limit / de-duplication

void wn_limiter_init(wn_limiter *l, const wn_config *c, int64_t now_ms) {
    memset(l, 0, sizeof *l);
    l->tokens = c->burst;
    l->last_ms = now_ms;
}

int wn_limiter_take(wn_limiter *l, const wn_config *c, const char *bundle, int64_t now_ms) {
    if (now_ms > l->last_ms) {
        l->tokens += (double)(now_ms - l->last_ms) * c->per_minute / 60000.0;
        if (l->tokens > c->burst) l->tokens = c->burst;
    }
    l->last_ms = now_ms;
    // Per-app window first: a chatty app must not use up the global budget.
    const char *b = bundle ? bundle : "";
    int slot = -1, lru = 0;
    for (int i = 0; i < 64; i++) {
        if (l->per[i].used && strncmp(l->per[i].bundle, b, WN_MAX_BUNDLE - 1) == 0) { slot = i; break; }
        if (l->per[i].used < l->per[lru].used) lru = i;
    }
    if (slot < 0) {
        slot = lru;
        memset(&l->per[slot], 0, sizeof l->per[slot]);
        snprintf(l->per[slot].bundle, WN_MAX_BUNDLE, "%s", b);
    }
    l->per[slot].used = ++l->clock;
    int burst = c->per_app_burst > 16 ? 16 : c->per_app_burst, recent = 0;
    for (int i = 0; i < l->per[slot].n; i++) if (now_ms - l->per[slot].times[i] < c->per_app_window_ms) recent++;
    if (recent >= burst || l->tokens < 1.0) { l->dropped++; return 0; }
    l->tokens -= 1.0;
    if (l->per[slot].n < burst) l->per[slot].times[l->per[slot].n++] = now_ms;
    else {                                         // replace the oldest timestamp
        int o = 0;
        for (int i = 1; i < l->per[slot].n; i++) if (l->per[slot].times[i] < l->per[slot].times[o]) o = i;
        l->per[slot].times[o] = now_ms;
    }
    return 1;
}

static uint64_t fnv(uint64_t h, const char *s) {
    for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return (h ^ 0xFF) * 1099511628211ull;          // field separator
}

int wn_dedup_seen(wn_dedup *d, const wn_record *r, int64_t now_ms, int window_ms) {
    uint64_t h = fnv(fnv(fnv(fnv(1469598103934665603ull, r->bundle), r->title), r->subtitle), r->body);
    for (int i = 0; i < 64; i++)
        if (d->h[i] == h && d->t[i] && now_ms - d->t[i] < window_ms) return 1;
    d->h[d->pos] = h; d->t[d->pos] = now_ms;
    d->pos = (d->pos + 1) % 64;
    return 0;
}

// ---------------------------------------------------------------- state

int64_t wn_state_read(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[128];
    int64_t v = -1;
    while (fgets(line, sizeof line, f)) {
        long long x;
        if (sscanf(line, "rec_id=%lld", &x) == 1 && x >= 0) v = x;
    }
    fclose(f);
    return v;
}

int wn_state_write(const char *path, int64_t rec_id) {
    char tmp[1100];
    if (snprintf(tmp, sizeof tmp, "%s.tmp-%ld", path, (long)getpid()) >= (int)sizeof tmp) return -1;
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    int ok = fprintf(f, "rec_id=%lld\n", (long long)rec_id) > 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}
