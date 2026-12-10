#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "wsm_apps.h"
#include "wsm_b64.h"
#include "wsm_json.h"
#include "wsm_outbox.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static void seterr(char *err, size_t n, const char *msg) { if (err && n) snprintf(err, n, "%s", msg); }

int wsm_bundle_valid(const char *b) {
    size_t n = b ? strlen(b) : 0;
    if (n == 0 || n > 255 || b[0] == '.' || b[0] == '-') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = b[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

int wsm_bundle_quit_protected(const char *b) {
    static const char *const keep[] = {
        "com.apple.dock", "com.apple.finder", "com.apple.loginwindow", "com.apple.systemuiserver",
        "com.apple.controlcenter", "com.apple.notificationcenterui", "com.apple.WindowManager",
        "com.apple.Spotlight", "com.apple.TextInputMenuAgent", "com.apple.wallpaper.agent",
        "com.apple.universalaccessAuthWarn", "com.apple.SetupAssistant", "com.wsm.apps",
    };
    if (!b) return 1;
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
        if (strcasecmp(b, keep[i]) == 0) return 1;
    return 0;
}

// ------------------------------------------------------------------ A payload

static int ci_cmp(const char *a, const char *b) {
    a = a ? a : ""; b = b ? b : "";
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y || !x) return x - y;
    }
}

static int app_cmp(const void *pa, const void *pb) {
    const wsm_app_info *a = *(const wsm_app_info *const *)pa, *b = *(const wsm_app_info *const *)pb;
    if (a->policy != b->policy) return a->policy - b->policy;
    int c = ci_cmp(a->name, b->name);
    if (c) return c;
    c = strcmp(a->bundle ? a->bundle : "", b->bundle ? b->bundle : "");
    if (c) return c;
    return a->pid < b->pid ? -1 : a->pid > b->pid;
}

static void kv_str(wsm_buf *b, const char *key, const char *v, size_t max) {
    size_t n = v ? strlen(v) : 0;
    if (n > max) n = max;
    wsm_buf_puts(b, ",\""); wsm_buf_puts(b, key); wsm_buf_puts(b, "\":");
    wsm_buf_json_string(b, v ? v : "", n);
}
static void kv_int(wsm_buf *b, const char *key, long v) {
    char t[40];
    snprintf(t, sizeof t, ",\"%s\":%ld", key, v);
    wsm_buf_puts(b, t);
}
static void kv_bool(wsm_buf *b, const char *key, int v) {
    wsm_buf_puts(b, ",\""); wsm_buf_puts(b, key); wsm_buf_puts(b, v ? "\":true" : "\":false");
}

char *wsm_apps_json(const wsm_app_info *apps, size_t n) {
    static const char *const pol[] = { "regular", "accessory", "prohibited" };
    const wsm_app_info **v = (const wsm_app_info **)malloc((n ? n : 1) * sizeof *v);
    if (!v) return NULL;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (!wsm_bundle_valid(apps[i].bundle) || apps[i].pid <= 0) continue;
        if (apps[i].policy < 0 || apps[i].policy > 2) continue;
        v[m++] = &apps[i];
    }
    if (m) qsort(v, m, sizeof *v, app_cmp);
    if (m > WSM_APPS_MAX) m = WSM_APPS_MAX;
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1,\"apps\":[");
    for (size_t i = 0; i < m; i++) {
        const wsm_app_info *a = v[i];
        wsm_buf_puts(&b, i ? ",{\"bundle\":" : "{\"bundle\":");
        wsm_buf_json_string(&b, a->bundle, strlen(a->bundle));
        kv_str(&b, "name", a->name && *a->name ? a->name : a->bundle, 256);
        kv_int(&b, "pid", a->pid);
        wsm_buf_puts(&b, ",\"policy\":\""); wsm_buf_puts(&b, pol[a->policy]); wsm_buf_puts(&b, "\"");
        kv_bool(&b, "hidden", a->hidden);
        kv_bool(&b, "active", a->active);
        kv_int(&b, "windows", a->windows < 0 ? -1 : a->windows);
        kv_str(&b, "badge", a->badge, 32);
        kv_str(&b, "icon", a->icon, 1024);
        kv_str(&b, "path", a->path, 1024);
        wsm_buf_puts(&b, "}");
    }
    wsm_buf_puts(&b, "]}");
    free(v);
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

