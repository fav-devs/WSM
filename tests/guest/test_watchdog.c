// Unit tests for the watchdog (wsm-agent watchdog, docs/guest-watchdog.md): report parsing against the fixtures in
// tests/fixtures/watchdog (panic text in its three forms, .ips crashes whole and cut off, JetsamEvent,
// an ignored report type, the old .crash text), launchd output, crash-loop counters, ps sampling,
// runaway and load detection, rate limiting, the seen watermark, event JSON and summaries, and the
// engine end to end with fake launchctl / ps / load average in a temporary support folder.
//   test_watchdog <fixtures dir> <tmp dir>
#define _POSIX_C_SOURCE 200809L
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/watchdog/wsm_watchdog_core.h"
#include "../../src/wsm-guest-agent/watchdog/wsm_watchdog_engine.h"
#include <dirent.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static const char *g_fix, *g_tmp;

static char *fixture(const char *name, size_t *len) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", g_fix, name);
    char *b = read_file(p, len);
    if (!b) fprintf(stderr, "missing fixture %s\n", p);
    return b;
}

static wd_report parse_fixture(const char *name) {
    size_t n;
    char *t = fixture(name, &n);
    wd_report r;
    memset(&r, 0, sizeof r);
    r.kind = (wd_kind)-1;
    if (t) { if (wd_parse_report(name, t, n, &r) != 0) r.kind = (wd_kind)-1; free(t); }
    return r;
}
#define CHECK_HAS(s, sub) do { const char *s_ = (s); g_checks++; if (!s_ || !strstr(s_, (sub))) { g_failures++; \
    fprintf(stderr, "%s:%d: CHECK_HAS failed: \"%s\" does not contain \"%s\"\n", __FILE__, __LINE__, s_ ? s_ : "(null)", (sub)); } } while (0)

// ---------------------------------------------------------------- reports

static void test_reports(void) {
    // Intel guest, macOS 12+ JSON form: the page fault in pmap_page_protect, under bluetoothd
    wd_report r = parse_fixture("panic-full-2026-12-14-101502.0002.panic");
    CHECK_INT(r.kind, WD_K_PANIC);
    CHECK_STR(r.process, "bluetoothd");
    CHECK_INT(r.pid, 412);
    CHECK_STR(r.cause, "Kernel trap at 0xffffff8013b1e2a7, type 14=page fault in pmap_page_protect_options");
    CHECK_STR(r.when, "2026-12-14 10:15:02.00 +0000");
    // quoted message with its source location
    r = parse_fixture("panic-full-2026-12-13-224110.0001.panic");
    CHECK_INT(r.kind, WD_K_PANIC);
    CHECK_STR(r.process, "bluetoothd");
    CHECK_INT(r.pid, 377);
    CHECK_STR(r.cause, "pmap_page_protect: page 0x7f3a2 is not managed, pmap 0xffffff86a1234560 (pmap.c:2181)");
    // the old plain-text panic
    r = parse_fixture("Kernel-2021-05-01-090000.panic");
    CHECK_INT(r.kind, WD_K_PANIC);
    CHECK_STR(r.process, "mds_stores");
    CHECK_STR(r.cause, "zalloc: zone map exhausted while allocating from zone kalloc.48 (zalloc.c:3466)");
    // a crash (.ips, bug_type 309) with an application-specific message
    r = parse_fixture("swift-frontend-2026-12-14-120041.ips");
    CHECK_INT(r.kind, WD_K_CRASH);
    CHECK_STR(r.process, "swift-frontend");
    CHECK_INT(r.pid, 51234);
    CHECK_STR(r.cause, "EXC_BAD_ACCESS (SIGSEGV) KERN_INVALID_ADDRESS at 0x0000000000000000; Fatal error: Unexpectedly "
                       "found nil while unwrapping an Optional value");
    // cut off: what the string scans find
    r = parse_fixture("clang-2026-12-14-120500.ips");
    CHECK_INT(r.kind, WD_K_CRASH);
    CHECK_STR(r.process, "clang");
    CHECK_STR(r.cause, "EXC_CRASH (SIGABRT)");
    r = parse_fixture("JetsamEvent-2026-12-14-130000.ips");
    CHECK_INT(r.kind, WD_K_JETSAM);
    CHECK_STR(r.process, "Simulator");
    r = parse_fixture("mds_stores_2026-12-14-140000.cpu_resource.ips");
    CHECK_INT(r.kind, WD_K_NONE);   // parsed, not alerted on
    r = parse_fixture("xcodebuild_2020-01-01-000000_mac.crash");
    CHECK_INT(r.kind, WD_K_CRASH);
    CHECK_STR(r.process, "xcodebuild");
    CHECK_INT(r.pid, 8812);
    CHECK_HAS(r.cause, "EXC_CRASH (SIGABRT); *** Terminating app");

    // junk
    wd_report j;
    CHECK(wd_parse_report("x.ips", "hello\nworld", 11, &j) != 0);
    CHECK(wd_parse_report("x.ips", "", 0, &j) != 0);
    CHECK(wd_parse_report("x.panic", "{\"bug_type\":\"210\"}\n{\"nothing\":1}", 31, &j) != 0);
    // a panic string with a control character and a very long line stays one bounded, valid line
    char big[3000];
    snprintf(big, sizeof big, "panic(cpu 0 caller 0x1): %s\x01tail\n", "");
    size_t bl = strlen(big);
    memset(big + bl, 'x', 2500);
    big[bl + 2500] = 0;
    CHECK(wd_parse_report("y.panic", big, strlen(big), &j) == 0);
    CHECK(strlen(j.cause) < WD_CAUSE);
    CHECK(strchr(j.cause, '\x01') == NULL);

    CHECK(wd_report_name_ok("panic-full-2026.panic"));
    CHECK(wd_report_name_ok("clang-2026.ips"));
    CHECK(wd_report_name_ok("old.crash"));
    CHECK(!wd_report_name_ok(".hidden.ips"));
    CHECK(!wd_report_name_ok("x.ips.tmp"));
    CHECK(!wd_report_name_ok("Retired"));
}

