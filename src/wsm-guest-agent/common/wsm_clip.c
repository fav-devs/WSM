#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "wsm_clip.h"
#include "wsm_apps.h"
#include "wsm_b64.h"
#include "wsm_json.h"
#include "wsm_outbox.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const kNames[WSM_CLIP_NTYPES] = { "txt", "html", "rtf", "png", "dib" };

const char *wsm_clip_type_name(int type) { return type >= 0 && type < WSM_CLIP_NTYPES ? kNames[type] : NULL; }

int wsm_clip_type_from_name(const char *name) {
    for (int i = 0; name && i < WSM_CLIP_NTYPES; i++)
        if (!strcmp(name, kNames[i])) return i;
    return -1;
}

uint64_t wsm_clip_type_max(int type) {
    if (type == WSM_CLIP_TXT) return WSM_CLIP_MAX_TXT;
    return type > WSM_CLIP_TXT && type < WSM_CLIP_NTYPES ? WSM_CLIP_MAX_ITEM : 0;
}

static int doc_valid(const wsm_clip_doc *d) {
    if (!d || !wsm_id_valid(d->id) || d->n < 1 || d->n > WSM_CLIP_NTYPES) return 0;
    unsigned seen = 0;
    for (int i = 0; i < d->n; i++) {
        int t = d->items[i].type;
        if (!wsm_clip_type_name(t) || (seen & (1u << t))) return 0;
        seen |= 1u << t;
        if (d->items[i].bytes < 1 || d->items[i].bytes > wsm_clip_type_max(t)) return 0;
    }
    return 1;
}

char *wsm_clip_json(const wsm_clip_doc *d) {
    if (!doc_valid(d)) return NULL;
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1,");
    wsm_buf_json_kv(&b, 0, "id", d->id);
    wsm_buf_puts(&b, ",\"items\":[");
    for (int i = 0; i < d->n; i++) {
        char num[32];
        wsm_buf_puts(&b, i ? ",{" : "{");
        wsm_buf_json_kv(&b, 0, "type", wsm_clip_type_name(d->items[i].type));
        snprintf(num, sizeof num, ",\"bytes\":%llu}", (unsigned long long)d->items[i].bytes);
        wsm_buf_puts(&b, num);
    }
    wsm_buf_puts(&b, "]}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

int wsm_clip_parse(const char *json, size_t len, wsm_clip_doc *d) {
    if (!json || !d || len == 0 || len > WSM_CLIP_MAX_JSON || memchr(json, 0, len)) return -1;
    memset(d, 0, sizeof *d);
    char err[80];
    wj *v = wj_parse(json, len, err, sizeof err);
    if (!v) return -1;
    int ok = 0;
    const wj *ver = wj_get(v, "v"), *id = wj_get(v, "id"), *items = wj_get(v, "items");
    if (v->t == WJ_OBJ && ver && ver->t == WJ_NUM && ver->n == 1 && wj_str(id) && strlen(wj_str(id)) < sizeof d->id &&
        items && items->t == WJ_ARR && items->count >= 1 && items->count <= WSM_CLIP_NTYPES) {
        snprintf(d->id, sizeof d->id, "%s", wj_str(id));
        ok = 1;
        for (size_t i = 0; i < items->count && ok; i++) {
            const wj *it = items->items[i];
            const wj *t = it && it->t == WJ_OBJ ? wj_get(it, "type") : NULL, *by = it && it->t == WJ_OBJ ? wj_get(it, "bytes") : NULL;
            int type = wsm_clip_type_from_name(wj_str(t));
            // bytes: a whole number; the range check is doc_valid's.
            if (type < 0 || !by || by->t != WJ_NUM || by->n < 1 || by->n > (double)WSM_CLIP_MAX_ITEM || by->n != (double)(uint64_t)by->n) ok = 0;
            else { d->items[d->n].type = type; d->items[d->n].bytes = (uint64_t)by->n; d->n++; }
        }
        ok = ok && doc_valid(d);
    }
    wj_free(v);
    if (!ok) memset(d, 0, sizeof *d);
    return ok ? 0 : -1;
}

int wsm_clip_path(char *out, size_t outlen, const char *dir, const char *id, int type) {
    const char *t = wsm_clip_type_name(type);
    if (!out || !dir || !t || !wsm_id_valid(id)) return -1;
    int k = snprintf(out, outlen, "%s/%s.%s", dir, id, t);
    return k < 0 || (size_t)k >= outlen ? -1 : 0;
}

int wsm_clip_files_ok(const char *dir, const wsm_clip_doc *d) {
    if (!doc_valid(d)) return 0;
    for (int i = 0; i < d->n; i++) {
        char p[1200];
        struct stat st;
        if (wsm_clip_path(p, sizeof p, dir, d->id, d->items[i].type)) return 0;
        if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != d->items[i].bytes) return 0;
    }
    return 1;
}

// "<id>.<type>" for a known type: the id is written to id_out (when the name is one of ours).
static int clip_name(const char *name, char *id_out, size_t idlen) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || wsm_clip_type_from_name(dot + 1) < 0) return 0;
    size_t n = (size_t)(dot - name);
    if (n >= idlen) return 0;
    memcpy(id_out, name, n);
    id_out[n] = 0;
    return wsm_id_valid(id_out);
}

