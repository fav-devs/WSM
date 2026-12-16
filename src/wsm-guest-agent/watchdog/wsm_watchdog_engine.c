// The watchdog (wsm-agent watchdog), the daemon's state machine. See wsm_watchdog_engine.h and docs/guest-watchdog.md.
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "wsm_watchdog_engine.h"
#include "../common/wsm_b64.h"
#include "../common/wsm_outbox.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REPORT_MAX_BYTES (4u * 1024u * 1024u)   // a report is read up to this size (the cause is near the top)
#define REPORT_SETTLE_S 2                        // a report younger than this may still be being written
#define REPORT_RETRY_S 120                       // an unreadable report is tried again for this long
#define STATE_MIN_GAP_S 120                      // state.json / G: a changed summary at most this often ...
#define STATE_EVERY_S 300                        // ... and state.json at least this often
#define HOST_EVERY_S 600                         // G at least this often (the host shows its age)

// ---------------------------------------------------------------- files

int wd_mkdirs(const char *path) {
    char p[1100];
    if (snprintf(p, sizeof p, "%s", path) >= (int)sizeof p) return -1;
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(p, 0700) != 0 && errno != EEXIST) return -1;
        *s = '/';
    }
    if (mkdir(p, 0700) != 0 && errno != EEXIST) return -1;
    return 0;
}