static void test_hints(void) {
    CHECK_HAS(wd_hint(WD_K_LOOP, "com.apple.bluetoothd", ""), "launchctl disable system/com.apple.bluetoothd");
    CHECK_HAS(wd_hint(WD_K_PANIC, "bluetoothd", ""), "Bluetooth");
    CHECK_HAS(wd_hint(WD_K_PANIC, "", "pmap_page_protect: x"), "Bluetooth");
    CHECK(wd_hint(WD_K_PANIC, "mds_stores", "zalloc") == NULL);   // load hints are not panic hints
    CHECK_HAS(wd_hint(WD_K_LOAD, "com.apple.CoreSimulator.CoreSimulatorService", NULL), "Simulator");
    CHECK_HAS(wd_hint(WD_K_LOAD, "launchd_sim", NULL), "sim-tune");
    CHECK_HAS(wd_hint(WD_K_LOAD, "mds_stores", NULL), "Spotlight");
    CHECK_HAS(wd_hint(WD_K_CRASH, "swift-frontend", ""), "build that ran it failed");
    CHECK_HAS(wd_hint(WD_K_JETSAM, "Simulator", ""), "more memory");
    CHECK(wd_hint(WD_K_CRASH, "Safari", "") == NULL);
}

// ---------------------------------------------------------------- configuration

static void test_config(void) {
    wd_config c;
    wd_config_default(&c);
    CHECK_INT(c.loop_runs, 5);
    const char *t = "# comment\nnotify = off\nloop_runs=3 # inline\nload_factor = 1.5\nrunaway_pct = abc\nfrob = 1\n"
                    "notify_per_hour = 61\nloop_window_s = 300\n";
    wd_config_parse(&c, t, strlen(t));
    CHECK_INT(c.notify, 0);
    CHECK_INT(c.loop_runs, 3);
    CHECK_INT(c.load_factor_x10, 15);
    CHECK_INT(c.runaway_pct, 90);       // bad value: the default stays
    CHECK_INT(c.notify_per_hour, 6);    // out of range
    CHECK_INT(c.loop_window_s, 300);
    CHECK(wd_config_set(&c, "nope", "1") != 0);
    CHECK(wd_config_set(&c, "enabled", "maybe") != 0);
    CHECK(wd_config_set(&c, "enabled", "off") == 0 && c.enabled == 0);
    char *f = wd_config_format(&c);
    wd_config d;
    wd_config_default(&d);
    wd_config_parse(&d, f, strlen(f));
    CHECK(memcmp(&c, &d, sizeof c) == 0);   // round trip
    CHECK_HAS(f, "load_factor = 1.5");
    free(f);
}

// ---------------------------------------------------------------- launchd and crash loops

static void test_launchd(void) {
    size_t n;
    char *t = fixture("launchctl-print-system.txt", &n);
    wd_service s[16];
    size_t k = t ? wd_parse_services(t, n, s, 16) : 0;
    CHECK_INT(k, 6);
    if (k == 6) {
        CHECK_STR(s[0].label, "com.apple.ftp-proxy");
        CHECK_INT(s[0].status, 78);
        CHECK_INT(s[1].pid, 102);
        CHECK_INT(s[1].status, 0);
        CHECK_STR(s[2].label, "com.apple.bluetoothd");
        CHECK_INT(s[2].pid, 0);
        CHECK_INT(s[2].status, 1);
        CHECK_INT(s[4].status, -9);
    }
    free(t);
    t = fixture("launchctl-print-bluetoothd.txt", &n);
    if (t) {
        char *r = strstr(t, "@RUNS@");
        memcpy(r, "1543  ", 6);
        wd_job j;
        CHECK(wd_parse_job(t, n, &j) == 0);
        CHECK_INT(j.runs, 1543);
        CHECK_INT(j.last_exit, 1);
        CHECK_STR(j.state, "spawn scheduled");
        CHECK_STR(j.program, "/usr/sbin/bluetoothd");
        CHECK_INT(j.pid, 0);   // the "port" and "active" lines in nested blocks are not the job's
        free(t);
    }
    wd_job j;
    CHECK(wd_parse_job("x = {\n\tstate = running\n}\n", 26, &j) != 0);   // no runs: not a job

    // a job restarting every 30 s (2 per scan): one loop, reported once
    wd_config c;
    wd_config_default(&c);
    wd_loops L;
    wd_loops_init(&L);
    wd_service bt = {"com.apple.bluetoothd", 0, 1};
    wd_service ok = {"com.apple.coreservicesd", 355, 0};
    CHECK(wd_loops_wants(&L, "system", &bt, 1000));   // last exit non-zero: worth a look
    CHECK(!wd_loops_wants(&L, "system", &ok, 1000));  // fine and untracked: not
    int hits = 0, first = -1;
    for (int i = 0; i < 20; i++) {
        int64_t now = 1000 + i * 60;
        CHECK(wd_loops_wants(&L, "system", &bt, now));
        int h = wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 1500 + 2 * i, 1, now);
        if (h && first < 0) first = i;
        hits += h;
    }
    CHECK_INT(hits, 1);
    CHECK_INT(first, 3);   // 6 restarts after three scans (>= 5)
    const wd_loop_entry *top;
    CHECK_INT(wd_loops_settle(&L, &c, 1000 + 19 * 60, &top), 1);
    CHECK(top && !strcmp(top->label, "com.apple.bluetoothd"));
    long g = wd_loops_growth(&L, "system", "com.apple.bluetoothd", c.loop_window_s, 1000 + 19 * 60);
    CHECK(g >= 20 && g <= 24);
    // it stops: after a whole window without growth the loop is over (backoff: looked at less often)
    int64_t t2 = 1000 + 20 * 60;
    for (int i = 0; i < 6; i++) { wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 1538, 1, t2); t2 += 120; }
    CHECK_INT(wd_loops_settle(&L, &c, t2, NULL), 0);
    CHECK(!wd_loops_wants(&L, "system", &bt, t2));   // backed off
    // ... and starts again: a new loop (the rate limiter decides whether that is notified)
    int again = 0;
    for (int i = 0; i < 8; i++) { t2 += 60; again += wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 1540 + 2 * i, 1, t2); }
    CHECK_INT(again, 1);

    // slow restarts (once in 5 min) are no loop
    wd_loops_init(&L);
    hits = 0;
    for (int i = 0; i < 30; i++) hits += wd_loops_observe(&L, &c, "gui/501", "com.example.agent", 10 + i, 1, 5000 + i * 300);
    CHECK_INT(hits, 0);
    // a counter that goes down (job reloaded) starts over instead of underflowing
    wd_loops_init(&L);
    wd_loops_observe(&L, &c, "system", "x", 100, 1, 0);
    CHECK_INT(wd_loops_observe(&L, &c, "system", "x", 2, 1, 60), 0);
    CHECK_INT(wd_loops_growth(&L, "system", "x", 600, 60), 0);
    // more jobs than slots: no crash, the oldest are forgotten
    wd_loops_init(&L);
    for (int i = 0; i < WD_LOOP_MAX * 2; i++) {
        char lb[32];
        snprintf(lb, sizeof lb, "job.%d", i);
        wd_loops_observe(&L, &c, "system", lb, 1, 1, i);
    }
    CHECK(wd_loops_growth(&L, "system", "job.0", 600, 300) < 0);

    // a loop of a job WSM turned off on purpose: marked quiet, not counted, until it ends
    wd_loops_init(&L);
    int qh = 0;
    for (int i = 0; i < 6; i++) qh += wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 10 + 2 * i, 1, 1000 + i * 60);
    CHECK_INT(qh, 1);
    wd_loops_set_quiet(&L, "system", "com.apple.bluetoothd");
    wd_loops_set_quiet(&L, "system", "not.tracked");   // unknown: nothing happens
    const wd_loop_entry *qt = (const wd_loop_entry *)1;
    CHECK_INT(wd_loops_settle(&L, &c, 1000 + 6 * 60, &qt), 0);
    CHECK(qt == NULL);
    // it stops, then loops again: a new loop is looked at afresh (not quiet until told so)
    int64_t q2 = 1000 + 6 * 60;
    for (int i = 0; i < 8; i++) { q2 += 120; wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 22, 1, q2); }
    CHECK_INT(wd_loops_settle(&L, &c, q2, NULL), 0);
    qh = 0;
    for (int i = 0; i < 6; i++) { q2 += 60; qh += wd_loops_observe(&L, &c, "system", "com.apple.bluetoothd", 24 + 2 * i, 1, q2); }
    CHECK_INT(qh, 1);
    CHECK_INT(wd_loops_settle(&L, &c, q2, NULL), 1);
}

