// The watchdog (wsm-agent watchdog), the pure part (docs/guest-watchdog.md): no macOS API, no I/O. The daemon
// (wsm_watchdog_main.c) feeds it what it read; unit-tested on Linux (tests/guest/test_watchdog.c).
//
//   * reports:     a DiagnosticReports file (.panic, .ips, .crash) -> kind, process, one-line cause
//   * crash loops: `launchctl print` output -> per-job "runs" counters -> a loop, reported once
//   * load:        load average and per-process CPU (from `ps`) -> sustained high load, runaway processes
//   * hints:       a suggested action for the causes seen in WSM's VMs (bluetoothd, the simulator, ...)
//   * rate limits: one toast per subject per gap, and a cap per hour
//   * summary:     the one line `wsmg watchdog status` and `wsm status` show
#ifndef WSM_WATCHDOG_CORE_H
#define WSM_WATCHDOG_CORE_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- configuration
// <support>/watchdog/watchdog.conf, "key = value" lines, '#' comments. Unknown keys are ignored.
typedef struct {
    int enabled;            // enabled = on|off          (off: the daemon only keeps its state file fresh)
    int notify;             // notify = on|off           Windows notifications (history is always written)
    int notify_crashes;     // notify_crashes = on|off   toasts for app crashes (panics and loops always notify)
    int loop_runs;          // loop_runs = 5             a job restarted this many times ...
    int loop_window_s;      // loop_window_s = 600       ... within this many seconds is a crash loop
    int loop_scan_s;        // loop_scan_s = 60          how often launchd's job list is read
    int load_factor_x10;    // load_factor = 2.0         load1 above ncpu * this is "high"
    int load_sustain_s;     // load_sustain_s = 120      high for this long before it is reported
    int runaway_pct;        // runaway_pct = 90          a process above this % of one CPU ...
    int runaway_s;          // runaway_s = 600           ... for this long is a runaway
    int notify_gap_s;       // notify_gap_s = 3600       at most one toast per subject (process, job) per gap
    int notify_per_hour;    // notify_per_hour = 6       and at most this many toasts per hour in all
    int history_max_kb;     // history_max_kb = 1024     history.jsonl is rotated to history.1.jsonl beyond this
} wd_config;

void wd_config_default(wd_config *c);
int wd_config_parse(wd_config *c, const char *text, size_t n);   // 0; bad values keep the default
// "key = value" for one key; 0 if the key is known and the value valid (wsmg watchdog set).
int wd_config_set(wd_config *c, const char *key, const char *value);
// The whole configuration as "key = value" lines (malloc'ed).
char *wd_config_format(const wd_config *c);

// ---------------------------------------------------------------- DiagnosticReports
typedef enum { WD_K_NONE = 0, WD_K_PANIC, WD_K_CRASH, WD_K_JETSAM, WD_K_LOOP, WD_K_LOAD, WD_K_LOAD_OK,
               WD_K_RUNAWAY, WD_K_START } wd_kind;
const char *wd_kind_name(wd_kind k);   // "panic", "crash", "jetsam", "crash_loop", "load", "load_ok", "runaway", "start"

#define WD_NAME 96
#define WD_CAUSE 240
#define WD_HINT 320

typedef struct {
    wd_kind kind;             // WD_K_NONE: not a report the watchdog cares about (hangs, resource diagnostics, ...)
    char process[WD_NAME];    // the process (for a panic: the panicked task, "" when the report does not say)
    char cause[WD_CAUSE];     // one line: "pmap_page_protect: ..." / "EXC_BAD_ACCESS (SIGSEGV) at 0x0"
    char when[40];            // the report's own timestamp as written ("" when absent)
    int pid;                  // 0 when absent
} wd_report;

// True for a file name the watchdog reads: *.panic, *.ips, *.crash (not hidden, not a temp file).
int wd_report_name_ok(const char *name);
// Parses one report (the whole file or its first megabytes: a cut-off body is handled). name decides
// the format (.panic / .ips / .crash; the content decides too). Returns 0 and fills out (out->kind may
// be WD_K_NONE for a report type that is ignored), -1 when it is not readable as a report.
int wd_parse_report(const char *name, const char *text, size_t n, wd_report *out);