// ------------------------------------------------------------------ M payload

static void menu_items(wsm_buf *b, const wsm_menu_node *items, size_t n, int depth, size_t *budget, int *truncated) {
    wsm_buf_puts(b, "[");
    int first = 1;
    for (size_t i = 0; i < n; i++) {
        if (*budget == 0) { *truncated = 1; break; }
        (*budget)--;
        const wsm_menu_node *it = &items[i];
        wsm_buf_puts(b, first ? "{" : ",{");
        first = 0;
        size_t tl = it->title ? strlen(it->title) : 0;
        wsm_buf_puts(b, "\"title\":");
        wsm_buf_json_string(b, it->title ? it->title : "", tl > 200 ? 200 : tl);
        kv_bool(b, "enabled", it->enabled);
        if (it->separator) kv_bool(b, "separator", 1);
        if (it->key && *it->key) kv_str(b, "key", it->key, 8);
        if (it->mods) kv_int(b, "mods", it->mods & 15);
        if (it->nkids) {
            if (depth + 1 >= WSM_MENU_MAX_DEPTH) *truncated = 1;
            else {
                wsm_buf_puts(b, ",\"items\":");
                menu_items(b, it->kids, it->nkids, depth + 1, budget, truncated);
            }
        }
        wsm_buf_puts(b, "}");
    }
    wsm_buf_puts(b, "]");
}

char *wsm_menubar_json(const char *bundle, const char *name, long pid, int ax_ok,
                       const wsm_menu_node *items, size_t n, size_t max_nodes) {
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1,\"bundle\":");
    const char *bd = wsm_bundle_valid(bundle) ? bundle : "";
    wsm_buf_json_string(&b, bd, strlen(bd));
    kv_str(&b, "name", name, 256);
    kv_int(&b, "pid", pid > 0 ? pid : 0);
    kv_bool(&b, "ax", ax_ok);
    size_t budget = max_nodes && max_nodes < WSM_MENU_MAX_NODES ? max_nodes : WSM_MENU_MAX_NODES;
    int truncated = 0;
    wsm_buf_puts(&b, ",\"items\":");
    if (ax_ok) menu_items(&b, items, n, 0, &budget, &truncated);
    else wsm_buf_puts(&b, "[]");
    if (truncated) kv_bool(&b, "truncated", 1);
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

// ------------------------------------------------------------------ emission

void wsm_emitter_free(wsm_emitter *e) { free(e->last); e->last = NULL; e->last_ms = 0; }

int wsm_emit_snapshot(const char *support, wsm_emitter *e, char kind, const char *json,
                      int64_t now_ms, int64_t refresh_ms, int force) {
    if (!json || (kind != 'A' && kind != 'M')) return -1;
    int same = e->last && strcmp(e->last, json) == 0;
    int stale = refresh_ms > 0 && (now_ms - e->last_ms >= refresh_ms || now_ms < e->last_ms);
    if (same && !force && !stale) return 0;
    size_t jl = strlen(json);
    char *line = (char *)malloc(wsm_b64_encoded_len(jl) + 3);
    if (!line) return -1;
    line[0] = kind; line[1] = ' ';
    wsm_b64_encode(json, jl, line + 2);
    int rc = wsm_outbox_put(support, kind, NULL, line, now_ms);
    free(line);
    if (rc != 0) return -1;
    if (!same) {
        char *d = strdup(json);
        if (!d) return -1;
        free(e->last); e->last = d;
    }
    e->last_ms = now_ms;
    return 1;
}

size_t wsm_parse_badge(const char *s, char *out, size_t outlen) {
    if (!outlen) return 0;
    out[0] = 0;
    const char *p = s ? strstr(s, "\"label\"=\"") : NULL;
    if (!p) return 0;
    p += 9;
    size_t n = 0;
    for (; *p && *p != '"' && *p != '\n'; p++) {
        char c = *p;
        if (c == '\\' && p[1]) c = *++p;
        if ((unsigned char)c < 0x20) continue;
        if (n + 1 < outlen) out[n++] = c;
    }
    if (*p != '"') { out[0] = 0; return 0; }   // unterminated: not trusted
    out[n] = 0;
    return n;
}