static void test_quiet(void) {
    static wd_quiet q;
    const char *f = "# Written by wsm-trim.sh\njob com.apple.bluetoothd\n  job   com.apple.Siri.agent  # trailing\n"
                    "proc corespotlightd\nproc spotlightknowledged\njob com.apple.bluetoothd\nbogus line\njob\n"
                    "proc Some App  \njob   \n";
    wd_quiet_parse(&q, f, strlen(f));
    CHECK_INT(q.njob, 2);       // duplicates once; "job" alone and junk ignored
    CHECK_INT(q.nproc, 3);
    CHECK(wd_quiet_has_proc(&q, "Some App"));               // spaces inside a name are kept
    CHECK(!wd_quiet_has_proc(&q, "Some"));
    CHECK(wd_quiet_has_job(&q, "com.apple.bluetoothd"));
    CHECK(wd_quiet_has_job(&q, "com.apple.Siri.agent"));
    CHECK(!wd_quiet_has_job(&q, "com.apple.bluetooth"));   // whole labels only
    CHECK(wd_quiet_has_proc(&q, "corespotlightd"));
    CHECK(!wd_quiet_has_proc(&q, "com.apple.bluetoothd"));  // a job is not a process name
    wd_quiet_parse(&q, "", 0);                                // a missing file: nothing is quiet
    CHECK_INT(q.njob + q.nproc, 0);
    // more lines than slots: no overflow
    char *big = malloc(400 * 40);
    big[0] = 0;
    for (int i = 0; i < 400; i++) { char l[40]; snprintf(l, sizeof l, "job j.%d\nproc p%d\n", i, i); strcat(big, l); }
    wd_quiet_parse(&q, big, strlen(big));
    CHECK_INT(q.njob, WD_QUIET_JOBS);
    CHECK_INT(q.nproc, WD_QUIET_PROCS);
    free(big);

    size_t n;
    char *t = fixture("launchctl-print-disabled-system.txt", &n);
    CHECK(t != NULL);
    if (t) {
        CHECK(wd_parse_disabled(t, n, "com.apple.bluetoothd"));
        CHECK(wd_parse_disabled(t, n, "com.apple.ftp-proxy"));
        CHECK(!wd_parse_disabled(t, n, "com.apple.cvmsServ"));        // => enabled
        CHECK(!wd_parse_disabled(t, n, "com.apple.bluetooth"));       // a prefix is not the label
        CHECK(!wd_parse_disabled(t, n, "com.apple.coreservicesd"));   // not listed
        free(t);
    }
    t = fixture("launchctl-print-disabled-user-old.txt", &n);   // older macOS: true/false
    CHECK(t != NULL);
    if (t) {
        CHECK(wd_parse_disabled(t, n, "com.apple.Siri.agent"));
        CHECK(!wd_parse_disabled(t, n, "com.apple.photoanalysisd"));
        free(t);
    }
    CHECK(!wd_parse_disabled("", 0, "x"));
}

// ---------------------------------------------------------------- processes and load