// A suggested action for an event about a process / job label with a cause, or NULL. Known: bluetoothd
// (no Bluetooth controller in the VM), the iOS simulator's first boot, Spotlight indexing, Xcode's
// build tools, kernel_task.
const char *wd_hint(wd_kind kind, const char *process, const char *cause);

// ---------------------------------------------------------------- launchd
typedef struct { char label[128]; int pid; int status; } wd_service;   // pid 0 = not running
// The "services = { ... }" block of `launchctl print system` / `launchctl print gui/<uid>`.
// Returns the number of entries written (at most max).
size_t wd_parse_services(const char *text, size_t n, wd_service *out, size_t max);
typedef struct { long runs; int last_exit; int pid; char state[24]; char program[160]; } wd_job;
// `launchctl print <domain>/<label>`: runs, last exit code, pid, state, program. 0, or -1 without "runs".
int wd_parse_job(const char *text, size_t n, wd_job *out);

#define WD_LOOP_MAX 128
#define WD_LOOP_SAMPLES 16
typedef struct {
    char label[128];
    char domain[16];          // "system" or "gui"
    int64_t t[WD_LOOP_SAMPLES]; long runs[WD_LOOP_SAMPLES]; int ns;   // (time, runs) samples, oldest first
    int64_t next_check;       // when `launchctl print` is worth running again for it
    int64_t backoff;          // seconds; doubles while runs does not move (loop_scan_s .. 900)
    int64_t last_growth;      // when runs last grew
    int64_t active_since;     // in a loop since (0: not in a loop)
    int last_exit;
    int last_pid;             // from the services list
    int quiet;                // this loop is of a job WSM disabled on purpose: not counted, not shown
    int64_t used;             // LRU
} wd_loop_entry;
typedef struct { wd_loop_entry e[WD_LOOP_MAX]; int64_t clock; } wd_loops;

void wd_loops_init(wd_loops *l);
// Should `launchctl print` run for this service now? (restarted since the last look, a non-zero last
// exit, or already tracked; obeys the per-job backoff). seen_pid is the pid from the services list.
int wd_loops_wants(wd_loops *l, const char *domain, const wd_service *s, int64_t now_s);
// Records a runs counter. Returns 1 when this observation starts a crash loop (the job restarted
// loop_runs times within loop_window_s), 0 otherwise (also while the same loop goes on). Whether it
// is notified is the rate limiter's call (key "loop:<domain>/<label>", a 24 hour gap, kept across
// restarts of the daemon): a loop is reported once, not on every restart.
int wd_loops_observe(wd_loops *l, const wd_config *c, const char *domain, const char *label, long runs,
                     int last_exit, int64_t now_s);
// Restarts within the window for a label (for the message), -1 when unknown.
long wd_loops_growth(const wd_loops *l, const char *domain, const char *label, int64_t window_s, int64_t now_s);
// Ends "active" for loops that stopped growing (no growth for a whole window). Number still active;
// the most restarted active one is written to *top (may be NULL). Quiet loops are not counted.
int wd_loops_settle(wd_loops *l, const wd_config *c, int64_t now_s, const wd_loop_entry **top);
// Marks the active loop of a label as quiet (until it ends; a new loop is looked at again).
void wd_loops_set_quiet(wd_loops *l, const char *domain, const char *label);

// ---------------------------------------------------------------- what WSM turns off on purpose
// wsm-trim.sh writes <support>/watchdog/wsm-quiet at every connect: "job <label>" for the launchd jobs it
// disables or boots out, "proc <name>" for the processes it freezes (SIGSTOP). Their crash loops and
// runaways are WSM's own doing, not news: they are not reported. '#' starts a comment; a name is the
// rest of the line (process names may contain spaces).
#define WD_QUIET_JOBS 256
#define WD_QUIET_PROCS 64
typedef struct {
    char job[WD_QUIET_JOBS][128]; int njob;
    char proc[WD_QUIET_PROCS][64]; int nproc;
} wd_quiet;
void wd_quiet_parse(wd_quiet *q, const char *text, size_t n);   // replaces what q held
int wd_quiet_has_job(const wd_quiet *q, const char *label);
int wd_quiet_has_proc(const wd_quiet *q, const char *name);
// `launchctl print-disabled <domain>` output: 1 when label is listed as disabled ("label" => disabled,
// or => true on older macOS), 0 otherwise.
int wd_parse_disabled(const char *text, size_t n, const char *label);