int wsm_clip_prune(const char *dir, const char *keep_id) {
    DIR *dp = dir ? opendir(dir) : NULL;
    if (!dp) return 0;
    int removed = 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
        char id[80], p[1400];
        if (!clip_name(e->d_name, id, sizeof id) || (keep_id && !strcmp(id, keep_id))) continue;
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISREG(st.st_mode) && unlink(p) == 0) removed++;
    }
    closedir(dp);
    return removed;
}

static int queue_b64(const char *support, char kind, const char *json, int64_t now_ms) {
    char *b64 = wsm_b64_encode_alloc(json, strlen(json));
    if (!b64) return -1;
    size_t bl = strlen(b64);
    char *line = (char *)malloc(bl + 3);
    if (!line) { free(b64); return -1; }
    line[0] = kind; line[1] = ' ';
    memcpy(line + 2, b64, bl + 1);
    free(b64);
    int rc = wsm_outbox_put(support, kind, NULL, line, now_ms);
    free(line);
    return rc;
}

static int drag_path_ok(const char *p) {
    size_t n = p ? strlen(p) : 0;
    if (n < 2 || n > WSM_DRAG_MAX_PATH || p[0] != '/') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] < 0x20 || p[i] == 0x7f) return 0;
    return 1;
}

char *wsm_drag_json(const char *id, const wsm_drag_file *files, size_t n) {
    if (!wsm_id_valid(id) || !files) return NULL;
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1,");
    wsm_buf_json_kv(&b, 0, "id", id);
    wsm_buf_puts(&b, ",\"files\":[");
    size_t kept = 0;
    for (size_t i = 0; i < n && kept < WSM_DRAG_MAX_FILES; i++) {
        if (!drag_path_ok(files[i].path)) continue;
        char num[64];
        wsm_buf_puts(&b, kept ? ",{" : "{");
        wsm_buf_json_kv(&b, 0, "path", files[i].path);
        snprintf(num, sizeof num, ",\"bytes\":%llu,\"dir\":%s}", (unsigned long long)files[i].bytes, files[i].dir ? "true" : "false");
        wsm_buf_puts(&b, num);
        kept++;
    }
    wsm_buf_puts(&b, "]}");
    if (b.oom || kept == 0) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

int wsm_drag_offer(const char *support, const char *id, const wsm_drag_file *files, size_t n, int64_t now_ms) {
    char *js = support ? wsm_drag_json(id, files, n) : NULL;
    if (!js) return -1;
    int rc = queue_b64(support, 'D', js, now_ms);
    free(js);
    return rc;
}

int wsm_clip_offer(const char *support, const char *dir, const wsm_clip_doc *d, int64_t now_ms) {
    if (!support || !wsm_clip_files_ok(dir, d)) return -1;
    char *js = wsm_clip_json(d);
    if (!js) return -1;
    int rc = queue_b64(support, 'B', js, now_ms);
    free(js);
    if (rc == 0) wsm_clip_prune(dir, d->id);   // the host only ever asks for the newest offer
    return rc;
}

static int clipin_path(char *out, size_t n, const char *support) {
    int k = support ? snprintf(out, n, "%s/clip-in.json", support) : -1;
    return k < 0 || (size_t)k >= n ? -1 : 0;
}

int wsm_clipin_store(const char *support, const char *json, size_t len) {
    wsm_clip_doc d;
    char p[1100], tmp[1200];
    if (wsm_clip_parse(json, len, &d) || clipin_path(p, sizeof p, support)) return -1;
    if (snprintf(tmp, sizeof tmp, "%s.tmp.%ld", p, (long)getpid()) >= (int)sizeof tmp) return -1;
    mkdir(support, 0700);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, json + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    if (close(fd) != 0 || rename(tmp, p) != 0) { unlink(tmp); return -1; }
    return 0;
}

int wsm_clipin_take(const char *support, const char *dir, int64_t now_ms, wsm_clip_doc *d) {
    char p[1100];
    struct stat st;
    if (!d || clipin_path(p, sizeof p, support) || lstat(p, &st) != 0) return 0;
    memset(d, 0, sizeof *d);
    int ok = 0;
    if (S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= WSM_CLIP_MAX_JSON) {
        int64_t mtime_ms = (int64_t)st.st_mtime * 1000;
        size_t len = 0;
        FILE *f = fopen(p, "rb");
        char buf[WSM_CLIP_MAX_JSON + 1];
        if (f) { len = fread(buf, 1, WSM_CLIP_MAX_JSON, f); fclose(f); }
        // The clock check allows a second of rounding (st_mtime is whole seconds).
        ok = len > 0 && now_ms - mtime_ms <= WSM_CLIPIN_TTL_MS + 1000 && wsm_clip_parse(buf, len, d) == 0 &&
             wsm_clip_files_ok(dir, d);
    }
    unlink(p);
    if (!ok) {
        wsm_clip_prune(dir, NULL);
        memset(d, 0, sizeof *d);
        return -1;
    }
    return 1;
}

// ------------------------------------------------------------------ images

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }

int wsm_dib_from_rgba(const uint8_t *rgba, uint32_t width, uint32_t height, size_t stride, int premultiplied,
                      uint8_t **out, size_t *outlen) {
    if (!rgba || !out || !outlen || width == 0 || height == 0 || width > 65535 || height > 65535) return -1;
    if ((uint64_t)width * height > WSM_CLIP_MAX_PIXELS || stride < (size_t)width * 4) return -1;
    size_t bits = (size_t)width * height * 4, total = 40 + bits;
    uint8_t *o = (uint8_t *)malloc(total);
    if (!o) return -1;
    memset(o, 0, 40);
    put32(o, 40);
    put32(o + 4, width);
    put32(o + 8, height);                   // positive: bottom-up rows
    put16(o + 12, 1);
    put16(o + 14, 32);
    put32(o + 16, 0);                       // BI_RGB
    put32(o + 20, (uint32_t)bits);
    put32(o + 24, 2835); put32(o + 28, 2835);   // 72 dpi
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *s = rgba + (size_t)y * stride;
        uint8_t *d = o + 40 + (size_t)(height - 1 - y) * width * 4;
        for (uint32_t x = 0; x < width; x++, s += 4, d += 4) {
            uint32_t r = s[0], g = s[1], b = s[2], a = s[3];
            if (premultiplied && a < 255) {
                if (a == 0) r = g = b = 0;
                else {
                    r = (r * 255 + a / 2) / a; g = (g * 255 + a / 2) / a; b = (b * 255 + a / 2) / a;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                }
            }
            d[0] = (uint8_t)b; d[1] = (uint8_t)g; d[2] = (uint8_t)r; d[3] = (uint8_t)a;
        }
    }
    *out = o;
    *outlen = total;
    return 0;
}