static void test_procs(void) {
    CHECK(wd_parse_cputime("1:23.45") > 83.44 && wd_parse_cputime("1:23.45") < 83.46);
    CHECK(wd_parse_cputime("1:01:00.00") == 3660);
    CHECK(wd_parse_cputime("2-00:00:01") == 172801);
    CHECK(wd_parse_cputime("00:00:07") == 7);
    CHECK(wd_parse_cputime("x") < 0);
    CHECK(wd_parse_cputime("1:2:3:4") < 0 || wd_parse_cputime("1:2:3:4") >= 0);   // must not crash
    size_t n1, n2;
    char *a = fixture("ps-1.txt", &n1), *b = fixture("ps-2.txt", &n2);
    if (!a || !b) { free(a); free(b); return; }
    wd_proc p[32], q[32];
    size_t np = wd_parse_ps(a, n1, p, 32), nq = wd_parse_ps(b, n2, q, 32);
    CHECK_INT(np, 7);
    CHECK_INT(nq, 8);
    CHECK_STR(p[5].name, "Some App");   // a name with a space
    CHECK_STR(p[3].name, "com.apple.CoreSimulator.CoreSimulatorService");
    wd_top t[5];
    size_t k = wd_top_compute(p, np, q, nq, 30.0, 1.0, t, 5);
    CHECK_INT(k, 5);
    CHECK_STR(t[0].name, "Simulator");
    CHECK(t[0].pct > 309 && t[0].pct < 311);
    CHECK_STR(t[1].name, "Some App");
    CHECK_STR(t[2].name, "mds_stores");
    CHECK(t[2].pct > 89 && t[2].pct < 91);
    CHECK_STR(t[3].name, "clang");     // started in between: all of its time counts
    CHECK_STR(t[4].name, "com.apple.CoreSimulator.CoreSimulatorService");
    wd_top one[1];
    CHECK_INT(wd_top_compute(p, np, q, nq, 30.0, 1.0, one, 1), 1);
    CHECK_STR(one[0].name, "Simulator");
    CHECK_INT(wd_top_compute(p, np, q, nq, 0, 1.0, t, 5), 0);
    free(a);
    free(b);

    // runaway: Some App at 99 % for ten minutes, once
    wd_config c;
    wd_config_default(&c);
    wd_runaways R;
    wd_runaways_init(&R);
    wd_top hot[1] = {{900, "Some App", 99}};
    int hits = 0;
    wd_top found;
    int64_t since = 0;
    for (int i = 1; i <= 10; i++) hits += wd_runaways_observe(&R, &c, hot, 1, 120, i * 120, &found, &since);
    CHECK_INT(hits, 1);
    CHECK_STR(found.name, "Some App");
    CHECK_INT(since, 0);
    CHECK_INT(wd_runaways_active(&R, &c, 1200, &found), 1);
    // it calms down: forgotten; a later runaway of the same process is a new one
    CHECK_INT(wd_runaways_observe(&R, &c, hot, 0, 120, 1320, &found, &since), 0);
    CHECK_INT(wd_runaways_active(&R, &c, 1320, NULL), 0);

    // load: 8 CPUs, threshold 16, two minutes sustained
    wd_load L;
    wd_load_init(&L);
    CHECK_INT(wd_load_observe(&L, &c, 400, 8, 0), WD_K_NONE);
    CHECK_INT(wd_load_observe(&L, &c, 380, 8, 60), WD_K_NONE);
    CHECK_INT(wd_load_observe(&L, &c, 390, 8, 120), WD_K_LOAD);
    CHECK_INT(wd_load_observe(&L, &c, 300, 8, 150), WD_K_NONE);   // reported once
    CHECK_INT(wd_load_observe(&L, &c, 14, 8, 180), WD_K_NONE);    // just under the line: hysteresis
    CHECK_INT(wd_load_observe(&L, &c, 5, 8, 210), WD_K_LOAD_OK);
    CHECK(L.peak >= 400);
    // a short spike is not reported, and its end says nothing
    wd_load_init(&L);
    CHECK_INT(wd_load_observe(&L, &c, 50, 8, 0), WD_K_NONE);
    CHECK_INT(wd_load_observe(&L, &c, 2, 8, 30), WD_K_NONE);
}

// ---------------------------------------------------------------- rate limit and seen

static void test_rate_seen(void) {
    wd_config c;
    wd_config_default(&c);
    wd_rate r;
    wd_rate_init(&r);
    CHECK(wd_rate_allow(&r, &c, "crash:clang", 3600, 1000));
    CHECK(!wd_rate_allow(&r, &c, "crash:clang", 3600, 2000));
    CHECK_INT(r.suppressed, 1);
    CHECK(wd_rate_allow(&r, &c, "crash:clang", 3600, 4700));
    CHECK(wd_rate_allow(&r, &c, "panic:a", 0, 4701));
    CHECK(wd_rate_allow(&r, &c, "panic:b", 0, 4702));
    CHECK(wd_rate_allow(&r, &c, "load", 3600, 4703));
    CHECK(wd_rate_allow(&r, &c, "jetsam", 3600, 4704));
    CHECK(wd_rate_allow(&r, &c, "x1", 0, 4705));            // the 6th within the hour (1000 is older)
    CHECK(!wd_rate_allow(&r, &c, "x2", 0, 4706));           // the cap
    CHECK(wd_rate_allow(&r, &c, "x2", 0, 4700 + 3601));     // an hour later
    // persisted: a restarted daemon keeps the gaps
    char *f = wd_rate_format(&r, 9000);
    wd_rate r2;
    wd_rate_parse(&r2, f, strlen(f));
    free(f);
    CHECK(!wd_rate_allow(&r2, &c, "crash:clang", 3600, 5000));
    CHECK(!wd_rate_allow(&r2, &c, "load", 3600, 4703 + 3599));
    // a crash loop: once a day
    CHECK(wd_rate_allow(&r2, &c, "loop:system/com.apple.bluetoothd", 86400, 10000));
    CHECK(!wd_rate_allow(&r2, &c, "loop:system/com.apple.bluetoothd", 86400, 10000 + 86399));
    // many keys: the oldest slot is reused
    wd_rate_init(&r);
    c.notify_per_hour = 60;
    for (int i = 0; i < WD_RATE_KEYS + 10; i++) {
        char k[16];
        snprintf(k, sizeof k, "k%d", i);
        wd_rate_allow(&r, &c, k, 100, i * 100);   // spread out, so the hourly cap does not interfere
    }
    CHECK(wd_rate_allow(&r, &c, "k0", 100, 1000000));

    wd_seen s;
    wd_seen_init(&s, 100);
    CHECK(!wd_seen_is_new(&s, "a.ips", 99));
    CHECK(wd_seen_is_new(&s, "a.ips", 100));
    wd_seen_add(&s, "a.ips", 100);
    CHECK(!wd_seen_is_new(&s, "a.ips", 100));
    CHECK(wd_seen_is_new(&s, "b.ips", 100));     // same second, another report
    wd_seen_add(&s, "c.ips", 150);
    CHECK(!wd_seen_is_new(&s, "b.ips", 100));
    CHECK(wd_seen_is_new(&s, "d.ips", 151));
    f = wd_seen_format(&s);
    wd_seen t;
    CHECK(wd_seen_parse(&t, f, strlen(f)) == 0);
    CHECK_INT(t.mark, 150);
    CHECK(!wd_seen_is_new(&t, "c.ips", 150));
    free(f);
    CHECK(wd_seen_parse(&t, "junk\n", 5) != 0);
    CHECK_INT(t.mark, 150);   // unchanged
}

