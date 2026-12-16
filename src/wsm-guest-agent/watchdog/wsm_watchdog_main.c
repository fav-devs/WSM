/*
 * The watchdog: notices what goes wrong in the Mac and tells Windows (docs/guest-watchdog.md). A mode of wsm-agent,
 * the one WSM executable in the guest (wsm_agent_main.m; `wsmg watchdog ...` = `wsm-agent watchdog ...`), run by the
 * LaunchAgent com.wsm.watchdog (on by default). Idle cost: one timer every 30 s (the load average), `ps` every
 * 2 minutes and `launchctl print` once a minute; DiagnosticReports are watched with kqueue, not polled.
 *
 *   wsm-agent watchdog run                      the daemon (LaunchAgent)
 *   wsm-agent watchdog status [--json]          the latest state: level, one-line summary, load, busiest processes
 *   wsm-agent watchdog history [-n N] [--json]  the last N events (default 20) from history.jsonl
 *   wsm-agent watchdog scan FILE...             what the watchdog makes of crash / panic reports (nothing is recorded)
 *   wsm-agent watchdog top [SECONDS]            the busiest processes right now (two `ps` samples, default 2 s apart)
 *   wsm-agent watchdog config | set KEY VALUE   the settings (watchdog.conf); the daemon picks a change up within 30 s
 *   wsm-agent watchdog test-notify              a test notification on Windows
 * Built alone (tests, Linux) with -DWSM_WATCHDOG_STANDALONE it has its own main().
 * Common option: --support DIR (default ~/Library/Application Support/WSM, or $WSM_SUPPORT_DIR).
 * $WSM_WATCHDOG_REPORTS (folders separated by ':') replaces the DiagnosticReports folders (tests).
 */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE   /* getloadavg on glibc */
#include "wsm_watchdog_core.h"
#include "wsm_watchdog_engine.h"
#include "../common/wsm_json.h"
#include "../common/wsm_outbox.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#include <sys/sysctl.h>
#endif

extern char **environ;

static int64_t now_s(void) { return (int64_t)time(NULL); }

static void log_line(void *ctx, const char *line) {
    (void)ctx;
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "%s watchdog: %s\n", ts, line);
}

static int op_loadavg(void *ctx, double out[3]) { (void)ctx; return getloadavg(out, 3) == 3 ? 0 : -1; }

// Runs argv[0] (an absolute path) with stdout to a pipe, stderr to /dev/null; gives up after 15 s.
static char *op_run(void *ctx, const char *const argv[], size_t *len) {
    (void)ctx;
    int fds[2];
    if (pipe(fds)) return NULL;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); return NULL; }
    size_t cap = 64 * 1024, n = 0, max = 16u * 1024 * 1024;
    char *b = malloc(cap + 1);
    int64_t deadline = now_s() + 15;
    int killed = 0;
    while (b) {
        struct pollfd p = {fds[0], POLLIN, 0};
        int64_t left = deadline - now_s();
        if (left <= 0) { kill(pid, SIGKILL); killed = 1; break; }
        int pr = poll(&p, 1, (int)(left * 1000));
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;
        if (n == cap) {
            if (cap >= max) break;
            char *nb = realloc(b, cap * 2 + 1);
            if (!nb) { free(b); b = NULL; break; }
            b = nb;
            cap *= 2;
        }
        ssize_t r = read(fds[0], b + n, cap - n);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fds[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!b || killed) { free(b); return NULL; }
    b[n] = 0;
    if (len) *len = n;
    return b;
}

static int64_t boot_time_s(void) {
#ifdef __APPLE__
    struct timeval tv;
    size_t l = sizeof tv;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &tv, &l, NULL, 0) == 0 && tv.tv_sec > 0) return (int64_t)tv.tv_sec;