// ------------------------------------------------------------------ files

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
    char tmp[1200];
    if (snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof tmp) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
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

static int touch(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    int rc = futimens(fd, NULL);
    close(fd);
    return rc;
}

// ------------------------------------------------------------------ command spool

static int verb_known(const char *v, int *needs_bundle) {
    if (!v) return 0;
    if (!strcmp(v, "ACTIVATE") || !strcmp(v, "QUIT") || !strcmp(v, "HIDE")) { *needs_bundle = 1; return 1; }
    if (!strcmp(v, "SYNC")) { *needs_bundle = 0; return 1; }
    return 0;
}

int wsm_appcmd_put(const char *support, const char *verb, const char *bundle, int64_t now_ms) {
    static unsigned seq;
    int nb = 0;
    if (!verb_known(verb, &nb)) return -1;
    if (nb && !wsm_bundle_valid(bundle)) return -1;
    if (nb && !strcmp(verb, "QUIT") && wsm_bundle_quit_protected(bundle)) return -1;
    char dir[1100], path[1300], body[300];
    if (snprintf(dir, sizeof dir, "%s/apps-cmd", support) >= (int)sizeof dir || mkdir_p(dir)) return -1;
    snprintf(path, sizeof path, "%s/%013lld-%ld-%u.cmd", dir, (long long)now_ms, (long)getpid(), seq++);
    int bl = snprintf(body, sizeof body, "%s%s%s\n", verb, nb ? " " : "", nb ? bundle : "");
    if (write_atomic(path, body, (size_t)bl)) return -1;
    // Bound the spool: an agent that never runs must not let commands pile up.
    DIR *d = opendir(dir);
    if (d) {
        char *names[WSM_APPCMD_MAX_FILES + 64];
        size_t k = 0;
        struct dirent *e;
        while ((e = readdir(d)) && k < sizeof names / sizeof names[0])
            if (strstr(e->d_name, ".cmd") && e->d_name[0] != '.') names[k++] = strdup(e->d_name);
        closedir(d);
        for (size_t i = 0; i < k; i++)
            for (size_t j = i + 1; j < k; j++)
                if (names[i] && names[j] && strcmp(names[i], names[j]) > 0) { char *t = names[i]; names[i] = names[j]; names[j] = t; }
        for (size_t i = 0; i < k; i++) {
            if (names[i] && k - i > WSM_APPCMD_MAX_FILES) {
                char p[1400];
                snprintf(p, sizeof p, "%s/%s", dir, names[i]);
                unlink(p);
            }
            free(names[i]);
        }
    }
    return 0;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int wsm_appcmd_take(const char *support, int64_t now_ms,
                    void (*fn)(const char *verb, const char *bundle, void *ctx), void *ctx) {
    char dir[1100];
    if (snprintf(dir, sizeof dir, "%s/apps-cmd", support) >= (int)sizeof dir) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    char **names = NULL;
    size_t k = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.' || l < 5 || strcmp(e->d_name + l - 4, ".cmd") != 0) continue;
        if (k == cap) {
            cap = cap ? cap * 2 : 16;
            char **v = (char **)realloc(names, cap * sizeof *v);
            if (!v) break;
            names = v;
        }
        if (!(names[k] = strdup(e->d_name))) break;
        k++;
    }
    closedir(d);
    if (k) qsort(names, k, sizeof *names, cmp_str);
    int ran = 0;
    for (size_t i = 0; i < k; i++) {
        char p[1400], buf[400];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        long long ms = strtoll(names[i], NULL, 10);
        FILE *f = fopen(p, "rb");
        size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
        if (f) fclose(f);
        if (unlink(p) != 0) continue;                 // another agent took it
        buf[n] = 0;
        if (now_ms - ms > WSM_APPCMD_TTL_MS || now_ms < ms - 60000) continue;
        char *nl = strchr(buf, '\n');
        if (!nl) continue;
        *nl = 0;
        char *sp = strchr(buf, ' ');
        const char *bundle = "";
        if (sp) { *sp = 0; bundle = sp + 1; }
        int nb = 0;
        if (!verb_known(buf, &nb) || (nb && !wsm_bundle_valid(bundle)) || (!nb && *bundle)) continue;
        fn(buf, bundle, ctx);
        ran++;
    }
    for (size_t i = 0; i < k; i++) free(names[i]);
    free(names);
    return ran;
}