// ---------------------------------------------------------------- events and summary

static void test_events(void) {
    wd_event e;
    memset(&e, 0, sizeof e);
    e.kind = WD_K_LOOP;
    e.t = 1797300000;
    snprintf(e.label, sizeof e.label, "system/com.apple.bluetoothd");
    snprintf(e.process, sizeof e.process, "bluetoothd");
    snprintf(e.cause, sizeof e.cause, "last exit code 1");
    e.runs = 20;
    snprintf(e.hint, sizeof e.hint, "%s", wd_hint(WD_K_LOOP, "com.apple.bluetoothd", e.cause));
    e.notified = 1;
    char *j = wd_event_json(&e);
    wd_event back;
    CHECK(j && wd_event_parse(j, strlen(j), &back) == 0);
    CHECK_INT(back.kind, WD_K_LOOP);
    CHECK_STR(back.label, e.label);
    CHECK_INT(back.runs, 20);
    CHECK_INT(back.notified, 1);
    CHECK_STR(back.hint, e.hint);
    free(j);
    char title[200], body[1500];
    wd_event_toast(&e, 2, 600, title, sizeof title, body, sizeof body);
    CHECK_STR(title, "com.apple.bluetoothd keeps crashing on the Mac");
    CHECK_HAS(body, "launchd restarted it 20 times in 10 min (last exit code 1).");
    CHECK_HAS(body, "launchctl disable system/com.apple.bluetoothd");
    CHECK_HAS(body, "2 more alerts held back");
    // an unknown job gets the generic advice, with sudo only for the system domain
    e.hint[0] = 0;
    snprintf(e.label, sizeof e.label, "gui/501/com.example.agent");
    snprintf(e.process, sizeof e.process, "agent");
    wd_event_toast(&e, 0, 600, title, sizeof title, body, sizeof body);
    CHECK_HAS(body, "log show --last 10m --predicate 'process == \"agent\"'");
    CHECK_HAS(body, ": launchctl disable gui/501/com.example.agent");
    CHECK(!strstr(body, "held back"));
    // the load event names the culprits
    memset(&e, 0, sizeof e);
    e.kind = WD_K_LOAD;
    e.load1 = 402.3;
    e.ncpu = 8;
    e.ntop = 2;
    e.top[0] = (wd_top){800, "Simulator", 310};
    e.top[1] = (wd_top){355, "mds_stores", 90};
    wd_event_toast(&e, 0, 600, title, sizeof title, body, sizeof body);
    CHECK_STR(title, "The Mac is slow: load 402 on 8 CPUs");
    CHECK_HAS(body, "Busiest: Simulator 310%, mds_stores 90%");
    j = wd_event_json(&e);
    CHECK(j && wd_event_parse(j, strlen(j), &back) == 0 && back.ntop == 2 && !strcmp(back.top[1].name, "mds_stores"));
    free(j);
    // the notification JSON of the host contract
    char *nj = wd_notify_json("wd-1-2-3", "T \"q\"", "line1\nline2", 1797300000);
    char err[64];
    wj *v = nj ? wj_parse(nj, strlen(nj), err, sizeof err) : NULL;
    CHECK(v && v->t == WJ_OBJ);
    if (v) {
        CHECK_STR(wj_str(wj_get(v, "bundle")), "com.wsm.watchdog");
        CHECK_STR(wj_str(wj_get(v, "app")), "WSM Watchdog");
        CHECK_STR(wj_str(wj_get(v, "title")), "T \"q\"");
        CHECK_STR(wj_str(wj_get(v, "time_iso")), "2026-12-15T02:00:00Z");
    }
    wj_free(v);
    free(nj);
    CHECK(wd_event_parse("{\"t\":1,\"kind\":\"nope\"}", 21, &back) != 0);
    CHECK(wd_event_parse("not json", 8, &back) != 0);

    // summary priority: crash loop > panic (24 h) > high load > runaway > recent crash > ok
    wd_state s;
    memset(&s, 0, sizeof s);
    s.ncpu = 8;
    s.load[0] = 1.25;
    char sum[400];
    CHECK_INT(wd_summary(&s, 1000, sum, sizeof sum), WD_OK);
    CHECK_STR(sum, "ok: load 1.2 on 8 CPUs");
    s.have_last = 1;
    s.last.kind = WD_K_CRASH;
    s.last.t = 1000;
    snprintf(s.last.process, sizeof s.last.process, "clang");
    snprintf(s.last.cause, sizeof s.last.cause, "EXC_CRASH (SIGABRT)");
    CHECK_INT(wd_summary(&s, 1000 + 600, sum, sizeof sum), WD_WARN);
    CHECK_STR(sum, "clang crashed 10 min ago: EXC_CRASH (SIGABRT)");
    CHECK_INT(wd_summary(&s, 1000 + 3601, sum, sizeof sum), WD_OK);   // an hour later: forgotten
    s.load_high = 1;
    s.load[0] = 402.3;
    s.ntop = 1;
    s.top[0] = (wd_top){800, "Simulator", 310};
    CHECK_INT(wd_summary(&s, 2000, sum, sizeof sum), WD_WARN);
    CHECK_STR(sum, "slow: load 402.3 on 8 CPUs; busiest: Simulator 310%");
    s.have_panic = 1;
    s.panic.kind = WD_K_PANIC;
    s.panic.t = 2000 - 7200;
    snprintf(s.panic.process, sizeof s.panic.process, "bluetoothd");
    snprintf(s.panic.cause, sizeof s.panic.cause, "page fault in pmap_page_protect_options");
    CHECK_INT(wd_summary(&s, 2000, sum, sizeof sum), WD_ALERT);
    CHECK_STR(sum, "kernel panic 2 h ago: page fault in pmap_page_protect_options (bluetoothd)");
    s.loops_active = 2;
    snprintf(s.loop_label, sizeof s.loop_label, "com.apple.bluetoothd");
    s.loop_runs = 20;
    s.loop_window_s = 600;
    CHECK_INT(wd_summary(&s, 2000, sum, sizeof sum), WD_ALERT);
    CHECK_STR(sum, "crash loop: com.apple.bluetoothd restarted 20 times in 10 min (+1 more)");
    char *sj = wd_state_json(&s, 2000, 1000, 42);
    v = sj ? wj_parse(sj, strlen(sj), err, sizeof err) : NULL;
    CHECK(v && v->t == WJ_OBJ);
    if (v) {
        CHECK_STR(wj_str(wj_get(v, "level")), "alert");
        const wj *lp = wj_get(v, "last_panic");
        CHECK(lp && lp->t == WJ_OBJ);
    }
    wj_free(v);
    free(sj);
    char *hj = wd_host_json(&s, 2000);
    v = hj ? wj_parse(hj, strlen(hj), err, sizeof err) : NULL;
    CHECK(v && v->t == WJ_OBJ && !strcmp(wj_str(wj_get(v, "level")), "alert"));
    wj_free(v);
    free(hj);
}

