#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "wsm_outbox.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

int64_t wsm_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

int wsm_support_dir(char *out, size_t outlen) {
    const char *o = getenv("WSM_SUPPORT_DIR");
    int n;
    if (o && *o) n = snprintf(out, outlen, "%s", o);
    else {
        const char *h = getenv("HOME");
        if (!h || !*h) return -1;
        n = snprintf(out, outlen, "%s/Library/Application Support/WSM", h);
    }
    return (n > 0 && (size_t)n < outlen) ? 0 : -1;
}

static int mkdir_p(const char *path) {
    char tmp[1024];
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

static int path3(char *out, size_t n, const char *a, const char *b, const char *c) {
    int k = c ? snprintf(out, n, "%s/%s/%s", a, b, c) : snprintf(out, n, "%s/%s", a, b);
    return (k > 0 && (size_t)k < n) ? 0 : -1;
}

int wsm_outbox_prepare(const char *support) {
    char p[1024];
    if (path3(p, sizeof p, support, "outbox/sent", NULL) || mkdir_p(p)) return -1;
    if (path3(p, sizeof p, support, "outbox/inflight", NULL) || mkdir_p(p)) return -1;
    return 0;
}

int wsm_id_valid(const char *id) {
    size_t n = id ? strlen(id) : 0;
    if (n == 0 || n > 64 || strcmp(id, ".") == 0 || strcmp(id, "..") == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

int wsm_outbox_kind_valid(char kind) {
    return kind == 'N' || kind == 'U' || kind == 'A' || kind == 'M' || kind == 'L' || kind == 'B' || kind == 'D' || kind == 'P' || kind == 'G';
}

int wsm_line_valid(const char *line, size_t len) {
    if (len < 3 || len > WSM_OUTBOX_MAX_LINE) return 0;
    if (!wsm_outbox_kind_valid(line[0]) || line[1] != ' ') return 0;
    if (line[0] == 'A' && len < 6) return 0;          // "A 0" / "A 1" are the reporter's own setup flag
    if ((len - 2) % 4 != 0) return 0;
    for (size_t i = 2; i < len; i++) {
        char c = line[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=')) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------- directory listing

typedef struct { char **v; size_t n, cap; } names;

static void names_free(names *s) { for (size_t i = 0; i < s->n; i++) free(s->v[i]); free(s->v); s->v = NULL; s->n = s->cap = 0; }

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int has_suffix(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

// Sorted names in dir that end with suffix (or contain ".line." when suffix is NULL: inflight).
static int list_dir(const char *dir, const char *suffix, names *out) {
    out->v = NULL; out->n = out->cap = 0;
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name;
        if (nm[0] == '.') continue;
        if (suffix ? !has_suffix(nm, suffix) : !strstr(nm, ".line.")) continue;
        if (out->n == out->cap) {
            size_t cap = out->cap ? out->cap * 2 : 32;
            char **v = (char **)realloc(out->v, cap * sizeof *v);
            if (!v) break;
            out->v = v; out->cap = cap;
        }
        char *dup = strdup(nm);
        if (!dup) break;
        out->v[out->n++] = dup;
    }
    closedir(d);
    if (out->n) qsort(out->v, out->n, sizeof *out->v, cmp_names);
    return 0;
}

// Parses "<ms>-<pid>-<seq>-<kind>[-<id>].line[...]". Returns 0 on success.
static int parse_name(const char *nm, int64_t *ms, char *kind, char *id, size_t idlen) {
    char *end;
    long long t = strtoll(nm, &end, 10);
    if (end == nm || *end != '-') return -1;
    const char *p = end + 1;
    strtol(p, &end, 10); if (end == p || *end != '-') return -1;          // pid
    p = end + 1;
    strtol(p, &end, 10); if (end == p || *end != '-') return -1;          // seq
    p = end + 1;
    if (!wsm_outbox_kind_valid(*p)) return -1;
    *kind = *p++;
    id[0] = 0;
    if (*p == '-') {
        p++;
        const char *dot = strstr(p, ".line");
        if (!dot || (size_t)(dot - p) >= idlen) return -1;
        memcpy(id, p, (size_t)(dot - p)); id[dot - p] = 0;
        if (!wsm_id_valid(id)) return -1;
    } else if (strncmp(p, ".line", 5) != 0) return -1;
    *ms = t;
    return 0;
}

static int64_t ttl_ms(char kind) {
    switch (kind) {
        case 'N': return WSM_TTL_NOTIFY_MS;
        case 'A': return WSM_TTL_APPS_MS;
        case 'M': return WSM_TTL_MENU_MS;
        case 'B': case 'D': return WSM_TTL_CLIP_MS;
        case 'P': return WSM_TTL_PROGRESS_MS;
        case 'G': return WSM_TTL_WATCHDOG_MS;
        default: return WSM_TTL_URL_MS;              // U, L
    }
}

// ---------------------------------------------------------------- write side

static int write_file_atomic(const char *dir, const char *final_name, const char *data, size_t len) {
    char tmp[1100], fin[1100];
    if (snprintf(tmp, sizeof tmp, "%s/.tmp-%ld-%s", dir, (long)getpid(), final_name) >= (int)sizeof tmp) return -1;
    if (snprintf(fin, sizeof fin, "%s/%s", dir, final_name) >= (int)sizeof fin) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    if (close(fd) != 0 || rename(tmp, fin) != 0) { unlink(tmp); return -1; }
    return 0;
}

int wsm_outbox_put(const char *support, char kind, const char *id, const char *line, int64_t now_ms) {
    static unsigned seq;
    char dir[1024], name[200];
    size_t len = strlen(line);
    if (!wsm_outbox_kind_valid(kind) || line[0] != kind || !wsm_line_valid(line, len)) return -1;
    if (kind == 'N' && !wsm_id_valid(id)) return -1;
    if (wsm_outbox_prepare(support) || path3(dir, sizeof dir, support, "outbox", NULL)) return -1;
    if (kind == 'N') snprintf(name, sizeof name, "%013lld-%ld-%u-N-%s.line", (long long)now_ms, (long)getpid(), seq++, id);
    else snprintf(name, sizeof name, "%013lld-%ld-%u-%c.line", (long long)now_ms, (long)getpid(), seq++, kind);
    if (write_file_atomic(dir, name, line, len)) return -1;
    names q;
    // A (running apps), M (menu bar), B (clipboard offer), D (drag offer), P (download progress) and
    // G (watchdog state) are snapshots: only the newest one is worth sending, so the older ones still
    // waiting are dropped.
    if ((kind == 'A' || kind == 'M' || kind == 'B' || kind == 'D' || kind == 'P' || kind == 'G') && list_dir(dir, ".line", &q) == 0) {
        for (size_t i = 0; i < q.n; i++) {
            char k, qid[80], p[1300];
            int64_t ms;
            if (strcmp(q.v[i], name) == 0 || parse_name(q.v[i], &ms, &k, qid, sizeof qid) || k != kind) continue;
            snprintf(p, sizeof p, "%s/%s", dir, q.v[i]);
            unlink(p);
        }
        names_free(&q);
    }
    // Bound the queue: a host that never connects must not fill the guest's disk.
    if (list_dir(dir, ".line", &q) == 0) {
        for (size_t i = 0; q.n - i > WSM_OUTBOX_MAX_FILES; i++) {
            char p[1300];
            snprintf(p, sizeof p, "%s/%s", dir, q.v[i]);
            unlink(p);
        }
        names_free(&q);
    }
    return 0;
}

// ---------------------------------------------------------------- read side

static int pid_alive(long pid) { return pid > 0 && (kill((pid_t)pid, 0) == 0 || errno == EPERM); }

void wsm_outbox_recover(const char *support, int64_t now_ms) {
    char dir[1024], infl[1024], sent[1024];
    if (wsm_outbox_prepare(support)) return;
    path3(dir, sizeof dir, support, "outbox", NULL);
    path3(infl, sizeof infl, support, "outbox/inflight", NULL);
    path3(sent, sizeof sent, support, "outbox/sent", NULL);
    names l;
    if (list_dir(infl, NULL, &l) == 0) {             // "<name>.line.<pid>"
        for (size_t i = 0; i < l.n; i++) {
            char *dot = strrchr(l.v[i], '.');
            long owner = dot ? strtol(dot + 1, NULL, 10) : 0;
            if (pid_alive(owner) && owner != (long)getpid()) continue;
            char from[1300], to[1300];
            snprintf(from, sizeof from, "%s/%s", infl, l.v[i]);
            *dot = 0;                                  // back to "<name>.line"
            snprintf(to, sizeof to, "%s/%s", dir, l.v[i]);
            rename(from, to);
        }
        names_free(&l);
    }
    if (list_dir(sent, ".line", &l) == 0) {           // "<original name>" kept as is
        for (size_t i = 0; i < l.n; i++) {
            char p[1300], to[1300], kind, id[80];
            int64_t ms;
            snprintf(p, sizeof p, "%s/%s", sent, l.v[i]);
            if (parse_name(l.v[i], &ms, &kind, id, sizeof id) || now_ms - ms > ttl_ms(kind) || now_ms < ms - 60000) { unlink(p); continue; }
            // Sent recently: give the host time to acknowledge before sending it again (the
            // one-shot `pump` runs every few seconds; its mtime is when it was last sent).
            struct stat st;
            if (stat(p, &st) == 0) {
                int64_t sent_ms = (int64_t)st.st_mtime * 1000;
                if (now_ms >= sent_ms && now_ms - sent_ms < WSM_RESEND_MS) continue;
            }
            snprintf(to, sizeof to, "%s/%s", dir, l.v[i]);
            rename(p, to);
        }
        names_free(&l);
    }
}

static char *read_small(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = (char *)malloc(WSM_OUTBOX_MAX_LINE + 2);
    size_t n = buf ? fread(buf, 1, WSM_OUTBOX_MAX_LINE + 1, f) : 0;
    fclose(f);
    if (!buf) return NULL;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    buf[n] = 0;
    *len = n;
    return buf;
}

int wsm_outbox_drain(const char *support, FILE *out, int64_t now_ms) {
    char dir[1024], infl[1024], sent[1024];
    if (wsm_outbox_prepare(support)) return 0;
    path3(dir, sizeof dir, support, "outbox", NULL);
    path3(infl, sizeof infl, support, "outbox/inflight", NULL);
    path3(sent, sizeof sent, support, "outbox/sent", NULL);
    names q;
    if (list_dir(dir, ".line", &q)) return 0;
    int written = 0;
    for (size_t i = 0; i < q.n; i++) {
        char src[1300], claimed[1400], kind, id[80];
        int64_t ms;
        snprintf(src, sizeof src, "%s/%s", dir, q.v[i]);
        if (parse_name(q.v[i], &ms, &kind, id, sizeof id)) { unlink(src); continue; }   // foreign file
        snprintf(claimed, sizeof claimed, "%s/%s.%ld", infl, q.v[i], (long)getpid());
        if (rename(src, claimed) != 0) continue;     // another bridge took it
        if (now_ms - ms > ttl_ms(kind) || now_ms < ms - 60000) { unlink(claimed); continue; }
        size_t len = 0;
        char *line = read_small(claimed, &len);
        if (!line || !wsm_line_valid(line, len) || line[0] != kind) { free(line); unlink(claimed); continue; }
        int ok = fwrite(line, 1, len, out) == len && fputc('\n', out) != EOF && fflush(out) == 0;
        free(line);
        if (!ok) {                                   // host gone: keep the line for the next bridge
            rename(claimed, src);
            names_free(&q);
            return -1;
        }
        written++;
        if (kind == 'N') {
            char keep[1300];
            snprintf(keep, sizeof keep, "%s/%s", sent, q.v[i]);
            if (rename(claimed, keep) == 0) utimes(keep, NULL);   // mtime = last sent
        } else unlink(claimed);
    }
    names_free(&q);
    return written;
}

int wsm_outbox_ack(const char *support, const char *id) {
    if (!wsm_id_valid(id)) return -1;
    // sent/ normally; the queue too, for an ACK that arrives after recover put the line back.
    static const char *const where[] = { "outbox/sent", "outbox" };
    int found = 1;
    for (size_t w = 0; w < sizeof where / sizeof where[0]; w++) {
        char dir[1024];
        if (path3(dir, sizeof dir, support, where[w], NULL)) return -1;
        names l;
        if (list_dir(dir, ".line", &l)) continue;
        for (size_t i = 0; i < l.n; i++) {
            char kind, nid[80], p[1300];
            int64_t ms;
            if (parse_name(l.v[i], &ms, &kind, nid, sizeof nid) || kind != 'N' || strcmp(nid, id) != 0) continue;
            snprintf(p, sizeof p, "%s/%s", dir, l.v[i]);
            if (unlink(p) == 0) found = 0;
        }
        names_free(&l);
    }
    return found;
}

// "Is a host listening?" marker: <support>/host-seen, its mtime is the last time a bridge/drain ran.
int wsm_host_seen_touch(const char *support) {
    char p[1100];
    if (path3(p, sizeof p, support, "host-seen", NULL)) return -1;
    int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    int rc = futimens(fd, NULL);
    close(fd);
    return rc;
}

int64_t wsm_host_seen_age_ms(const char *support, int64_t now_ms) {
    char p[1100];
    struct stat st;
    if (path3(p, sizeof p, support, "host-seen", NULL) || lstat(p, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    int64_t t = (int64_t)st.st_mtime * 1000;
    return now_ms > t ? now_ms - t : 0;
}