int wsm_apps_agent_touch(const char *support) {
    char p[1100];
    if (snprintf(p, sizeof p, "%s/apps-agent.alive", support) >= (int)sizeof p) return -1;
    return touch(p);
}

int64_t wsm_apps_agent_age_ms(const char *support, int64_t now_ms) {
    char p[1100];
    struct stat st;
    if (snprintf(p, sizeof p, "%s/apps-agent.alive", support) >= (int)sizeof p || lstat(p, &st) != 0) return -1;
    int64_t t = (int64_t)st.st_mtime * 1000;
    return now_ms > t ? now_ms - t : 0;
}

// ------------------------------------------------------------------ W (host windows, for Companion)

int wsm_hostwin_store(const char *support, const char *json, size_t len) {
    if (!json || len == 0 || len > WSM_HOSTWIN_MAX || memchr(json, 0, len)) return -1;
    char err[80];
    wj *v = wj_parse(json, len, err, sizeof err);
    if (!v) return -1;
    const wj *ver = wj_get(v, "v");
    int ok = v->t == WJ_OBJ && ver && ver->t == WJ_NUM && ver->n == 1;
    wj_free(v);
    if (!ok) return -1;
    char p[1100];
    if (snprintf(p, sizeof p, "%s/host-windows.json", support) >= (int)sizeof p || mkdir_p(support)) return -1;
    return write_atomic(p, json, len);
}

// ------------------------------------------------------------------ L lines

int wsm_shared_root(char *out, size_t outlen) {
    const char *o = getenv("WSM_SHARED_ROOT");
    int n;
    if (o && *o) n = snprintf(out, outlen, "%s", o);
    else {
        const char *h = getenv("HOME");
        if (!h || !*h) return -1;
        n = snprintf(out, outlen, "%s/Windows", h);
    }
    if (n <= 0 || (size_t)n >= outlen) return -1;
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return 0;
}

// realpath of path is strictly inside realpath of root. Fills resolved (PATH_MAX).
static int under_root(const char *path, char *resolved) {
    char root[PATH_MAX], rr[PATH_MAX];
    if (wsm_shared_root(root, sizeof root) || !realpath(root, rr) || !realpath(path, resolved)) return 0;
    size_t n = strlen(rr);
    return strncmp(resolved, rr, n) == 0 && resolved[n] == '/' && resolved[n + 1];
}

static int url_ok(const char *u) {
    static const char *const ok[] = { "http://", "https://", "mailto:", "tel:" };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (strncasecmp(u, ok[i], strlen(ok[i])) == 0) return strlen(u) > strlen(ok[i]);
    return 0;
}

static int printable_utf8(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) if (*p < 0x20 || *p == 0x7f) return 0;
    return 1;
}

int wsm_launch_put(const char *support, const char *kind, const char *target, int64_t now_ms,
                   char *err, size_t errlen) {
    if (!kind || !target || !*target) { seterr(err, errlen, "nothing to launch"); return -1; }
    size_t tl = strlen(target);
    if (tl > 4096 || !printable_utf8(target)) { seterr(err, errlen, "target too long or not printable"); return -1; }
    char resolved[PATH_MAX];
    const char *send = target;
    if (!strcmp(kind, "file") || !strcmp(kind, "folder")) {
        struct stat st;
        if (target[0] != '/' || !under_root(target, resolved)) { seterr(err, errlen, "not inside the shared Windows folders"); return -1; }
        if (stat(resolved, &st) != 0) { seterr(err, errlen, "no such file"); return -1; }
        if (!strcmp(kind, "file") ? !S_ISREG(st.st_mode) : !S_ISDIR(st.st_mode)) { seterr(err, errlen, "wrong kind for this path"); return -1; }
        send = resolved;
    } else if (!strcmp(kind, "url")) {
        if (!url_ok(target) || tl > 2048) { seterr(err, errlen, "only http, https, mailto and tel links"); return -1; }
    } else if (!strcmp(kind, "app") || !strcmp(kind, "window")) {   // ids the host listed in W
        if (tl > 512) { seterr(err, errlen, "id too long"); return -1; }
    } else { seterr(err, errlen, "unknown kind"); return -1; }
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"v\":1");
    wsm_buf_json_kv(&b, 1, "kind", kind);
    wsm_buf_json_kv(&b, 1, "target", send);
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); seterr(err, errlen, "out of memory"); return -1; }
    char *line = (char *)malloc(wsm_b64_encoded_len(b.len) + 3);
    if (!line) { wsm_buf_free(&b); seterr(err, errlen, "out of memory"); return -1; }
    line[0] = 'L'; line[1] = ' ';
    wsm_b64_encode(b.p, b.len, line + 2);
    wsm_buf_free(&b);
    int rc = wsm_outbox_put(support, 'L', NULL, line, now_ms);
    free(line);
    if (rc) seterr(err, errlen, "cannot queue the request");
    return rc;
}