#else
    FILE *f = fopen("/proc/uptime", "r");
    double up = 0;
    if (f) { if (fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
    if (up > 0) return now_s() - (int64_t)up;
#endif
    return now_s() - 3600;
}

static int ncpu(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

// ---------------------------------------------------------------- setup

typedef struct {
    char support[1024];
    char dirs[WD_MAX_DIRS][1024]; int ndirs;
} opts;

static int setup(opts *o, int *argc, char **argv) {
    // --support DIR anywhere: taken out of argv
    o->support[0] = 0;
    int k = 1;
    for (int i = 1; i < *argc; i++) {
        if (!strcmp(argv[i], "--support") && i + 1 < *argc) { snprintf(o->support, sizeof o->support, "%s", argv[++i]); continue; }
        argv[k++] = argv[i];
    }
    *argc = k;
    argv[k] = NULL;
    if (!o->support[0] && wsm_support_dir(o->support, sizeof o->support)) {
        fprintf(stderr, "watchdog: no support folder (HOME unset)\n");
        return -1;
    }
    const char *env = getenv("WSM_WATCHDOG_REPORTS");
    o->ndirs = 0;
    if (env && *env) {
        const char *p = env;
        while (*p && o->ndirs < WD_MAX_DIRS) {
            const char *c = strchr(p, ':');
            size_t l = c ? (size_t)(c - p) : strlen(p);
            if (l && l < sizeof o->dirs[0]) { memcpy(o->dirs[o->ndirs], p, l); o->dirs[o->ndirs++][l] = 0; }
            p = c ? c + 1 : p + l;
        }
    } else {
        const char *home = getenv("HOME");
        if (home && *home) snprintf(o->dirs[o->ndirs++], sizeof o->dirs[0], "%s/Library/Logs/DiagnosticReports", home);
        snprintf(o->dirs[o->ndirs++], sizeof o->dirs[0], "/Library/Logs/DiagnosticReports");   // panics, system daemons
    }
    return 0;
}

static int engine_for(wd_engine *e, const opts *o) {
    wd_ops ops = {NULL, op_loadavg, op_run, log_line};
    const char *dirs[WD_MAX_DIRS];
    for (int i = 0; i < o->ndirs; i++) dirs[i] = o->dirs[i];
    if (wd_engine_init(e, &ops, o->support, dirs, (size_t)o->ndirs, (int)getuid(), ncpu(), boot_time_s(), now_s())) {
        fprintf(stderr, "watchdog: cannot create %s/watchdog\n", o->support);
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- run

static volatile sig_atomic_t g_stop, g_hup;
#ifndef __APPLE__
static void on_sig(int s) { if (s == SIGHUP) g_hup = 1; else g_stop = 1; }
#endif

static int cmd_run(const opts *o) {
    static wd_engine e;   // large: not on the stack
    if (engine_for(&e, o)) return 1;
    setpriority(PRIO_PROCESS, 0, 10);
    log_line(NULL, "started");
    wd_event start;
    memset(&start, 0, sizeof start);
    start.kind = WD_K_START;
    start.t = now_s();
    snprintf(start.cause, sizeof start.cause, "watching %d folder(s), %d CPUs", o->ndirs, e.ncpu);
    wd_engine_record(&e, &start, start.t);
    wd_engine_scan_reports(&e, now_s());
    wd_engine_tick(&e, now_s());
#ifdef __APPLE__
    int kq = kqueue();
    if (kq < 0) { log_line(NULL, "kqueue failed"); return 1; }
    struct kevent ev[8];
    int nev = 0;
    signal(SIGTERM, SIG_IGN); signal(SIGINT, SIG_IGN); signal(SIGHUP, SIG_IGN);
    EV_SET(&ev[nev++], SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&ev[nev++], SIGINT, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&ev[nev++], SIGHUP, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    // the timer: background leeway lets macOS batch the wake-up with others
    EV_SET(&ev[nev++], 1, EVFILT_TIMER, EV_ADD, NOTE_SECONDS | NOTE_BACKGROUND, WD_TICK_S, NULL);
    kevent(kq, ev, nev, NULL, 0, NULL);
    int dfd[WD_MAX_DIRS];
    for (int i = 0; i < WD_MAX_DIRS; i++) dfd[i] = -1;
    int64_t last_full_scan = now_s();
    for (;;) {
        // (re)open the folders that exist (a folder can appear later, or be replaced)
        for (int i = 0; i < o->ndirs; i++) {
            if (dfd[i] >= 0) continue;
            dfd[i] = open(o->dirs[i], O_EVTONLY);
            if (dfd[i] < 0) continue;
            struct kevent v;
            EV_SET(&v, dfd[i], EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE,
                   0, (void *)(intptr_t)(i + 1));
            if (kevent(kq, &v, 1, NULL, 0, NULL) < 0) { close(dfd[i]); dfd[i] = -1; }
        }
        struct kevent got[8];
        int n = kevent(kq, NULL, 0, got, 8, NULL);
        if (n < 0) { if (errno == EINTR) continue; log_line(NULL, "kevent failed"); break; }
        int scan_soon = 0, tick = 0;
        for (int i = 0; i < n; i++) {
            if (got[i].filter == EVFILT_SIGNAL) {
                if ((int)got[i].ident == SIGHUP) g_hup = 1; else g_stop = 1;
            } else if (got[i].filter == EVFILT_TIMER) {
                if (got[i].ident == 1) tick = 1;
                else if (got[i].ident == 2) wd_engine_scan_reports(&e, now_s());
            } else if (got[i].filter == EVFILT_VNODE) {
                int d = (int)(intptr_t)got[i].udata - 1;
                if (got[i].fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) {
                    if (d >= 0 && d < WD_MAX_DIRS && dfd[d] >= 0) { close(dfd[d]); dfd[d] = -1; }
                }
                scan_soon = 1;
            }
        }
        if (g_stop) break;
        if (g_hup) { g_hup = 0; wd_engine_reload(&e, 1); log_line(NULL, "settings reloaded"); }
        if (tick) {
            wd_engine_tick(&e, now_s());
            // a safety net for missed folder events: a full look every 10 minutes
            if (now_s() - last_full_scan >= 600) { wd_engine_scan_reports(&e, now_s()); last_full_scan = now_s(); }
        }
        if (scan_soon || e.pending) {
            // a report is written in steps: look once it has settled (re-adding the timer restarts it)
            struct kevent v;
            EV_SET(&v, 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_SECONDS, scan_soon ? 3 : 10, NULL);
            kevent(kq, &v, 1, NULL, 0, NULL);
            if (!scan_soon) e.pending = 0;   // one retry timer at a time; the scan sets it again if needed
        }
    }
#else
    // Not macOS (tests): no kqueue. Ticks with sleep; the folders are scanned on every tick.
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGHUP, on_sig);
    const char *tick_env = getenv("WSM_WATCHDOG_TICK_S");
    int tick_s = tick_env ? atoi(tick_env) : WD_TICK_S;
    if (tick_s < 1) tick_s = 1;
    while (!g_stop) {
        for (int i = 0; i < tick_s && !g_stop; i++) sleep(1);
        if (g_stop) break;
        if (g_hup) { g_hup = 0; wd_engine_reload(&e, 1); }
        wd_engine_scan_reports(&e, now_s());
        wd_engine_tick(&e, now_s());
    }
#endif
    log_line(NULL, "stopped");
    wd_engine_publish(&e, now_s(), 1);
    wd_engine_free(&e);
    return 0;
}

// ---------------------------------------------------------------- status and history

static int pid_alive(int pid) { return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM); }

static int cmd_status(const opts *o, int json) {
    char p[1200];
    snprintf(p, sizeof p, "%s/watchdog/state.json", o->support);
    size_t n;
    char *t = wd_read_file(p, 1024 * 1024, &n);
    if (!t) {
        if (json) printf("{\"running\":false,\"level\":\"unknown\",\"summary\":\"no state yet (the watchdog has not run)\"}\n");
        else printf("WSM Watchdog: no state yet (is it on? wsmg agents list)\n");
        return 3;
    }
    char err[64];
    wj *v = wj_parse(t, n, err, sizeof err);
    if (!v || v->t != WJ_OBJ) {
        wj_free(v);
        free(t);
        fprintf(stderr, "watchdog: %s is not valid JSON (%s)\n", p, err);
        return 1;
    }
    const wj *x;
    int pid = (x = wj_get(v, "pid")) && x->t == WJ_NUM ? (int)x->n : 0;
    int64_t upd = (x = wj_get(v, "updated")) && x->t == WJ_NUM ? (int64_t)x->n : 0;
    int64_t age = now_s() - upd;
    int running = pid_alive(pid) && age < 900;
    if (json) {
        // the file as it is, with "running" and "age_s" added
        size_t l = n;
        while (l > 0 && (t[l - 1] == '\n' || t[l - 1] == ' ' || t[l - 1] == '}')) { if (t[l - 1] == '}') { l--; break; } l--; }
        printf("%.*s,\"running\":%s,\"age_s\":%lld}\n", (int)l, t, running ? "true" : "false", (long long)age);
        wj_free(v);
        free(t);
        return 0;
    }
    const char *level = wj_str(wj_get(v, "level")), *sum = wj_str(wj_get(v, "summary"));
    printf("WSM Watchdog: %s - %s\n", level ? level : "?", sum ? sum : "");
    const wj *ld = wj_get(v, "load");
    if (ld && ld->t == WJ_ARR && ld->count == 3) {
        const wj *nc = wj_get(v, "ncpu"), *th = wj_get(v, "load_threshold");
        printf("load:        %.2f %.2f %.2f on %d CPUs", ld->items[0]->n, ld->items[1]->n, ld->items[2]->n,
               nc && nc->t == WJ_NUM ? (int)nc->n : 0);
        if (th && th->t == WJ_NUM) printf(" (high above %.1f)", th->n);
        printf("\n");
    }
    const wj *top = wj_get(v, "top"), *ta = wj_get(v, "top_at");
    if (top && top->t == WJ_ARR && top->count) {
        printf("busiest:     ");
        for (size_t i = 0; i < top->count; i++) {
            const wj *o2 = top->items[i];
            const char *nm = wj_str(wj_get(o2, "name"));
            const wj *c = wj_get(o2, "cpu"), *pd = wj_get(o2, "pid");
            printf("%s%s %.0f%% (pid %d)", i ? ", " : "", nm ? nm : "?", c && c->t == WJ_NUM ? c->n : 0,
                   pd && pd->t == WJ_NUM ? (int)pd->n : 0);
        }
        if (ta && ta->t == WJ_NUM && ta->n > 0) printf("  [%lld s ago]", (long long)(now_s() - (int64_t)ta->n));
        printf("\n");
    } else {
        printf("busiest:     nothing above 1%% CPU at the last sample\n");
    }
    const char *names[2] = {"last", "last_panic"}, *titles[2] = {"last event:  ", "last panic:  "};
    for (int i = 0; i < 2; i++) {
        const wj *ev = wj_get(v, names[i]);
        if (!ev || ev->t != WJ_OBJ) continue;
        // re-encode through the event parser for the same text as `history`
        wd_event e;
        memset(&e, 0, sizeof e);
        e.kind = WD_K_NONE;
        const wj *tt = wj_get(ev, "t");
        if (tt && tt->t == WJ_NUM) e.t = (int64_t)tt->n;
        const char *k = wj_str(wj_get(ev, "kind")), *pr = wj_str(wj_get(ev, "process")), *ca = wj_str(wj_get(ev, "cause")),
                   *lb = wj_str(wj_get(ev, "label")), *hi = wj_str(wj_get(ev, "hint"));
        char iso[32];
        wd_iso8601(e.t, iso);
        printf("%s%s %s %s%s%s\n", titles[i], iso, k ? k : "?", lb ? lb : pr ? pr : "", ca ? ": " : "", ca ? ca : "");
        if (hi && *hi) printf("             -> %s\n", hi);
    }
    const wj *cn = wj_get(v, "counts");
    if (cn && cn->t == WJ_OBJ) {
        const wj *a = wj_get(cn, "panics"), *b = wj_get(cn, "crashes"), *c = wj_get(cn, "crash_loops");
        printf("since start: %d panic(s), %d crash(es), %d crash loop(s)\n", a && a->t == WJ_NUM ? (int)a->n : 0,
               b && b->t == WJ_NUM ? (int)b->n : 0, c && c->t == WJ_NUM ? (int)c->n : 0);
    }
    printf("updated:     %lld s ago, %s\n", (long long)age, running ? "running" : "NOT running (wsmg agents enable watchdog)");
    wj_free(v);
    free(t);
    return 0;
}

static int cmd_history(const opts *o, int json, int count) {
    char p0[1200], p1[1200];
    snprintf(p0, sizeof p0, "%s/watchdog/history.1.jsonl", o->support);
    snprintf(p1, sizeof p1, "%s/watchdog/history.jsonl", o->support);
    size_t n0 = 0, n1 = 0;
    char *a = wd_read_file(p0, 64u * 1024 * 1024, &n0), *b = wd_read_file(p1, 64u * 1024 * 1024, &n1);
    if (!a && !b) { if (!json) printf("no history yet\n"); return 0; }
    // the last `count` lines of a + b
    const char *parts[2] = {a, b};
    size_t lens[2] = {n0, n1};
    size_t total = 0;
    for (int k = 0; k < 2; k++)
        for (size_t i = 0; parts[k] && i < lens[k]; i++) if (parts[k][i] == '\n') total++;
    size_t skip = total > (size_t)count ? total - (size_t)count : 0, seen = 0;
    for (int k = 0; k < 2; k++) {
        const char *s = parts[k];
        if (!s) continue;
        const char *end = s + lens[k];
        while (s < end) {
            const char *nl = memchr(s, '\n', (size_t)(end - s));
            if (!nl) break;   // a line still being written
            if (seen++ >= skip) {
                if (json) printf("%.*s\n", (int)(nl - s), s);
                else {
                    wd_event e;
                    char line[900];
                    if (wd_event_parse(s, (size_t)(nl - s), &e) == 0) {
                        wd_event_text(&e, line, sizeof line);
                        printf("%s\n", line);
                        if (e.hint[0]) printf("    -> %s\n", e.hint);
                    }
                }
            }
            s = nl + 1;
        }
    }
    free(a);
    free(b);
    return 0;
}

// ---------------------------------------------------------------- scan, top, config

static int cmd_scan(int argc, char **argv) {
    int rc = 0;
    for (int i = 0; i < argc; i++) {
        size_t n;
        char *t = wd_read_file(argv[i], 4u * 1024 * 1024, &n);
        wd_report r;
        if (!t || wd_parse_report(argv[i], t, n, &r) != 0) {
            fprintf(stderr, "%s: not readable as a crash or panic report\n", argv[i]);
            free(t);
            rc = 1;
            continue;
        }
        free(t);
        const char *base = strrchr(argv[i], '/');
        wd_event e;
        wd_event_from_report(&e, &r, base ? base + 1 : argv[i], now_s());
        char *j = wd_event_json(&e);
        printf("%s\n", j ? j : "{}");
        free(j);
        if (r.kind != WD_K_NONE) {
            char title[200], body[1500];
            wd_event_toast(&e, 0, 600, title, sizeof title, body, sizeof body);
            printf("  toast: %s\n  %s\n", title, body);
        } else {
            printf("  (a report type the watchdog does not alert on)\n");
        }
    }
    return rc;
}

static int cmd_top(int secs) {
    static const char *const argv[] = {"/bin/ps", "-Ao", "pid=,time=,comm=", NULL};
    size_t l1, l2;
    char *a = op_run(NULL, argv, &l1);
    if (!a) { fprintf(stderr, "watchdog: ps did not run\n"); return 1; }
    sleep((unsigned)secs);
    char *b = op_run(NULL, argv, &l2);
    if (!b) { free(a); fprintf(stderr, "watchdog: ps did not run\n"); return 1; }
    size_t cap = 8192;
    wd_proc *p = malloc(cap * sizeof *p), *c = malloc(cap * sizeof *c);
    if (!p || !c) { free(p); free(c); free(a); free(b); return 1; }
    size_t np = wd_parse_ps(a, l1, p, cap), nc = wd_parse_ps(b, l2, c, cap);
    wd_top t[10];
    size_t k = wd_top_compute(p, np, c, nc, secs, 0.5, t, 10);
    double la[3] = {0, 0, 0};
    getloadavg(la, 3);
    printf("load %.2f %.2f %.2f on %d CPUs; busiest over %d s:\n", la[0], la[1], la[2], ncpu(), secs);
    for (size_t i = 0; i < k; i++) {
        const char *h = wd_hint(WD_K_LOAD, t[i].name, NULL);
        printf("  %6.0f%%  %-24s pid %d%s%s\n", t[i].pct, t[i].name, t[i].pid, h ? "  - " : "", h ? h : "");
    }
    if (!k) printf("  nothing above 0.5%%\n");
    free(p); free(c); free(a); free(b);
    return 0;
}

static int load_conf(const opts *o, wd_config *c, char *path, size_t pn) {
    snprintf(path, pn, "%s/watchdog/watchdog.conf", o->support);
    wd_config_default(c);
    size_t n;
    char *t = wd_read_file(path, 64 * 1024, &n);
    if (t) { wd_config_parse(c, t, n); free(t); }
    return 0;
}

static int cmd_set(const opts *o, const char *key, const char *value) {
    wd_config c;
    char path[1200], dir[1100];
    load_conf(o, &c, path, sizeof path);
    if (wd_config_set(&c, key, value)) { fprintf(stderr, "watchdog: bad setting %s = %s (wsmg watchdog config lists them)\n", key, value); return 2; }
    snprintf(dir, sizeof dir, "%s/watchdog", o->support);
    char *text = wd_config_format(&c);
    if (!text || wd_mkdirs(dir) || wd_write_atomic(path, text, strlen(text))) {
        free(text);
        fprintf(stderr, "watchdog: cannot write %s\n", path);
        return 1;
    }
    free(text);
    printf("%s = %s (the watchdog picks it up within 30 s)\n", key, value);
    return 0;
}

static int usage(void) {
    fprintf(stderr, "usage: wsm-agent watchdog run | status [--json] | history [-n N] [--json] | scan FILE... | top [SECONDS]\n"
                    "                          | config | set KEY VALUE | test-notify     [--support DIR]\n");
    return 2;
}

int watchdog_main(int argc, char **argv) {
    opts o;
    if (setup(&o, &argc, argv)) return 1;
    if (argc < 2) return usage();
    const char *c = argv[1];
    int json = 0, count = 20;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) json = 1;
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) { count = atoi(argv[++i]); if (count < 1) count = 1; }
    }
    if (!strcmp(c, "run")) return cmd_run(&o);
    if (!strcmp(c, "status")) return cmd_status(&o, json);
    if (!strcmp(c, "history")) return cmd_history(&o, json, count);
    if (!strcmp(c, "scan")) return argc > 2 ? cmd_scan(argc - 2, argv + 2) : usage();
    if (!strcmp(c, "top")) { int s = argc > 2 ? atoi(argv[2]) : 2; return cmd_top(s < 1 ? 1 : s > 60 ? 60 : s); }
    if (!strcmp(c, "config")) {
        wd_config cf;
        char path[1200];
        load_conf(&o, &cf, path, sizeof path);
        char *t = wd_config_format(&cf);
        printf("# %s\n%s", path, t ? t : "");
        free(t);
        return 0;
    }
    if (!strcmp(c, "set")) return argc == 4 ? cmd_set(&o, argv[2], argv[3]) : usage();
    if (!strcmp(c, "test-notify")) {
        static wd_engine e;
        if (engine_for(&e, &o)) return 1;
        int rc = wd_engine_test_notify(&e, now_s());
        printf(rc ? "not queued\n" : "queued: it shows on Windows within a few seconds while WSM is connected\n");
        return rc ? 1 : 0;
    }
    if (!strcmp(c, "version")) { printf("wsm-agent watchdog 1\n"); return 0; }
    return usage();
}

#ifdef WSM_WATCHDOG_STANDALONE
int main(int argc, char **argv) { return watchdog_main(argc, argv); }
#endif