// ---------------------------------------------------------------- processes and load
#define WD_PROC_NAME 64
typedef struct { int pid; double cpu_s; char name[WD_PROC_NAME]; } wd_proc;
// `ps -Ao pid=,time=,comm=` (macOS: "[dd-]mm:ss.hh" or "hh:mm:ss.hh"; Linux "[dd-]hh:mm:ss").
// comm may be a full path (the basename is kept) and may contain spaces. Returns entries written.
size_t wd_parse_ps(const char *text, size_t n, wd_proc *out, size_t max);
// "1:23.45" -> 83.45 s; -1 when malformed.
double wd_parse_cputime(const char *s);

typedef struct { int pid; char name[WD_PROC_NAME]; double pct; } wd_top;   // pct: % of one CPU
// CPU use between two samples taken dt_s apart, highest first. A pid in cur but not in prev counts
// from 0 only when its whole CPU time fits in dt (it started in between); pid reuse (time went down)
// is skipped. Returns the number written (at most k), each above min_pct.
size_t wd_top_compute(const wd_proc *prev, size_t np, const wd_proc *cur, size_t nc, double dt_s,
                      double min_pct, wd_top *out, size_t k);

#define WD_RUNAWAY_MAX 32
typedef struct {
    struct { int pid; char name[WD_PROC_NAME]; int64_t since; int64_t last_seen; int reported; double pct; } e[WD_RUNAWAY_MAX];
} wd_runaways;
void wd_runaways_init(wd_runaways *r);
// Feeds the processes above runaway_pct over the last interval (interval_s long, ending now). Returns
// 1 and fills *found / *since for the first one that has now stayed above for runaway_s and was not
// reported before (once per process); 0 otherwise. Processes that dropped below are forgotten.
int wd_runaways_observe(wd_runaways *r, const wd_config *c, const wd_top *top, size_t n, int64_t interval_s,
                        int64_t now_s, wd_top *found, int64_t *since);
// Processes above the limit for runaway_s now; the busiest is written to *top (may be NULL).
int wd_runaways_active(const wd_runaways *r, const wd_config *c, int64_t now_s, wd_top *top);

typedef struct {
    int high;                 // load is above the threshold now (sustained or not)
    int64_t high_since;       // 0 when not high
    int reported;             // this episode was reported
    double peak;
    int64_t episode_start;
} wd_load;
void wd_load_init(wd_load *l);
// One load1 reading. Returns WD_K_LOAD when a sustained high-load episode begins (report it, with the
// top processes), WD_K_LOAD_OK when a reported episode ends (load below 70% of the threshold), else 0.
wd_kind wd_load_observe(wd_load *l, const wd_config *c, double load1, int ncpu, int64_t now_s);
double wd_load_threshold(const wd_config *c, int ncpu);

// ---------------------------------------------------------------- rate limit
#define WD_RATE_KEYS 64
typedef struct {
    struct { char key[128]; int64_t last; } e[WD_RATE_KEYS];
    int64_t sent[64]; int nsent;   // send times within the last hour
    unsigned suppressed;           // toasts held back since the last one that went out
} wd_rate;
void wd_rate_init(wd_rate *r);
// 1: notify now (recorded). 0: held back (counted in suppressed): the same key within gap_s, or
// notify_per_hour reached. key: "crash:clang", "loop:system/com.apple.bluetoothd", "load", ...
int wd_rate_allow(wd_rate *r, const wd_config *c, const char *key, int64_t gap_s, int64_t now_s);
// Kept in <support>/watchdog/rate so a restarted daemon does not report the same thing again:
// "<last> <key>" lines (keys older than 2 days are left out). malloc'ed / 0.
char *wd_rate_format(const wd_rate *r, int64_t now_s);
int wd_rate_parse(wd_rate *r, const char *text, size_t n);

