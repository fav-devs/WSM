// The watchdog (wsm-agent watchdog), the daemon's state machine (docs/guest-watchdog.md). POSIX file I/O only: the macOS
// specifics (kqueue, launchctl, ps, load average) come in through wd_ops, so tests/guest/test_watchdog.c
// drives the whole flow on Linux with fakes.
//
// Files, all under <support>/watchdog/ (<support> = ~/Library/Application Support/WSM, or $WSM_SUPPORT_DIR):
//   watchdog.conf      settings (wd_config_parse); re-read when it changes
//   state.json         the latest state (wd_state_json), rewritten atomically when it changes, at least every 5 min
//   history.jsonl      append-only, one event per line; moved to history.1.jsonl beyond history_max_kb
//   seen               reports already handled (wd_seen)
//   rate               when each subject was last notified (wd_rate), so a restart does not repeat a toast
// Windows: a notification is an `N` line and the state for `wsm status` a `G` line in <support>/outbox.
#ifndef WSM_WATCHDOG_ENGINE_H
#define WSM_WATCHDOG_ENGINE_H
#include "wsm_watchdog_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    int (*loadavg)(void *ctx, double out[3]);                          // 0 or -1
    // Runs a program and returns what it printed (malloc'ed, NUL-terminated), NULL when it could not run.
    char *(*run)(void *ctx, const char *const argv[], size_t *len);
    void (*log)(void *ctx, const char *line);                          // may be NULL
} wd_ops;

#define WD_MAX_DIRS 4
#define WD_TICK_S 30           // the timer: load average every tick
#define WD_PRINTS_PER_SCAN 16  // `launchctl print <job>` calls per crash-loop scan, at most

typedef struct {
    wd_ops ops;
    wd_config cfg;
    char conf_path[1100];
    int64_t conf_mtime;
    char support[1024], dir[1100];
    char reports[WD_MAX_DIRS][1024]; int nreports;
    int uid, ncpu, pid;
    int64_t started;
    wd_seen seen; wd_rate rate; wd_loops loops; wd_load load; wd_runaways run; wd_state st;
    wd_proc *prev; size_t nprev; int64_t prev_t;
    wd_quiet quiet; int64_t quiet_mtime;  // wsm-quiet (written by wsm-trim.sh), re-read when it changes
    unsigned quieted;                   // loops, runaways and crash toasts left out because of it
    int64_t next_loops, next_ps;
    char state_sum[400]; int state_level; int64_t state_at;
    char host_sum[400]; int host_level; int64_t host_at;
    unsigned nid;
    int pending;                        // the last scan left a report for later (being written)
    unsigned scans, prints, ps_runs;    // for tests and `status --json`
} wd_engine;

// support: <support> (created when missing). report_dirs: the DiagnosticReports folders. boot_s: when
// macOS started (the first run reports what happened since then, panics included, and nothing older).
int wd_engine_init(wd_engine *e, const wd_ops *ops, const char *support, const char *const *report_dirs, size_t ndirs,
                   int uid, int ncpu, int64_t boot_s, int64_t now_s);
void wd_engine_free(wd_engine *e);
// Re-reads watchdog.conf when it changed (or force). 1 when it was (re)loaded.
int wd_engine_reload(wd_engine *e, int force);
// Looks for new reports in the DiagnosticReports folders. Returns how many were recorded. Sets
// e->pending when a report was left for a later scan (still being written).
int wd_engine_scan_reports(wd_engine *e, int64_t now_s);
// The timer: load average, processes and crash loops when due, state.json and the G line.
void wd_engine_tick(wd_engine *e, int64_t now_s);
// Records an event: history.jsonl, the state, and a Windows notification when the rate limit allows
// (rate key and gap per kind; none for load_ok and start). Returns 1 when a notification was queued.
int wd_engine_record(wd_engine *e, wd_event *ev, int64_t now_s);
// Writes state.json (and queues the G line) now when force, else when the rules say so.
void wd_engine_publish(wd_engine *e, int64_t now_s, int force);
// Queues a test notification (wsmg watchdog test-notify). 0 or -1.
int wd_engine_test_notify(wd_engine *e, int64_t now_s);

// Small file helpers shared with the command line.
char *wd_read_file(const char *path, size_t max, size_t *len);   // NULL when missing; at most max bytes
int wd_write_atomic(const char *path, const char *data, size_t len);
int wd_mkdirs(const char *path);                                   // mkdir -p, mode 0700

#ifdef __cplusplus
}
#endif
#endif