size_t wsm_dib_bits_offset(const uint8_t *dib, size_t len) {
    if (!dib || len < 40) return 0;
    uint32_t hs = get32(dib);
    if ((hs != 40 && hs != 108 && hs != 124) || len < hs) return 0;
    int32_t w = (int32_t)get32(dib + 4), h = (int32_t)get32(dib + 8);
    uint32_t planes = get16(dib + 12), bpp = get16(dib + 14), comp = get32(dib + 16), used = get32(dib + 32);
    if (w <= 0 || w > 65535 || h == 0 || h < -65535 || h > 65535 || planes != 1) return 0;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return 0;
    if (comp != 0 && comp != 3) return 0;                       // BI_RGB, BI_BITFIELDS
    if (comp == 3 && bpp != 16 && bpp != 32) return 0;
    uint64_t colors = used ? used : (bpp <= 8 ? (1u << bpp) : 0);
    if (colors > 256 || (bpp <= 8 && colors > (1u << bpp))) return 0;
    uint64_t off = hs + (comp == 3 && hs == 40 ? 12 : 0) + colors * 4;
    uint64_t rows = (uint64_t)(h < 0 ? -(int64_t)h : h);
    uint64_t stride = (((uint64_t)w * bpp + 31) / 32) * 4;
    if (off + stride * rows > len || off + stride * rows > (uint64_t)WSM_CLIP_MAX_ITEM) return 0;
    return (size_t)off;
}

int wsm_bmp_from_dib(const uint8_t *dib, size_t len, uint8_t **out, size_t *outlen) {
    size_t off = wsm_dib_bits_offset(dib, len);
    if (!off || !out || !outlen || len > (size_t)WSM_CLIP_MAX_ITEM) return -1;
    uint8_t *o = (uint8_t *)malloc(len + 14);
    if (!o) return -1;
    o[0] = 'B'; o[1] = 'M';
    put32(o + 2, (uint32_t)(len + 14));
    put32(o + 6, 0);
    put32(o + 10, (uint32_t)(off + 14));
    memcpy(o + 14, dib, len);
    *out = o;
    *outlen = len + 14;
    return 0;
}

// ---------------------------------------------------------------- download progress

void wsm_progress_sum(const wsm_progress_item *items, size_t n, int *active, int *permille) {
    long double done = 0, total = 0;
    int known = 0;
    for (size_t i = 0; items && i < n; i++) {
        if (items[i].total <= 0) continue;
        int64_t d = items[i].done < 0 ? 0 : items[i].done;
        if (d > items[i].total) d = items[i].total;
        done += (long double)d;
        total += (long double)items[i].total;
        known++;
    }
    if (active) *active = items ? (int)(n > 1000000 ? 1000000 : n) : 0;
    if (permille) {
        if (!known || total <= 0) *permille = -1;
        else {
            long v = (long)(done * 1000 / total);
            *permille = v < 0 ? 0 : v > 1000 ? 1000 : (int)v;
        }
    }
}

char *wsm_progress_json(int active, int permille, const char *bundle) {
    if (active < 0) return NULL;
    if (permille < -1) permille = -1;
    if (permille > 1000) permille = 1000;
    wsm_buf b;
    wsm_buf_init(&b);
    char num[96];
    snprintf(num, sizeof num, "{\"v\":1,\"active\":%d,\"permille\":%d", active, active ? permille : 0);
    wsm_buf_puts(&b, num);
    if (active && bundle && *bundle && wsm_bundle_valid(bundle)) {
        wsm_buf_puts(&b, ",");
        wsm_buf_json_kv(&b, 0, "bundle", bundle);
    }
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

int wsm_progress_due(wsm_progress_emitter *e, int active, int permille, const char *bundle, int64_t now_ms) {
    if (!e) return 0;
    const char *bn = bundle ? bundle : "";
    if (active <= 0) { active = 0; permille = 0; bn = ""; }
    int due;
    if (!e->sent) due = active > 0;
    else if ((e->active > 0) != (active > 0) || (e->permille < 0) != (permille < 0) || strcmp(e->bundle, bn)) due = 1;
    else if (!active) due = 0;
    else {
        int64_t gap = now_ms - e->last_ms;
        int step = permille - e->permille;
        if (step < 0) step = -step;
        due = gap < 0 || gap >= WSM_PROGRESS_REFRESH_MS ||
              (step >= 10 && gap >= 1000) || ((step || active != e->active) && gap >= 5000);
    }
    if (!due) return 0;
    e->sent = 1; e->active = active; e->permille = permille; e->last_ms = now_ms;
    snprintf(e->bundle, sizeof e->bundle, "%s", bn);
    return 1;
}

int wsm_progress_offer(const char *support, int active, int permille, const char *bundle, int64_t now_ms) {
    char *js = support ? wsm_progress_json(active, permille, bundle) : NULL;
    if (!js) return -1;
    int rc = queue_b64(support, 'P', js, now_ms);
    free(js);
    return rc;
}