// ---------------------------------------------------------------- the engine, end to end

typedef struct {
    int64_t now, ps_last;
    double load;
    double sim_rate, app_rate;          // CPUs used by Simulator and Some App (mds_stores: 0.1 always)
    double sim_cpu, app_cpu, mds_cpu;   // their CPU time so far
    long bt_runs;
    int bt_step;
    unsigned ps_calls, print_calls, disabled_calls;
    char disabled_sys[2048], disabled_user[2048];
    char print_sys[64 * 1024], print_bt[8 * 1024], print_gui[4096];
} fake;

static int f_load(void *ctx, double out[3]) { fake *f = ctx; out[0] = out[1] = out[2] = f->load; return 0; }
static char *dupn(const char *s, size_t *len) { size_t l = strlen(s); char *d = malloc(l + 1); memcpy(d, s, l + 1); *len = l; return d; }
static char *f_run(void *ctx, const char *const argv[], size_t *len) {
    fake *f = ctx;
    if (strstr(argv[0], "ps")) {
        if (f->ps_last) {
            double dt = (double)(f->now - f->ps_last);
            f->sim_cpu += dt * f->sim_rate;
            f->app_cpu += dt * f->app_rate;
            f->mds_cpu += dt * 0.1;
        }
        f->ps_last = f->now;
        f->ps_calls++;
        char b[1024];
        snprintf(b, sizeof b, "  800 %ld:%05.2f /Applications/Simulator.app/Contents/MacOS/Simulator\n"
                              "  900 %ld:%05.2f /Applications/Some App.app/Contents/MacOS/Some App\n"
                              "  355 %ld:%05.2f /System/Library/mds_stores\n",
                 (long)f->sim_cpu / 60, f->sim_cpu - (double)((long)f->sim_cpu / 60 * 60), (long)f->app_cpu / 60,
                 f->app_cpu - (double)((long)f->app_cpu / 60 * 60), (long)f->mds_cpu / 60,
                 f->mds_cpu - (double)((long)f->mds_cpu / 60 * 60));
        return dupn(b, len);
    }
    if (!strcmp(argv[1], "print-disabled")) {
        f->disabled_calls++;
        if (!strcmp(argv[2], "system")) return dupn(f->disabled_sys, len);
        if (!strcmp(argv[2], "user/501")) return dupn(f->disabled_user, len);
        return dupn("disabled services = {\n}\n", len);
    }
    if (!strcmp(argv[2], "system")) return dupn(f->print_sys, len);
    if (!strncmp(argv[2], "gui/", 4) && !strchr(argv[2] + 4, '/')) return dupn(f->print_gui, len);
    f->print_calls++;
    if (!strcmp(argv[2], "system/com.apple.bluetoothd")) {
        char *b = malloc(sizeof f->print_bt + 32);
        snprintf(b, sizeof f->print_bt + 32, "%s", f->print_bt);
        char *r = strstr(b, "@RUNS@");
        if (r) { char num[16]; snprintf(num, sizeof num, "%-6ld", f->bt_runs); memcpy(r, num, 6); }
        *len = strlen(b);
        return b;
    }
    return dupn("x = {\n\truns = 1\n\tlast exit code = 78\n}\n", len);   // the other failed jobs: steady
}

static int count_files(const char *dir, const char *part) {
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *de;
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) if (strstr(de->d_name, part)) n++;
    closedir(d);
    return n;
}
static int count_lines(const char *path, const char *part) {
    size_t n;
    char *t = read_file(path, &n);
    int k = 0;
    if (!t) return 0;
    for (char *p = t; (p = strstr(p, part)) != NULL; p++) k++;
    free(t);
    return k;
}
static void copy_fixture(const char *name, const char *dir, int64_t mtime) {
    size_t n;
    char *t = fixture(name, &n);
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (f && t) fwrite(t, 1, n, f);
    if (f) fclose(f);
    free(t);
    struct timeval tv[2] = {{(time_t)mtime, 0}, {(time_t)mtime, 0}};
    utimes(p, tv);
}