// ---------------------------------------------------------------- reports already handled
// A report is new when its mtime is after the watermark, or equal to it with a name not handled yet
// (several reports can share a second). <support>/watchdog/seen: "<mark>" then one name per line.
#define WD_SEEN_NAMES 32
typedef struct { int64_t mark; char names[WD_SEEN_NAMES][160]; int n; } wd_seen;
void wd_seen_init(wd_seen *s, int64_t mark);
int wd_seen_is_new(const wd_seen *s, const char *name, int64_t mtime);
void wd_seen_add(wd_seen *s, const char *name, int64_t mtime);
char *wd_seen_format(const wd_seen *s);
int wd_seen_parse(wd_seen *s, const char *text, size_t n);   // 0, or -1 (s is then unchanged)

// ---------------------------------------------------------------- events, notifications, summary
typedef struct {
    wd_kind kind;
    int64_t t;                 // unix seconds
    char process[WD_NAME];
    char label[128];           // crash loops: the launchd label
    char cause[WD_CAUSE];
    char hint[WD_HINT];
    char file[160];            // reports: the file name
    long runs;                 // crash loops: restarts within the window
    double load1; int ncpu;    // load events
    wd_top top[5]; size_t ntop;
    int notified;              // a toast was queued
} wd_event;

// Builds the event for a parsed report.
void wd_event_from_report(wd_event *e, const wd_report *r, const char *file, int64_t now_s);
// One JSONL line (no newline) for history.jsonl. malloc'ed.
char *wd_event_json(const wd_event *e);
// Parses a history line back (status / history formatting). 0 or -1.
int wd_event_parse(const char *line, size_t n, wd_event *e);
// Title and body of the Windows notification for an event (UTF-8). extra_suppressed > 0 adds a line
// about toasts that were held back. window_s: the crash-loop window (for "N times in M min").
void wd_event_toast(const wd_event *e, unsigned extra_suppressed, int window_s, char *title, size_t tl,
                    char *body, size_t bl);
// The notification JSON of the host contract (docs/guest-host-protocol.md): id, bundle
// com.wsm.watchdog, app "WSM Watchdog", title, subtitle, body, time_iso. malloc'ed.
char *wd_notify_json(const char *id, const char *title, const char *body, int64_t now_s);
// "2026-12-15T10:00:00Z"
void wd_iso8601(int64_t unix_s, char out[32]);
// Text for an event in `wsmg watchdog history` (one line).
void wd_event_text(const wd_event *e, char *out, size_t n);

typedef enum { WD_OK = 0, WD_WARN = 1, WD_ALERT = 2 } wd_level;
const char *wd_level_name(wd_level l);
typedef struct {
    double load[3]; int ncpu;
    wd_top top[5]; size_t ntop; int64_t top_at;   // the busiest processes at the last sample
    wd_event last;  int have_last;          // the most recent notable event
    wd_event panic; int have_panic;         // the most recent kernel panic
    int loops_active; char loop_label[128]; long loop_runs; int loop_window_s;
    int runaways;    char runaway_name[WD_PROC_NAME]; double runaway_pct; int64_t runaway_since;
    int load_high;  double load_threshold;
    unsigned panics, crashes, loops;        // counts since the daemon started
} wd_state;
// Level and the one-line summary. Panics count for 24 hours, crashes for 1 hour.
wd_level wd_summary(const wd_state *s, int64_t now_s, char *out, size_t n);
// state.json: {"v":1,"level","summary","updated","load":[..],"ncpu","top":[..],"last":{event}|null,...}.
char *wd_state_json(const wd_state *s, int64_t now_s, int64_t since_s, int pid);
// The G line's payload JSON for the host: {"v":1,"level","summary","updated","load1","ncpu"}. malloc'ed.
char *wd_host_json(const wd_state *s, int64_t now_s);

#ifdef __cplusplus
}
#endif
#endif