char *wd_read_file(const char *path, size_t max, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap + 1);
    while (b) {
        if (n == cap) {
            if (cap >= max) break;
            cap = cap * 2 > max ? max : cap * 2;
            char *nb = realloc(b, cap + 1);
            if (!nb) { free(b); b = NULL; break; }
            b = nb;
        }
        ssize_t r = read(fd, b + n, cap - n);
        if (r < 0) { if (errno == EINTR) continue; free(b); b = NULL; break; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    if (!b) return NULL;
    b[n] = 0;
    if (len) *len = n;
    return b;
}

int wd_write_atomic(const char *path, const char *data, size_t len) {
    char tmp[1200];
    if (snprintf(tmp, sizeof tmp, "%s.tmp-%ld", path, (long)getpid()) >= (int)sizeof tmp) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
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

// Copies a string, cut to fit (no warning about the cut: it is intended).
static void cpy(char *d, size_t n, const char *s) {
    size_t l = strlen(s);
    if (!n) return;
    if (l >= n) l = n - 1;
    memcpy(d, s, l);
    d[l] = 0;
}

static void path_in(const wd_engine *e, const char *name, char *out, size_t n) { snprintf(out, n, "%s/%s", e->dir, name); }

static void logf_(wd_engine *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(wd_engine *e, const char *fmt, ...) {
    if (!e->ops.log) return;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    e->ops.log(e->ops.ctx, line);
}

// history.jsonl: one line appended; rotated to history.1.jsonl first when it outgrew history_max_kb.
static void history_append(wd_engine *e, const char *line) {
    char h[1200], h1[1200];
    path_in(e, "history.jsonl", h, sizeof h);
    path_in(e, "history.1.jsonl", h1, sizeof h1);
    struct stat st;
    if (stat(h, &st) == 0 && st.st_size > (off_t)e->cfg.history_max_kb * 1024) rename(h, h1);
    int fd = open(h, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) { logf_(e, "history: cannot open %s: %s", h, strerror(errno)); return; }
    size_t l = strlen(line);
    char *buf = malloc(l + 2);
    if (buf) {
        memcpy(buf, line, l);
        buf[l] = '\n';
        // one write per line: O_APPEND keeps lines whole even with another writer
        if (write(fd, buf, l + 1) != (ssize_t)(l + 1)) logf_(e, "history: write failed: %s", strerror(errno));
        free(buf);
    }
    close(fd);
}

static void save_text(wd_engine *e, const char *name, char *text) {
    char p[1200];
    if (!text) return;
    path_in(e, name, p, sizeof p);
    if (wd_write_atomic(p, text, strlen(text))) logf_(e, "cannot write %s: %s", p, strerror(errno));
    free(text);
}

// ---------------------------------------------------------------- init

int wd_engine_reload(wd_engine *e, int force) {
    struct stat st;
    int64_t m = stat(e->conf_path, &st) == 0 ? (int64_t)st.st_mtime : -1;
    if (!force && m == e->conf_mtime) return 0;
    e->conf_mtime = m;
    wd_config_default(&e->cfg);
    size_t n;
    char *t = wd_read_file(e->conf_path, 64 * 1024, &n);
    if (t) { wd_config_parse(&e->cfg, t, n); free(t); }
    e->st.loop_window_s = e->cfg.loop_window_s;
    e->st.load_threshold = wd_load_threshold(&e->cfg, e->ncpu);
    return 1;
}

int wd_engine_init(wd_engine *e, const wd_ops *ops, const char *support, const char *const *report_dirs, size_t ndirs,
                   int uid, int ncpu, int64_t boot_s, int64_t now_s) {
    memset(e, 0, sizeof *e);
    e->ops = *ops;
    e->uid = uid;
    e->ncpu = ncpu > 0 ? ncpu : 1;
    e->pid = (int)getpid();
    e->started = now_s;
    cpy(e->support, sizeof e->support, support);
    snprintf(e->dir, sizeof e->dir, "%s/watchdog", support);
    for (size_t i = 0; i < ndirs && i < WD_MAX_DIRS; i++) cpy(e->reports[e->nreports++], sizeof e->reports[0], report_dirs[i]);
    if (wd_mkdirs(e->dir)) return -1;
    path_in(e, "watchdog.conf", e->conf_path, sizeof e->conf_path);
    e->conf_mtime = -2;
    e->quiet_mtime = -2;
    wd_loops_init(&e->loops);
    wd_load_init(&e->load);
    wd_runaways_init(&e->run);
    e->st.ncpu = e->ncpu;
    wd_engine_reload(e, 1);
    size_t n;
    char p[1200], *t;
    path_in(e, "seen", p, sizeof p);
    wd_seen_init(&e->seen, boot_s);   // first run: what happened since macOS started
    if ((t = wd_read_file(p, 64 * 1024, &n)) != NULL) { wd_seen_parse(&e->seen, t, n); free(t); }
    path_in(e, "rate", p, sizeof p);
    wd_rate_init(&e->rate);
    if ((t = wd_read_file(p, 64 * 1024, &n)) != NULL) { wd_rate_parse(&e->rate, t, n); free(t); }
    // the last panic stays in the summary for a day, also across a restart of the daemon (it is
    // usually found right after the reboot it caused, but the daemon may restart later the same day)
    path_in(e, "state.json", p, sizeof p);
    if ((t = wd_read_file(p, 256 * 1024, &n)) != NULL) {
        const char *k = strstr(t, "\"last_panic\":{");
        if (k) {
            const char *s = k + 13, *q = s;
            int depth = 0, in_str = 0;
            for (; *q; q++) {   // the end of that object (strings may hold braces)
                if (in_str) { if (*q == '\\' && q[1]) q++; else if (*q == '"') in_str = 0; continue; }
                if (*q == '"') in_str = 1;
                else if (*q == '{') depth++;
                else if (*q == '}' && --depth == 0) break;
            }
            if (*q && wd_event_parse(s, (size_t)(q - s + 1), &e->st.panic) == 0) e->st.have_panic = 1;
        }
        free(t);
    }
    e->next_loops = now_s;   // the first tick does everything
    e->next_ps = now_s;
    e->state_level = e->host_level = -1;
    return 0;
}

void wd_engine_free(wd_engine *e) { free(e->prev); e->prev = NULL; e->nprev = 0; }

// ---------------------------------------------------------------- recording and notifying

static int notify_now(wd_engine *e, const wd_event *ev, int64_t now_s) {
    char title[200], body[1500], id[64];
    wd_event_toast(ev, e->rate.suppressed, e->cfg.loop_window_s, title, sizeof title, body, sizeof body);
    snprintf(id, sizeof id, "wd-%lld-%d-%u", (long long)now_s, e->pid, e->nid++);
    char *json = wd_notify_json(id, title, body, now_s);
    if (!json) return 0;
    char *b64 = wsm_b64_encode_alloc(json, strlen(json));
    free(json);
    if (!b64) return 0;
    size_t l = strlen(b64);
    char *line = malloc(l + 3);
    int ok = 0;
    if (line) {
        line[0] = 'N'; line[1] = ' ';
        memcpy(line + 2, b64, l + 1);
        ok = wsm_outbox_put(e->support, 'N', id, line, now_s * 1000) == 0;
        if (!ok) logf_(e, "notification not queued (outbox)");
        free(line);
    }
    free(b64);
    if (ok) e->rate.suppressed = 0;
    return ok;
}

static void key_for(const wd_event *ev, char *key, size_t n, int64_t *gap, const wd_config *c) {
    *gap = c->notify_gap_s;
    switch (ev->kind) {
        case WD_K_PANIC: snprintf(key, n, "panic:%s", ev->file); *gap = 0; break;
        case WD_K_CRASH: snprintf(key, n, "crash:%s", ev->process); break;
        case WD_K_JETSAM: snprintf(key, n, "jetsam"); break;
        case WD_K_LOOP: snprintf(key, n, "loop:%s", ev->label); if (*gap < 86400) *gap = 86400; break;
        case WD_K_LOAD: snprintf(key, n, "load"); break;
        case WD_K_RUNAWAY: snprintf(key, n, "runaway:%s", ev->process); break;
        default: key[0] = 0; break;
    }
}

// ---------------------------------------------------------------- what WSM turns off on purpose

// Re-reads wsm-quiet when its mtime or size changed (a stat per call; it is small and rarely rewritten).
static void quiet_reload(wd_engine *e) {
    char p[1200];
    path_in(e, "wsm-quiet", p, sizeof p);
    struct stat st;
    // mtime and size: a rewrite in the same second with other contents is still seen
    int64_t m = stat(p, &st) == 0 ? ((int64_t)st.st_mtime << 20) ^ (int64_t)st.st_size : -1;
    if (m == e->quiet_mtime) return;
    e->quiet_mtime = m;
    size_t n = 0;
    char *t = m >= 0 ? wd_read_file(p, 256 * 1024, &n) : NULL;
    wd_quiet_parse(&e->quiet, t ? t : "", t ? n : 0);
    free(t);
}

// Is this job turned off on purpose? Listed by wsm-trim.sh, or disabled in launchd (by WSM or by the
// user: a disabled job that still restarts is not something to alert about). Runs print-disabled only
// here, when a loop starts, so it costs nothing while the Mac is quiet.
static int job_quiet(wd_engine *e, const char *domain, const char *label) {
    quiet_reload(e);
    if (wd_quiet_has_job(&e->quiet, label)) return 1;
    char user[32];
    snprintf(user, sizeof user, "user/%d", e->uid);
    const char *domains[2] = {domain, strcmp(domain, "system") ? user : NULL};
    for (int i = 0; i < 2 && domains[i]; i++) {
        const char *argv[] = {"/bin/launchctl", "print-disabled", domains[i], NULL};
        size_t len;
        char *out = e->ops.run(e->ops.ctx, argv, &len);
        int d = out && wd_parse_disabled(out, len, label);
        free(out);
        if (d) return 1;
    }
    return 0;
}

int wd_engine_record(wd_engine *e, wd_event *ev, int64_t now_s) {
    char key[200];
    int64_t gap;
    key_for(ev, key, sizeof key, &gap, &e->cfg);
    int want = key[0] && e->cfg.notify && (ev->kind != WD_K_CRASH || e->cfg.notify_crashes);
    // a process WSM froze on purpose (Spotlight with SIP on) that crashed: kept in the history, no toast
    if (want && (ev->kind == WD_K_CRASH || ev->kind == WD_K_JETSAM) && ev->process[0]) {
        quiet_reload(e);
        if (wd_quiet_has_proc(&e->quiet, ev->process)) { want = 0; e->quieted++; }
    }
    ev->notified = 0;
    if (want && wd_rate_allow(&e->rate, &e->cfg, key, gap, now_s)) {
        ev->notified = notify_now(e, ev, now_s);
        save_text(e, "rate", wd_rate_format(&e->rate, now_s));
    }
    char *line = wd_event_json(ev);
    if (line) { history_append(e, line); free(line); }
    switch (ev->kind) {
        case WD_K_PANIC: e->st.panic = *ev; e->st.have_panic = 1; e->st.panics++; break;
        case WD_K_CRASH: case WD_K_JETSAM: e->st.crashes++; break;
        case WD_K_LOOP: e->st.loops++; break;
        default: break;
    }
    if (ev->kind != WD_K_LOAD_OK && ev->kind != WD_K_START) { e->st.last = *ev; e->st.have_last = 1; }
    logf_(e, "%s %s%s%s%s", wd_kind_name(ev->kind), ev->label[0] ? ev->label : ev->process, ev->cause[0] ? ": " : "",
          ev->cause, ev->notified ? " (notified)" : "");
    return ev->notified;
}

int wd_engine_test_notify(wd_engine *e, int64_t now_s) {
    wd_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = WD_K_START;
    ev.t = now_s;
    snprintf(ev.cause, sizeof ev.cause, "This is a test from the WSM watchdog in the Mac. Alerts about crashes, crash loops "
                                        "and a slow Mac arrive like this.");
    return notify_now(e, &ev, now_s) ? 0 : -1;
}

// ---------------------------------------------------------------- reports

typedef struct { char path[1300]; char name[160]; int64_t mtime; } cand;
static int cand_cmp(const void *a, const void *b) {
    const cand *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime < y->mtime ? -1 : 1;
    return strcmp(x->name, y->name);
}

int wd_engine_scan_reports(wd_engine *e, int64_t now_s) {
    cand *c = NULL;
    size_t nc = 0, cap = 0;
    int recorded = 0, seen_changed = 0;
    e->scans++;
    e->pending = 0;
    for (int d = 0; d < e->nreports; d++) {
        DIR *dir = opendir(e->reports[d]);
        if (!dir) continue;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (!wd_report_name_ok(de->d_name)) continue;
            char p[1300];
            if (snprintf(p, sizeof p, "%s/%s", e->reports[d], de->d_name) >= (int)sizeof p) continue;
            struct stat st;
            if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (!wd_seen_is_new(&e->seen, de->d_name, (int64_t)st.st_mtime)) continue;
            if (nc == cap) {
                cap = cap ? cap * 2 : 16;
                cand *nb = realloc(c, cap * sizeof *c);
                if (!nb) break;
                c = nb;
            }
            cpy(c[nc].path, sizeof c[nc].path, p);
            cpy(c[nc].name, sizeof c[nc].name, de->d_name);
            c[nc].mtime = (int64_t)st.st_mtime;
            nc++;
        }
        closedir(dir);
    }
    if (nc > 1) qsort(c, nc, sizeof *c, cand_cmp);
    for (size_t i = 0; i < nc; i++) {
        if (now_s - c[i].mtime < REPORT_SETTLE_S) { e->pending = 1; break; }   // still being written: later, in order
        size_t n;
        char *text = wd_read_file(c[i].path, REPORT_MAX_BYTES, &n);
        int read_errno = text ? 0 : errno;
        wd_report r;
        if (!text || wd_parse_report(c[i].name, text, n, &r) != 0) {
            free(text);
            if (now_s - c[i].mtime < REPORT_RETRY_S) { e->pending = 1; break; }  // perhaps half written: later
            if (read_errno) logf_(e, "%s: cannot read it: %s (skipped)", c[i].path, strerror(read_errno));
            else logf_(e, "%s: not readable as a report (skipped)", c[i].name);
            wd_seen_add(&e->seen, c[i].name, c[i].mtime);
            seen_changed = 1;
            continue;
        }
        free(text);
        wd_seen_add(&e->seen, c[i].name, c[i].mtime);
        seen_changed = 1;
        if (r.kind == WD_K_NONE || !e->cfg.enabled) continue;
        wd_event ev;
        wd_event_from_report(&ev, &r, c[i].name, now_s);
        wd_engine_record(e, &ev, now_s);
        recorded++;
    }
    free(c);
    if (seen_changed) save_text(e, "seen", wd_seen_format(&e->seen));
    if (recorded) wd_engine_publish(e, now_s, 1);
    return recorded;
}

// ---------------------------------------------------------------- processes

static void sample_procs(wd_engine *e, int64_t now_s) {
    static const char *const argv[] = {"/bin/ps", "-Ao", "pid=,time=,comm=", NULL};
    size_t len;
    char *out = e->ops.run(e->ops.ctx, argv, &len);
    e->ps_runs++;
    if (!out) { logf_(e, "ps did not run"); return; }
    size_t cap = 8192;
    wd_proc *cur = malloc(cap * sizeof *cur);
    if (!cur) { free(out); return; }
    size_t nc = wd_parse_ps(out, len, cur, cap);
    free(out);
    if (e->prev && now_s > e->prev_t) {
        double dt = (double)(now_s - e->prev_t);
        e->st.ntop = wd_top_compute(e->prev, e->nprev, cur, nc, dt, 1.0, e->st.top, 5);
        e->st.top_at = now_s;
        wd_top hot[16], found;
        size_t nh = wd_top_compute(e->prev, e->nprev, cur, nc, dt, e->cfg.runaway_pct, hot, 16);
        // processes WSM froze or turned off on purpose are not runaways of interest
        if (nh) quiet_reload(e);
        size_t kept = 0;
        for (size_t i = 0; i < nh; i++)
            if (!wd_quiet_has_proc(&e->quiet, hot[i].name)) hot[kept++] = hot[i];
            else e->quieted++;
        nh = kept;
        int64_t since;
        if (e->cfg.enabled && wd_runaways_observe(&e->run, &e->cfg, hot, nh, now_s - e->prev_t, now_s, &found, &since)) {
            wd_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = WD_K_RUNAWAY;
            ev.t = now_s;
            cpy(ev.process, sizeof ev.process, found.name);
            snprintf(ev.cause, sizeof ev.cause, "%.0f%% CPU for %lld min (pid %d)", found.pct,
                     (long long)((now_s - since) / 60), found.pid);
            const char *h = wd_hint(WD_K_RUNAWAY, found.name, ev.cause);
            if (h) cpy(ev.hint, sizeof ev.hint, h);
            wd_engine_record(e, &ev, now_s);
        }
        wd_top busiest;
        e->st.runaways = wd_runaways_active(&e->run, &e->cfg, now_s, &busiest);
        if (e->st.runaways) {
            cpy(e->st.runaway_name, sizeof e->st.runaway_name, busiest.name);
            e->st.runaway_pct = busiest.pct;
            e->st.runaway_since = now_s - e->cfg.runaway_s;
            for (int i = 0; i < WD_RUNAWAY_MAX; i++)
                if (e->run.e[i].pid == busiest.pid) e->st.runaway_since = e->run.e[i].since;
        }
    }
    free(e->prev);
    wd_proc *shrunk = nc ? realloc(cur, nc * sizeof *cur) : NULL;
    if (nc && !shrunk) shrunk = cur; else if (!nc) free(cur);
    e->prev = shrunk;
    e->nprev = nc;
    e->prev_t = now_s;
}

// ---------------------------------------------------------------- crash loops

static void scan_domain(wd_engine *e, const char *domain, int64_t now_s, int *budget) {
    const char *argv[] = {"/bin/launchctl", "print", domain, NULL};
    size_t len;
    char *out = e->ops.run(e->ops.ctx, argv, &len);
    if (!out) { logf_(e, "launchctl print %s did not run", domain); return; }
    size_t cap = 2048;
    wd_service *sv = malloc(cap * sizeof *sv);
    size_t ns = sv ? wd_parse_services(out, len, sv, cap) : 0;
    free(out);
    for (size_t i = 0; i < ns && *budget > 0; i++) {
        if (!wd_loops_wants(&e->loops, domain, &sv[i], now_s)) continue;
        char target[300];
        snprintf(target, sizeof target, "%s/%s", domain, sv[i].label);
        const char *jv[] = {"/bin/launchctl", "print", target, NULL};
        char *jo = e->ops.run(e->ops.ctx, jv, &len);
        (*budget)--;
        e->prints++;
        wd_job job;
        if (!jo || wd_parse_job(jo, len, &job) != 0) { free(jo); continue; }
        free(jo);
        if (!wd_loops_observe(&e->loops, &e->cfg, domain, sv[i].label, job.runs, job.last_exit, now_s)) continue;
        if (job_quiet(e, domain, sv[i].label)) {
            wd_loops_set_quiet(&e->loops, domain, sv[i].label);
            e->quieted++;
            logf_(e, "loop %s: not reported (WSM, or the user, turned it off on purpose)", target);
            continue;
        }
        wd_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = WD_K_LOOP;
        ev.t = now_s;
        cpy(ev.label, sizeof ev.label, target);
        const char *prog = job.program[0] ? strrchr(job.program, '/') : NULL;
        cpy(ev.process, sizeof ev.process, prog ? prog + 1 : job.program[0] ? job.program : sv[i].label);
        ev.runs = wd_loops_growth(&e->loops, domain, sv[i].label, e->cfg.loop_window_s, now_s);
        if (job.last_exit > 0) snprintf(ev.cause, sizeof ev.cause, "last exit code %d", job.last_exit);
        else if (job.last_exit < 0) snprintf(ev.cause, sizeof ev.cause, "killed by a signal");
        const char *h = wd_hint(WD_K_LOOP, sv[i].label, ev.cause);
        if (!h) h = wd_hint(WD_K_LOOP, ev.process, ev.cause);
        if (h) cpy(ev.hint, sizeof ev.hint, h);
        if (e->cfg.enabled) wd_engine_record(e, &ev, now_s);
    }
    free(sv);
}

static void scan_loops(wd_engine *e, int64_t now_s) {
    int budget = WD_PRINTS_PER_SCAN;
    char gui[32];
    snprintf(gui, sizeof gui, "gui/%d", e->uid);
    scan_domain(e, "system", now_s, &budget);
    scan_domain(e, gui, now_s, &budget);
    const wd_loop_entry *top;
    e->st.loops_active = wd_loops_settle(&e->loops, &e->cfg, now_s, &top);
    if (top) {
        cpy(e->st.loop_label, sizeof e->st.loop_label, top->label);
        e->st.loop_runs = wd_loops_growth(&e->loops, top->domain, top->label, e->cfg.loop_window_s, now_s);
    }
}

// ---------------------------------------------------------------- the timer

void wd_engine_publish(wd_engine *e, int64_t now_s, int force) {
    char sum[400];
    int lv = (int)wd_summary(&e->st, now_s, sum, sizeof sum);
    if (!e->cfg.enabled) { lv = WD_OK; snprintf(sum, sizeof sum, "watchdog is off (wsmg watchdog on)"); }
    int changed = lv != e->state_level || strcmp(sum, e->state_sum) != 0;
    if (force || lv != e->state_level || (changed && now_s - e->state_at >= STATE_MIN_GAP_S) || now_s - e->state_at >= STATE_EVERY_S) {
        char *j = e->cfg.enabled ? wd_state_json(&e->st, now_s, e->started, e->pid) : NULL;
        if (!e->cfg.enabled) {
            j = malloc(600);
            if (j) snprintf(j, 600, "{\"v\":1,\"level\":\"ok\",\"summary\":\"%s\",\"updated\":%lld,\"since\":%lld,\"pid\":%d,\"enabled\":false}",
                            sum, (long long)now_s, (long long)e->started, e->pid);
        }
        save_text(e, "state.json", j);
        cpy(e->state_sum, sizeof e->state_sum, sum);
        e->state_level = lv;
        e->state_at = now_s;
    }
    int hchanged = lv != e->host_level || strcmp(sum, e->host_sum) != 0;
    if (force || lv != e->host_level || (hchanged && now_s - e->host_at >= STATE_MIN_GAP_S) || now_s - e->host_at >= HOST_EVERY_S) {
        char *j = wd_host_json(&e->st, now_s);
        if (j && !e->cfg.enabled) {
            free(j);
            j = malloc(600);
            if (j) snprintf(j, 600, "{\"v\":1,\"level\":\"ok\",\"summary\":\"%s\",\"updated\":%lld,\"load1\":0,\"ncpu\":%d}", sum,
                            (long long)now_s, e->ncpu);
        }
        char *b64 = j ? wsm_b64_encode_alloc(j, strlen(j)) : NULL;
        if (b64) {
            size_t l = strlen(b64);
            char *line = malloc(l + 3);
            if (line) {
                line[0] = 'G'; line[1] = ' ';
                memcpy(line + 2, b64, l + 1);
                if (wsm_outbox_put(e->support, 'G', NULL, line, now_s * 1000) != 0) logf_(e, "G line not queued (outbox)");
                free(line);
            }
        }
        free(b64);
        free(j);
        cpy(e->host_sum, sizeof e->host_sum, sum);
        e->host_level = lv;
        e->host_at = now_s;
    }
}

void wd_engine_tick(wd_engine *e, int64_t now_s) {
    wd_engine_reload(e, 0);
    double la[3];
    if (e->ops.loadavg(e->ops.ctx, la) == 0) { e->st.load[0] = la[0]; e->st.load[1] = la[1]; e->st.load[2] = la[2]; }
    if (e->cfg.enabled) {
        double th = wd_load_threshold(&e->cfg, e->ncpu);
        // processes: every 2 min, every tick while the load is up (so a load alert names the culprits)
        if (now_s >= e->next_ps) {
            sample_procs(e, now_s);
            e->next_ps = now_s + (e->st.load[0] >= th * 0.5 ? WD_TICK_S : 120);
        }
        wd_kind k = wd_load_observe(&e->load, &e->cfg, e->st.load[0], e->ncpu, now_s);
        e->st.load_high = e->load.high && now_s - e->load.high_since >= e->cfg.load_sustain_s;
        if (k == WD_K_LOAD || k == WD_K_LOAD_OK) {
            wd_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = k;
            ev.t = now_s;
            ev.load1 = k == WD_K_LOAD ? e->st.load[0] : e->load.peak;
            ev.ncpu = e->ncpu;
            ev.ntop = e->st.ntop;
            memcpy(ev.top, e->st.top, sizeof ev.top);
            if (k == WD_K_LOAD_OK) snprintf(ev.cause, sizeof ev.cause, "load back to %.1f (peak %.1f)", e->st.load[0], e->load.peak);
            for (size_t i = 0; i < ev.ntop && !ev.hint[0]; i++) {
                const char *h = wd_hint(WD_K_LOAD, ev.top[i].name, NULL);
                if (h) cpy(ev.hint, sizeof ev.hint, h);
            }
            if (ev.ntop) cpy(ev.process, sizeof ev.process, ev.top[0].name);
            wd_engine_record(e, &ev, now_s);
        }
        if (now_s >= e->next_loops) {
            scan_loops(e, now_s);
            e->next_loops = now_s + e->cfg.loop_scan_s;
        }
    }
    wd_engine_publish(e, now_s, 0);
}