static void test_engine(void) {
    char sup[1024], rep[1100], rep2[1100], hist[1200], outbox[1200], cmd[1200];
    snprintf(sup, sizeof sup, "%s/wd-engine", g_tmp);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", sup);
    if (system(cmd) != 0) return;
    snprintf(rep, sizeof rep, "%s/user-reports", sup);
    snprintf(rep2, sizeof rep2, "%s/system-reports", sup);
    wd_mkdirs(rep);
    wd_mkdirs(rep2);
    snprintf(hist, sizeof hist, "%s/watchdog/history.jsonl", sup);
    snprintf(outbox, sizeof outbox, "%s/outbox", sup);
    int64_t boot = 1797300000, t0 = boot + 600;
    // before this boot: never reported; after it: the panic that caused the reboot, and a crash
    copy_fixture("xcodebuild_2020-01-01-000000_mac.crash", rep, boot - 86400);
    copy_fixture("panic-full-2026-12-14-101502.0002.panic", rep2, boot + 60);
    copy_fixture("swift-frontend-2026-12-14-120041.ips", rep, boot + 300);
    copy_fixture("mds_stores_2026-12-14-140000.cpu_resource.ips", rep, boot + 301);

    static fake F;
    memset(&F, 0, sizeof F);
    size_t n;
    char *t;
    if ((t = fixture("launchctl-print-system.txt", &n))) { snprintf(F.print_sys, sizeof F.print_sys, "%s", t); free(t); }
    if ((t = fixture("launchctl-print-bluetoothd.txt", &n))) { snprintf(F.print_bt, sizeof F.print_bt, "%s", t); free(t); }
    if ((t = fixture("launchctl-print-gui.txt", &n))) { snprintf(F.print_gui, sizeof F.print_gui, "%s", t); free(t); }
    F.now = t0;
    F.load = 1.0;
    F.bt_runs = 900;
    wd_ops ops = {&F, f_load, f_run, NULL};
    const char *dirs[2] = {rep, rep2};
    static wd_engine E;
    CHECK(wd_engine_init(&E, &ops, sup, dirs, 2, 501, 8, boot, t0) == 0);
    E.cfg.notify = 1;   // opt-in (off by default): these cases are about the notifications

    CHECK_INT(wd_engine_scan_reports(&E, t0), 2);   // the panic and the crash; not the old one, not the diagnostic
    CHECK_INT(count_lines(hist, "\"kind\":\"panic\""), 1);
    CHECK_INT(count_lines(hist, "\"kind\":\"crash\""), 1);
    CHECK_INT(count_files(outbox, "-N-"), 2);
    CHECK_INT(count_files(outbox, "-G.line"), 1);
    CHECK_INT(wd_engine_scan_reports(&E, t0 + 5), 0);  // nothing new: nothing again
    // a new crash of the same program within the hour: recorded, not notified
    copy_fixture("clang-2026-12-14-120500.ips", rep, t0 + 10);
    char p2[1300];
    snprintf(p2, sizeof p2, "%s/clang-2026-12-14-120500.ips", rep);
    char p3[1300];
    snprintf(p3, sizeof p3, "%s/swift-frontend-again.ips", rep);
    rename(p2, p3);   // its name does not matter; its process does (swift-frontend's report renamed: clang inside)
    CHECK_INT(wd_engine_scan_reports(&E, t0 + 20), 1);
    CHECK_INT(count_files(outbox, "-N-"), 3);           // clang: another process, notified
    copy_fixture("swift-frontend-2026-12-14-120041.ips", rep2, t0 + 30);
    CHECK_INT(wd_engine_scan_reports(&E, t0 + 40), 1);
    CHECK_INT(count_files(outbox, "-N-"), 3);           // swift-frontend again: held back
    CHECK_INT(count_lines(hist, "\"notified\":false"), 1);

    // the state names the panic (alert) and survives a restart of the daemon
    char sp[1200];
    snprintf(sp, sizeof sp, "%s/watchdog/state.json", sup);
    t = read_file(sp, &n);
    CHECK_HAS(t, "\"level\":\"alert\"");
    CHECK_HAS(t, "kernel panic");
    free(t);

    // crash loop: bluetoothd restarts twice a minute; scans once a minute
    int64_t now = t0 + 60;
    for (int i = 0; i < 12; i++) {
        F.now = now;
        F.bt_runs += 2;
        wd_engine_tick(&E, now);
        now += 60;
    }
    CHECK_INT(count_lines(hist, "\"kind\":\"crash_loop\""), 1);
    CHECK_HAS(E.st.loop_label, "com.apple.bluetoothd");
    CHECK_INT(E.st.loops_active, 1);
    CHECK_INT(count_files(outbox, "-N-"), 4);
    CHECK(E.prints <= 12 * WD_PRINTS_PER_SCAN);
    t = read_file(hist, &n);
    CHECK_HAS(t, "\"label\":\"system/com.apple.bluetoothd\"");
    CHECK_HAS(t, "launchctl disable system/com.apple.bluetoothd");
    free(t);
    // the other failed jobs (exit 78, -9) are looked at, then backed off: few prints per scan later on
    unsigned before = E.prints;
    for (int i = 0; i < 10; i++) { F.now = now; F.bt_runs += 2; wd_engine_tick(&E, now); now += 60; }
    CHECK(E.prints - before <= 10 + 4);   // bluetoothd every scan, the steady ones rarely
    CHECK_INT(count_lines(hist, "\"kind\":\"crash_loop\""), 1);   // still the same loop: not again

    // the daemon restarts (an update): the loop is seen again, but not notified again
    wd_engine_free(&E);
    CHECK(wd_engine_init(&E, &ops, sup, dirs, 2, 501, 8, boot, now) == 0);
    E.cfg.notify = 1;   // opt-in (off by default): these cases are about the notifications
    CHECK_INT(wd_engine_scan_reports(&E, now), 0);   // the seen watermark persisted
    CHECK(E.st.have_panic);                          // and the panic stays in the summary
    for (int i = 0; i < 6; i++) { F.now = now; F.bt_runs += 2; wd_engine_tick(&E, now); now += 60; }
    CHECK_INT(count_lines(hist, "\"kind\":\"crash_loop\""), 2);
    CHECK_INT(count_files(outbox, "-N-"), 4);

    // load: the simulator's first boot (load 400 on 8 CPUs) - reported once with the culprits named
    F.load = 400;
    F.sim_rate = 3.1;
    for (int i = 0; i < 8; i++) { F.now = now; wd_engine_tick(&E, now); now += 30; }
    CHECK_INT(count_lines(hist, "\"kind\":\"load\""), 1);
    t = read_file(hist, &n);
    CHECK_HAS(t, "\"top\":[{\"pid\":800,\"name\":\"Simulator\",\"cpu\":310}");
    CHECK_HAS(t, "Simulator is booting a device");
    free(t);
    CHECK(E.st.load_high);
    F.load = 2;
    F.sim_rate = 0;
    F.app_rate = 0.99;
    for (int i = 0; i < 2; i++) { F.now = now; wd_engine_tick(&E, now); now += 30; }
    CHECK_INT(count_lines(hist, "\"kind\":\"load_ok\""), 1);
    CHECK(!E.st.load_high);
    // Some App at 99 % for over ten minutes: a runaway, once
    for (int i = 0; i < 12; i++) { F.now = now; wd_engine_tick(&E, now); now += 60; }
    CHECK_INT(count_lines(hist, "\"kind\":\"runaway\""), 1);
    CHECK_HAS(E.st.runaway_name, "Some App");
    // the snapshot for Windows: only the newest G line waits in the outbox
    CHECK_INT(count_files(outbox, "-G.line"), 1);
    // notifications off: recorded, never queued
    char cp[1200];
    snprintf(cp, sizeof cp, "%s/watchdog/watchdog.conf", sup);
    FILE *cf = fopen(cp, "w");
    if (cf) { fputs("notify = off\n", cf); fclose(cf); }
    struct timeval tv[2] = {{(time_t)now, 0}, {(time_t)now, 0}};
    utimes(cp, tv);
    wd_engine_reload(&E, 0);
    CHECK_INT(E.cfg.notify, 0);
    int nq = count_files(outbox, "-N-");
    copy_fixture("JetsamEvent-2026-12-14-130000.ips", rep2, now);
    CHECK_INT(wd_engine_scan_reports(&E, now + 10), 1);
    CHECK_INT(count_files(outbox, "-N-"), nq);
    // the test notification goes out whatever the settings
    CHECK(wd_engine_test_notify(&E, now) == 0);
    CHECK_INT(count_files(outbox, "-N-"), nq + 1);
    // a report still being written is left for the next scan, then read
    copy_fixture("Kernel-2021-05-01-090000.panic", rep2, now + 100);
    CHECK_INT(wd_engine_scan_reports(&E, now + 100), 0);
    CHECK(E.pending);
    CHECK_INT(wd_engine_scan_reports(&E, now + 105), 1);
    // history rotation
    E.cfg.history_max_kb = 16;
    for (int i = 0; i < 100; i++) {
        wd_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = WD_K_LOAD_OK;
        ev.t = now;
        snprintf(ev.cause, sizeof ev.cause, "%0200d", i);
        wd_engine_record(&E, &ev, now);
    }
    char h1[1200];
    snprintf(h1, sizeof h1, "%s/watchdog/history.1.jsonl", sup);
    struct stat st;
    CHECK(stat(h1, &st) == 0);
    CHECK(stat(hist, &st) == 0 && st.st_size <= 17 * 1024 + 400);
    wd_engine_free(&E);
}