static char *read_all(const char *path, size_t max, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = (char *)malloc(max + 1);
    size_t n = buf ? fread(buf, 1, max + 1, f) : 0;
    fclose(f);
    if (!buf || n > max) { free(buf); return NULL; }
    buf[n] = 0; *len = n;
    return buf;
}

static int copy_file(const char *from, const char *to) {
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0) { if (errno == EINTR) continue; rc = -1; break; }
        if (r == 0) break;
        for (ssize_t off = 0; off < r;) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) { if (errno == EINTR) continue; rc = -1; break; }
            off += w;
        }
        if (rc) break;
    }
    close(in);
    if (close(out) != 0) rc = -1;
    if (rc) unlink(to);
    return rc;
}

int wsm_open_on_windows(const char *support, const char *path, int64_t now_ms, char *err, size_t errlen) {
    char resolved[PATH_MAX];
    struct stat st;
    if (!path || !realpath(path, resolved) || stat(resolved, &st) != 0) { seterr(err, errlen, "no such file"); return -1; }
    char tmp[PATH_MAX];
    if (under_root(resolved, tmp))
        return wsm_launch_put(support, S_ISDIR(st.st_mode) ? "folder" : "file", resolved, now_ms, err, errlen);
    if (!S_ISREG(st.st_mode)) { seterr(err, errlen, "only files can be copied to Windows; folders must be in the shared folders"); return -1; }
    // Copy into the folder the host named (a Windows folder seen through the share).
    char hp[1100];
    snprintf(hp, sizeof hp, "%s/host-windows.json", support);
    size_t hl = 0;
    char *hj = read_all(hp, WSM_HOSTWIN_MAX, &hl);
    if (!hj) { seterr(err, errlen, "Windows has not told the Mac its folders yet (is WSM running?)"); return -1; }
    char perr[80];
    wj *v = wj_parse(hj, hl, perr, sizeof perr);
    free(hj);
    const char *ob = v ? wj_str(wj_get(wj_get(v, "folders"), "mac_outbox")) : NULL;
    char dest_dir[PATH_MAX];
    int okdir = ob && *ob == '/' && snprintf(dest_dir, sizeof dest_dir, "%s", ob) < (int)sizeof dest_dir;
    wj_free(v);
    if (!okdir) { seterr(err, errlen, "Windows did not name a folder for files from the Mac"); return -1; }
    mkdir_p(dest_dir);
    if (!under_root(dest_dir, tmp)) { seterr(err, errlen, "the folder for files from the Mac is not shared"); return -1; }
    const char *base = strrchr(resolved, '/');
    base = base ? base + 1 : resolved;
    char dst[PATH_MAX];
    const char *dot = strrchr(base, '.');
    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    for (int i = 1; i < 1000; i++) {
        int n = i == 1 ? snprintf(dst, sizeof dst, "%s/%s", tmp, base)
                       : snprintf(dst, sizeof dst, "%s/%.*s (%d)%s", tmp, (int)stem, base, i, dot && dot != base ? dot : "");
        if (n <= 0 || n >= (int)sizeof dst) { seterr(err, errlen, "path too long"); return -1; }
        if (copy_file(resolved, dst) == 0) return wsm_launch_put(support, "file", dst, now_ms, err, errlen);
        if (errno != EEXIST) { seterr(err, errlen, "could not copy the file to Windows"); return -1; }
    }
    seterr(err, errlen, "no free file name");
    return -1;
}
