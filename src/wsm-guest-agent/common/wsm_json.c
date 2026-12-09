#include "wsm_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

// ---------------------------------------------------------------- buffer / writer

void wsm_buf_init(wsm_buf *b) { b->p = NULL; b->len = b->cap = 0; b->oom = 0; }
void wsm_buf_free(wsm_buf *b) { free(b->p); wsm_buf_init(b); }

static int reserve(wsm_buf *b, size_t extra) {
    if (b->oom) return 0;
    if (b->len + extra + 1 <= b->cap) return 1;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra + 1) {
        if (cap > ((size_t)-1) / 2) { b->oom = 1; return 0; }
        cap *= 2;
    }
    char *p = (char *)realloc(b->p, cap);
    if (!p) { b->oom = 1; return 0; }
    b->p = p; b->cap = cap;
    return 1;
}

void wsm_buf_append(wsm_buf *b, const char *s, size_t n) {
    if (!reserve(b, n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

void wsm_buf_puts(wsm_buf *b, const char *s) { wsm_buf_append(b, s, strlen(s)); }

// Length of the valid UTF-8 sequence at s (1..4), or 0 if invalid.
static size_t utf8_seq(const unsigned char *s, size_t n) {
    unsigned char c = s[0];
    size_t need; uint32_t cp;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) { need = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { need = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { need = 4; cp = c & 0x07; }
    else return 0;
    if (need > n) return 0;
    for (size_t i = 1; i < need; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000)) return 0;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return need;
}

void wsm_buf_json_string(wsm_buf *b, const char *str, size_t n) {
    const unsigned char *s = (const unsigned char *)str;
    wsm_buf_append(b, "\"", 1);
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        if (c == '"') { wsm_buf_append(b, "\\\"", 2); i++; continue; }
        if (c == '\\') { wsm_buf_append(b, "\\\\", 2); i++; continue; }
        if (c == '\n') { wsm_buf_append(b, "\\n", 2); i++; continue; }
        if (c == '\r') { wsm_buf_append(b, "\\r", 2); i++; continue; }
        if (c == '\t') { wsm_buf_append(b, "\\t", 2); i++; continue; }
        if (c < 0x20 || c == 0x7F) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", c);
            wsm_buf_append(b, esc, 6); i++; continue;
        }
        size_t k = utf8_seq(s + i, n - i);
        if (k == 0) { wsm_buf_append(b, "\xEF\xBF\xBD", 3); i++; continue; }
        // U+2028/U+2029 are valid JSON but break some JavaScript consumers: escape them.
        if (k == 3 && s[i] == 0xE2 && s[i + 1] == 0x80 && (s[i + 2] == 0xA8 || s[i + 2] == 0xA9)) {
            wsm_buf_append(b, s[i + 2] == 0xA8 ? "\\u2028" : "\\u2029", 6); i += 3; continue;
        }
        wsm_buf_append(b, (const char *)s + i, k);
        i += k;
    }
    wsm_buf_append(b, "\"", 1);
}

void wsm_buf_json_kv(wsm_buf *b, int comma, const char *key, const char *value) {
    if (comma) wsm_buf_append(b, ",", 1);
    wsm_buf_json_string(b, key, strlen(key));
    wsm_buf_append(b, ":", 1);
    wsm_buf_json_string(b, value ? value : "", value ? strlen(value) : 0);
}

// ---------------------------------------------------------------- parser

typedef struct {
    const char *s;
    size_t n, i;
    int depth;
    char *err; size_t errlen;
} P;

#define WJ_MAX_DEPTH 64

static void fail(P *p, const char *msg) {
    if (p->err && p->errlen && !p->err[0]) snprintf(p->err, p->errlen, "%s at offset %zu", msg, p->i);
}

static void ws(P *p) {
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) p->i++;
}

static wj *node(wj_type t) {
    wj *v = (wj *)calloc(1, sizeof *v);
    if (v) v->t = t;
    return v;
}

void wj_free(wj *v) {
    if (!v) return;
    for (size_t i = 0; i < v->count; i++) {
        wj_free(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items); free(v->keys); free(v->s);
    free(v);
}

static int hex4(P *p, uint32_t *out) {
    if (p->i + 4 > p->n) return 0;
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        char c = p->s[p->i++];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static void put_utf8(wsm_buf *b, uint32_t cp) {
    char o[4]; size_t k;
    if (cp < 0x80) { o[0] = (char)cp; k = 1; }
    else if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); k = 2; }
    else if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F)); k = 3; }
    else { o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F)); k = 4; }
    wsm_buf_append(b, o, k);
}

static int parse_string(P *p, char **out, size_t *outlen) {
    if (p->i >= p->n || p->s[p->i] != '"') { fail(p, "expected string"); return 0; }
    p->i++;
    wsm_buf b; wsm_buf_init(&b);
    wsm_buf_append(&b, "", 0);         // allocate, so an empty string is "" and not NULL
    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '"') {
            p->i++;
            if (b.oom || !b.p) { wsm_buf_free(&b); fail(p, "out of memory"); return 0; }
            *out = b.p; *outlen = b.len;
            return 1;
        }
        if (c < 0x20) { fail(p, "control character in string"); break; }
        if (c != '\\') { wsm_buf_append(&b, p->s + p->i, 1); p->i++; continue; }
        if (++p->i >= p->n) break;
        char e = p->s[p->i++];
        switch (e) {
            case '"': wsm_buf_append(&b, "\"", 1); break;
            case '\\': wsm_buf_append(&b, "\\", 1); break;
            case '/': wsm_buf_append(&b, "/", 1); break;
            case 'b': wsm_buf_append(&b, "\b", 1); break;
            case 'f': wsm_buf_append(&b, "\f", 1); break;
            case 'n': wsm_buf_append(&b, "\n", 1); break;
            case 'r': wsm_buf_append(&b, "\r", 1); break;
            case 't': wsm_buf_append(&b, "\t", 1); break;
            case 'u': {
                uint32_t cp;
                if (!hex4(p, &cp)) { fail(p, "bad \\u escape"); wsm_buf_free(&b); return 0; }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    uint32_t lo;
                    if (p->i + 6 <= p->n && p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                        p->i += 2;
                        if (!hex4(p, &lo) || lo < 0xDC00 || lo > 0xDFFF) { fail(p, "bad surrogate pair"); wsm_buf_free(&b); return 0; }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else cp = 0xFFFD;
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
                put_utf8(&b, cp);
                break;
            }
            default: fail(p, "bad escape"); wsm_buf_free(&b); return 0;
        }
    }
    fail(p, "unterminated string");
    wsm_buf_free(&b);
    return 0;
}