// WSM's own doing is not news: jobs wsm-trim.sh turned off (wsm-quiet, or disabled in launchd) and the
// processes it froze are left out of crash loops, runaways and crash toasts.
static void quiet_engine_run(const char *name, const char *quiet, const char *disabled_sys, int want_loops) {
    char sup[1024], rep[1100], hist[1200], outbox[1200], cmd[1200], qp[1200];
    snprintf(sup, sizeof sup, "%s/wd-quiet-%s", g_tmp, name);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", sup);
    if (system(cmd) != 0) return;
    snprintf(rep, sizeof rep, "%s/reports", sup);
    wd_mkdirs(rep);
    snprintf(hist, sizeof hist, "%s/watchdog/history.jsonl", sup);
    snprintf(outbox, sizeof outbox, "%s/outbox", sup);
    snprintf(qp, sizeof qp, "%s/watchdog", sup);
    wd_mkdirs(qp);
    snprintf(qp, sizeof qp, "%s/watchdog/wsm-quiet", sup);
    if (quiet) { FILE *qf = fopen(qp, "w"); if (qf) { fputs(quiet, qf); fclose(qf); } }
    static fake F;
    memset(&F, 0, sizeof F);
    size_t n;
    char *t;
    if ((t = fixture("launchctl-print-system.txt", &n))) { snprintf(F.print_sys, sizeof F.print_sys, "%s", t); free(t); }
    if ((t = fixture("launchctl-print-bluetoothd.txt", &n))) { snprintf(F.print_bt, sizeof F.print_bt, "%s", t); free(t); }
    if ((t = fixture("launchctl-print-gui.txt", &n))) { snprintf(F.print_gui, sizeof F.print_gui, "%s", t); free(t); }
    if (disabled_sys) snprintf(F.disabled_sys, sizeof F.disabled_sys, "%s", disabled_sys);
    int64_t boot = 1797300000, now = boot + 600;
    F.now = now;
    F.load = 1.0;
    F.bt_runs = 900;
    wd_ops ops = {&F, f_load, f_run, NULL};
    const char *dirs[1] = {rep};
    static wd_engine E;
    CHECK(wd_engine_init(&E, &ops, sup, dirs, 1, 501, 8, boot, now) == 0);
    E.cfg.notify = 1;   // opt-in (off by default): these cases are about the notifications
    // bluetoothd restarts twice a minute; "Some App" spins at 99 % for 15 minutes
    F.app_rate = 0.99;
    for (int i = 0; i < 15; i++) { F.now = now; F.bt_runs += 2; wd_engine_tick(&E, now); now += 60; }
    CHECK_INT(count_lines(hist, "\"kind\":\"crash_loop\""), want_loops);
    CHECK_INT(E.st.loops_active, want_loops);
    CHECK(F.disabled_calls <= 2);   // print-disabled only when a loop starts, not every scan
    int quiet_app = quiet && strstr(quiet, "proc Some App") != NULL;
    CHECK_INT(count_lines(hist, "\"kind\":\"runaway\""), quiet_app ? 0 : 1);
    CHECK_INT(E.st.runaways, quiet_app ? 0 : 1);
    // a crash of a frozen process: in the history, no toast
    int before = count_files(outbox, "-N-");
    copy_fixture("swift-frontend-2026-12-14-120041.ips", rep, now);
    CHECK_INT(wd_engine_scan_reports(&E, now + 10), 1);
    int quiet_swift = quiet && strstr(quiet, "proc swift-frontend") != NULL;
    CHECK_INT(count_files(outbox, "-N-"), before + (quiet_swift ? 0 : 1));
    CHECK_INT(count_lines(hist, "\"kind\":\"crash\""), 1);
    wd_engine_free(&E);
}

static void test_engine_quiet(void) {
    size_t n;
    char *dis = fixture("launchctl-print-disabled-system.txt", &n);
    // listed by wsm-trim.sh: no loop, no runaway of the frozen app, no crash toast
    quiet_engine_run("listed", "# wsm-trim.sh\njob com.apple.bluetoothd\nproc Some App\nproc swift-frontend\n", NULL, 0);
    // not listed, but disabled in launchd: no loop either (runaways and crashes still reported)
    quiet_engine_run("disabled", NULL, dis, 0);
    // neither: reported as before
    quiet_engine_run("none", "job com.apple.other\n", "disabled services = {\n}\n", 1);
    free(dis);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: test_watchdog <fixtures> <tmp>\n"); return 2; }
    g_fix = argv[1];
    g_tmp = argv[2];
    test_reports();
    test_hints();
    test_config();
    test_launchd();
    test_procs();
    test_rate_seen();
    test_events();
    test_engine();
    test_quiet();
    test_engine_quiet();
    return test_summary("test_watchdog");
}