static wj *parse_value(P *p);

static int push(wj *v, wj *item, char *key) {
    // Capacity is implicit: 4, then doubled whenever count reaches a power of two (4, 8, 16 ...).
    if (v->count == 0 || (v->count >= 4 && (v->count & (v->count - 1)) == 0)) {
        size_t cap = v->count ? v->count * 2 : 4;
        wj **items = (wj **)realloc(v->items, cap * sizeof *items);
        if (!items) return 0;
        v->items = items;
        if (v->t == WJ_OBJ) {
            char **keys = (char **)realloc(v->keys, cap * sizeof *keys);
            if (!keys) return 0;
            v->keys = keys;
        }
    }
    v->items[v->count] = item;
    if (v->t == WJ_OBJ) v->keys[v->count] = key;
    v->count++;
    return 1;
}

static wj *parse_container(P *p, int obj) {
    if (++p->depth > WJ_MAX_DEPTH) { fail(p, "nesting too deep"); return NULL; }
    wj *v = node(obj ? WJ_OBJ : WJ_ARR);
    if (!v) return NULL;
    p->i++;   // { or [
    ws(p);
    if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) { p->i++; p->depth--; return v; }
    for (;;) {
        char *key = NULL; size_t kl;
        ws(p);
        if (obj) {
            if (!parse_string(p, &key, &kl)) goto bad;
            ws(p);
            if (p->i >= p->n || p->s[p->i] != ':') { free(key); fail(p, "expected ':'"); goto bad; }
            p->i++;
        }
        wj *item = parse_value(p);
        if (!item) { free(key); goto bad; }
        if (!push(v, item, key)) { wj_free(item); free(key); fail(p, "out of memory"); goto bad; }
        ws(p);
        if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
        if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) { p->i++; break; }
        fail(p, obj ? "expected ',' or '}'" : "expected ',' or ']'");
        goto bad;
    }
    p->depth--;
    return v;
bad:
    wj_free(v);
    return NULL;
}

static int lit(P *p, const char *w) {
    size_t k = strlen(w);
    if (p->i + k <= p->n && memcmp(p->s + p->i, w, k) == 0) { p->i += k; return 1; }
    return 0;
}

static wj *parse_value(P *p) {
    ws(p);
    if (p->i >= p->n) { fail(p, "unexpected end"); return NULL; }
    char c = p->s[p->i];
    if (c == '{') return parse_container(p, 1);
    if (c == '[') return parse_container(p, 0);
    if (c == '"') {
        wj *v = node(WJ_STR);
        if (!v) return NULL;
        if (!parse_string(p, &v->s, &v->len)) { free(v); return NULL; }
        return v;
    }
    if (lit(p, "true")) { wj *v = node(WJ_BOOL); if (v) v->b = 1; return v; }
    if (lit(p, "false")) return node(WJ_BOOL);
    if (lit(p, "null")) return node(WJ_NULL);
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t st = p->i;
        if (p->s[p->i] == '-') p->i++;
        while (p->i < p->n && ((p->s[p->i] >= '0' && p->s[p->i] <= '9') || p->s[p->i] == '.' ||
                               p->s[p->i] == 'e' || p->s[p->i] == 'E' || p->s[p->i] == '+' || p->s[p->i] == '-')) p->i++;
        char tmp[64];
        size_t k = p->i - st;
        if (k == 0 || k >= sizeof tmp) { fail(p, "bad number"); return NULL; }
        memcpy(tmp, p->s + st, k); tmp[k] = 0;
        char *end;
        double d = strtod(tmp, &end);
        if (*end) { fail(p, "bad number"); return NULL; }
        wj *v = node(WJ_NUM);
        if (v) v->n = d;
        return v;
    }
    fail(p, "unexpected character");
    return NULL;
}

wj *wj_parse(const char *s, size_t n, char *err, size_t errlen) {
    P p = { s, n, 0, 0, err, errlen };
    if (err && errlen) err[0] = 0;
    // Skip a UTF-8 byte order mark (editors on Windows add one).
    if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) p.i = 3;
    wj *v = parse_value(&p);
    if (!v) return NULL;
    ws(&p);
    if (p.i != p.n) { fail(&p, "trailing data"); wj_free(v); return NULL; }
    return v;
}

const wj *wj_get(const wj *obj, const char *key) {
    if (!obj || obj->t != WJ_OBJ) return NULL;
    for (size_t i = 0; i < obj->count; i++)
        if (strcmp(obj->keys[i], key) == 0) return obj->items[i];
    return NULL;
}

const char *wj_str(const wj *v) { return v && v->t == WJ_STR ? v->s : NULL; }
