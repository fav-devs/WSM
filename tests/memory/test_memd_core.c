/* Tests for wsm-memd's loop (src/wsm-guest-agent/memory/wsm_memd_core.c) with a fake kext and a fake macOS. */
#include "../guest/wsm_test.h"
#include "wsm_memd_core.h"

static void unused_helpers(void) { (void)read_file; }

#define MIB WSM_MEM_MIB
#define GIB (1024 * MIB)
#define CHUNK (2 * MIB)

struct fake {
    /* macOS */
    uint64_t total, kernel_wired, app, t_ms, compressed_total;
    int pressure;
    /* kext */
    int balloon_rc;               /* forced result of the balloon call */
    uint64_t bytes, max, caps;
    uint64_t inflate_limit;       /* the kext can only take this much in total (macOS had nothing more to give) */
    int balloon_calls, moving_calls;
    /* report */
    struct wsmbus_mem_guest last_g;
    struct wsmbus_mem_host host;
    int reports;
    /* free-page hints */
    int hint_rc, hint_calls;
    uint64_t hint_max_seen, hinted, free_extra;   /* free_extra: free memory macOS has on top of the model's */
    char log[256][240];
    int nlog;
};

static int f_sample(void *ctx, struct wsm_mem_sample *s)
{
    struct fake *f = ctx;
    uint64_t avail = f->total - f->bytes - f->kernel_wired;
    s->t_ms = f->t_ms;
    s->total = f->total;
    s->internal = f->app < avail ? f->app : avail;
    s->compressor = f->app - s->internal;               /* what does not fit is compressed (1:1 here, for simple numbers) */
    f->compressed_total += s->compressor / 4096;
    s->compressions = f->compressed_total;
    s->wired = f->kernel_wired + f->bytes;
    s->external = avail > s->internal ? (avail - s->internal) / 2 : 0;
    s->free_b = avail - s->internal - s->external;
    if (f->free_extra) {                                /* an app quit: its memory is free, not cache */
        s->free_b += f->free_extra;
        s->external = s->external > f->free_extra ? s->external - f->free_extra : 0;
    }
    s->pressure = f->pressure;
    return 0;
}

static int f_balloon(void *ctx, uint64_t target, uint64_t step, struct wsm_memd_balloon *out)
{
    struct fake *f = ctx;
    f->balloon_calls++;
    if (f->balloon_rc) return f->balloon_rc;
    uint32_t err = 0;
    uint64_t want = target / CHUNK * CHUNK;
    if (want > f->max) want = f->max;
    if (step) {
        f->moving_calls++;
        uint64_t s = step / CHUNK * CHUNK;
        if (!s) s = CHUNK;
        if (want > f->bytes) {
            uint64_t n = want - f->bytes < s ? want - f->bytes : s;
            if (f->inflate_limit && f->bytes + n > f->inflate_limit) {
                n = f->inflate_limit - f->bytes;
                err = 0x100;
            }
            f->bytes += n;
        } else {
            f->bytes -= f->bytes - want < s ? f->bytes - want : s;
        }
    }
    out->bytes = f->bytes;
    out->released = f->bytes;
    out->caps = f->caps;
    out->max = f->max;
    out->last_error = err;
    return 0;
}

static int f_report(void *ctx, const struct wsmbus_mem_guest *g, struct wsmbus_mem_host *h)
{
    struct fake *f = ctx;
    f->last_g = *g;
    f->reports++;
    *h = f->host;
    return 0;
}

static int f_hint(void *ctx, uint64_t max_bytes, uint64_t *done)
{
    struct fake *f = ctx;
    f->hint_calls++;
    if (f->hint_rc) return f->hint_rc;
    if (max_bytes > f->hint_max_seen) f->hint_max_seen = max_bytes;
    f->hinted += max_bytes;
    *done = max_bytes;
    return 0;
}

static void f_log(void *ctx, const char *line)
{
    struct fake *f = ctx;
    if (f->nlog < 256) snprintf(f->log[f->nlog++], sizeof(f->log[0]), "%s", line);
}

static void fake_init(struct fake *f, struct wsm_memd *d, const struct wsm_mem_config *cfg)
{
    memset(f, 0, sizeof(*f));
    f->total = 8 * GIB;
    f->kernel_wired = GIB;
    f->app = GIB;
    f->max = 7 * GIB;
    f->caps = WSMBUS_BAL_CAP_RELEASE | ((uint64_t)WSMBUS_BAL_MODE_DISCARD << 32);
    struct wsm_memd_ops ops = { f, f_sample, f_balloon, f_report, f_log, f_hint };
    wsm_memd_init(d, &ops, cfg);
}

static void run(struct fake *f, struct wsm_memd *d, int n)
{
    for (int i = 0; i < n; i++) {
        wsm_memd_tick(d);
        f->t_ms += 1000;
    }
}

static uint64_t p_hint_max(const struct wsm_memd *d) { return d->policy.cfg.hint_max; }

static int log_has(const struct fake *f, const char *needle)
{
    for (int i = 0; i < f->nlog; i++)
        if (strstr(f->log[i], needle)) return 1;
    return 0;
}

static void test_converges_and_reports(void)
{
    struct fake f;
    struct wsm_memd d;
    char js[2048];
    fake_init(&f, &d, NULL);
    run(&f, &d, 200);                                   /* 2 GB used -> 3 GB allowed */
    CHECK_INT(f.total - f.bytes, 3 * GIB);
    CHECK_INT(f.last_g.allowance_mib, 3072);
    CHECK_INT(f.last_g.used_mib, 2048);
    CHECK_INT(f.last_g.balloon_mib, 5120);
    CHECK(f.last_g.flags & WSMBUS_MEMF_ACTIVE);
    CHECK_STR(f.last_g.reason, "steady");
    CHECK(f.reports == 200);
    CHECK(log_has(&f, "shrink: macOS 8192 -> 7168 MiB"));   /* in proportion: half of 5 GB, at most 1 GB */
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"active\":true") != NULL);
    CHECK(strstr(js, "\"allowance_mib\":3072") != NULL);
    CHECK(strstr(js, "\"balloon_mode\":\"discard\"") != NULL);
    CHECK_INT(wsm_memd_status_json(&d, js, 16), -1);

    f.app += 1536 * MIB;                                /* a build: grows in one go, not in shrink-sized steps */
    run(&f, &d, 1);
    CHECK_INT(f.total - f.bytes, 4608 * MIB);
    CHECK(log_has(&f, "grow: macOS 3072 -> 4608 MiB"));

    /* the trim modes (section-backed RAM) are named as such */
    f.caps = WSMBUS_BAL_CAP_RELEASE | WSMBUS_BAL_CAP_ZERO | WSMBUS_BAL_CAP_SHARED_RAM | ((uint64_t)WSMBUS_BAL_MODE_TRIM << 32);
    run(&f, &d, 1);
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"balloon_mode\":\"trim\"") != NULL);
    f.caps = WSMBUS_BAL_CAP_RELEASE | ((uint64_t)WSMBUS_BAL_MODE_TRIM_RESET << 32);
    run(&f, &d, 1);
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"balloon_mode\":\"trim-reset\"") != NULL);
}

/* `wsmg memory status` showed "balloon: off" in trim-reset (a wsm-memd that did not know the mode): the mode now comes
   from the device, else from Windows, and is never shown as "off" when it is not. */
static void test_status_mode(void)
{
    struct fake f;
    struct wsm_memd d;
    char js[2048];
    fake_init(&f, &d, NULL);
    f.caps = WSMBUS_BAL_CAP_RELEASE | WSMBUS_BAL_CAP_ZERO | ((uint64_t)WSMBUS_BAL_MODE_TRIM_RESET << 32);
    f.host.magic = WSMBUS_MEM_HOST_MAGIC;
    f.host.bal_mode = WSMBUS_BAL_MODE_TRIM_RESET + 1;
    f.host.qemu_ws_mib = 3072;
    run(&f, &d, 200);
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"balloon_mode\":\"trim-reset\",\"balloon_mode_from\":\"device\"") != NULL);
    CHECK(strstr(js, "\"windows_mode\":\"trim-reset\"") != NULL);
    CHECK(strstr(js, "\"released_mib\":5120") != NULL);
    CHECK(strstr(js, "\"qemu_ws_mib\":3072") != NULL);

    /* a mode this build does not know: by number */
    f.caps = WSMBUS_BAL_CAP_RELEASE | ((uint64_t)9 << 32);
    run(&f, &d, 1);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"balloon_mode\":\"mode-9\"") != NULL);

    /* the kext passes no caps (older kext): they stay what they were ... */
    f.caps = WSMBUS_BAL_CAP_RELEASE | ((uint64_t)WSMBUS_BAL_MODE_TRIM << 32);
    run(&f, &d, 1);
    f.caps = 0;
    run(&f, &d, 1);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"balloon_mode\":\"trim\",\"balloon_mode_from\":\"device\"") != NULL);
    /* ... and with none ever seen, Windows' word is used */
    fake_init(&f, &d, NULL);
    f.caps = 0;
    f.host.magic = WSMBUS_MEM_HOST_MAGIC;
    f.host.bal_mode = WSMBUS_BAL_MODE_TRIM_RESET + 1;
    run(&f, &d, 3);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"balloon_mode\":\"trim-reset\",\"balloon_mode_from\":\"windows\"") != NULL);
    /* nothing from either, but the kext says pages were freed: "releasing", not "off" */
    f.host.bal_mode = 0;
    f.bytes = 512 * MIB;
    run(&f, &d, 1);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"balloon_mode\":\"releasing\",\"balloon_mode_from\":\"none\"") != NULL);
    CHECK(strstr(js, "\"windows_mode\":\"\"") != NULL);
}

static void test_no_balloon_watches_only(void)
{
    struct fake f;
    struct wsm_memd d;
    char js[2048];
    fake_init(&f, &d, NULL);
    f.balloon_rc = WSMBUS_E_IO;
    run(&f, &d, 100);
    CHECK_INT(f.moving_calls, 0);
    CHECK(!(f.last_g.flags & WSMBUS_MEMF_ACTIVE));
    CHECK_STR(f.last_g.reason, "watching only (no balloon)");
    CHECK_INT(f.last_g.used_mib, 2048);                 /* the numbers still reach Windows */
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"active\":false") != NULL);
    CHECK(strstr(js, "this VM has no balloon") != NULL);
    int n = f.nlog;
    run(&f, &d, 10);
    CHECK_INT(f.nlog, n);                               /* the same problem is logged once */

    fake_init(&f, &d, NULL);
    f.balloon_rc = WSMBUS_E_BUSY;
    run(&f, &d, 3);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "another process owns the balloon") != NULL);
}

static void test_host_off_limit_low(void)
{
    struct fake f;
    struct wsm_memd d;
    fake_init(&f, &d, NULL);
    run(&f, &d, 200);
    CHECK_INT(f.total - f.bytes, 3 * GIB);

    f.host.magic = WSMBUS_MEM_HOST_MAGIC;
    f.host.flags = WSMBUS_MEMF_HOST_OFF;
    run(&f, &d, 2);                                     /* the host block is read after the first tick */
    CHECK_INT(f.bytes, 0);
    CHECK_STR(f.last_g.reason, "turned off on Windows");
    CHECK(!(f.last_g.flags & WSMBUS_MEMF_ACTIVE));
    CHECK(log_has(&f, "off: giving macOS its 5120 MiB back"));

    /* on again, with a 2.5 GB limit and "the PC is low": no minute of waiting */
    f.host.flags = WSMBUS_MEMF_HOST_LOW;
    f.host.limit_mib = 2560;
    run(&f, &d, 15);                                    /* 512 MiB a second */
    CHECK_INT(f.total - f.bytes, 2560 * MIB);
}

static void test_config_disabled_and_reload(void)
{
    struct fake f;
    struct wsm_memd d;
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    c.enabled = 0;
    fake_init(&f, &d, &c);
    run(&f, &d, 200);
    CHECK_INT(f.bytes, 0);
    CHECK_STR(f.last_g.reason, "turned off");
    c.enabled = 1;
    c.headroom = 2 * GIB;
    wsm_memd_reconfigure(&d, &c);
    run(&f, &d, 200);
    CHECK_INT(f.total - f.bytes, 4 * GIB);              /* 2 GB used + 2 GB headroom */
}

static void test_inflate_short(void)
{
    struct fake f;
    struct wsm_memd d;
    char js[2048];
    fake_init(&f, &d, NULL);
    f.inflate_limit = 3 * GIB;                          /* macOS gives at most 3 GB */
    run(&f, &d, 200);
    CHECK_INT(f.bytes, 3 * GIB);
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "macOS had no memory to give right now") != NULL);
    f.inflate_limit = 0;
    run(&f, &d, 60);
    CHECK_INT(f.total - f.bytes, 3 * GIB);              /* and carries on once it can */
    wsm_memd_status_json(&d, js, sizeof(js));
    CHECK(strstr(js, "\"error\":\"\"") != NULL);
}

static void test_release(void)
{
    struct fake f;
    struct wsm_memd d;
    fake_init(&f, &d, NULL);
    run(&f, &d, 200);
    CHECK(f.bytes > 0);
    wsm_memd_release(&d);
    CHECK_INT(f.bytes, 0);
}

/* Self-protection: critical pressure that the policy's own grow did not end, or a stalled macOS, while the balloon
   holds memory: everything goes back to macOS and steering stops for safe_retry_ms (the third time: until a restart or
   a reload). */
static void test_safety(void)
{
    struct fake f;
    struct wsm_memd d;
    struct wsm_mem_config c;
    char js[2048];
    wsm_mem_config_default(&c);
    c.ceiling = 3 * GIB;                                /* the policy cannot grow past it: only the safety net can */
    fake_init(&f, &d, &c);
    run(&f, &d, 200);
    CHECK_INT(f.total - f.bytes, 3 * GIB);
    f.pressure = WSM_MEM_PRESSURE_CRITICAL;              /* stays critical whatever the balloon does */
    run(&f, &d, 10);
    CHECK(f.bytes > 0);                                 /* 10 s: no trip yet */
    CHECK(!d.safe);
    run(&f, &d, 12);
    CHECK(d.safe);
    CHECK_INT(f.bytes, 0);
    CHECK(log_has(&f, "safety: memory pressure critical for 20 s while the balloon held"));
    CHECK(log_has(&f, "steering again in 30 min (trip 1)"));
    CHECK_STR(f.last_g.reason, "safety: pressure stayed critical");
    CHECK(!(f.last_g.flags & WSMBUS_MEMF_ACTIVE));      /* Windows sees it is not steering */
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"safe_mode\":true,\"safe_trips\":1") != NULL);
    CHECK(strstr(js, "\"safe_why\":\"memory pressure critical for 20 s\"") != NULL);
    CHECK(strstr(js, "\"error\":\"memory pressure critical for 20 s\"") != NULL);

    f.pressure = WSM_MEM_PRESSURE_NORMAL;
    run(&f, &d, 600);
    CHECK_INT(f.bytes, 0);                              /* not before the retry time */
    CHECK(d.safe);
    run(&f, &d, 1200 + 200);
    CHECK(!d.safe);
    CHECK(log_has(&f, "safety: steering again"));
    CHECK_INT(f.total - f.bytes, 3 * GIB);              /* back where it was */
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"safe_mode\":false") != NULL);
    CHECK(strstr(js, "\"error\":\"\"") != NULL);

    /* a stall with normal pressure after it: Windows was busy (the host's CPU stalled, the VM paused). Not the
       balloon's doing: no trip, steering goes on, the rates restart */
    f.t_ms += 40000;
    run(&f, &d, 1);
    CHECK(!d.safe);
    CHECK(f.bytes > 0);
    CHECK_INT(d.stalls, 1);
    CHECK(log_has(&f, "macOS was stalled for 41 s (pressure normal: Windows was busy); steering on"));
    CHECK(!d.policy.have_prev || d.policy.prev_t_ms == f.t_ms - 1000);   /* a fresh baseline */
    run(&f, &d, 10);
    CHECK_INT(f.total - f.bytes, 3 * GIB);

    /* a stall with macOS under pressure after it (the VM froze, maybe for want of memory): trip */
    f.t_ms += 40000;
    f.pressure = WSM_MEM_PRESSURE_WARN;
    run(&f, &d, 1);
    f.pressure = WSM_MEM_PRESSURE_NORMAL;
    CHECK(d.safe);
    CHECK_INT(f.bytes, 0);
    CHECK(log_has(&f, "safety: macOS stalled for 41 s"));
    CHECK_STR(f.last_g.reason, "safety: macOS stalled");
    run(&f, &d, 1800 + 200);
    CHECK(!d.safe);
    /* the third trip: off until a restart or a reload */
    f.t_ms += 60000;
    f.pressure = WSM_MEM_PRESSURE_CRITICAL;
    run(&f, &d, 1);
    f.pressure = WSM_MEM_PRESSURE_NORMAL;
    CHECK(d.safe);
    CHECK(log_has(&f, "off until wsm-memd restarts (trip 3"));
    run(&f, &d, 4000);
    CHECK(d.safe);
    CHECK_INT(f.bytes, 0);
    wsm_memd_reconfigure(&d, &c);                       /* wsmg memory set / setup: try again */
    CHECK(!d.safe);
    run(&f, &d, 200);
    CHECK_INT(f.total - f.bytes, 3 * GIB);

    /* no balloon held: critical pressure and stalls are macOS's own business */
    fake_init(&f, &d, NULL);
    f.pressure = WSM_MEM_PRESSURE_CRITICAL;
    f.app = 6 * GIB;                                    /* uses nearly everything: the balloon stays empty */
    run(&f, &d, 100);
    CHECK_INT(f.bytes, 0);
    CHECK(!d.safe);
    f.t_ms += 60000;
    run(&f, &d, 2);
    CHECK(!d.safe);

    /* 0 turns each off */
    wsm_mem_config_default(&c);
    c.safe_critical_ms = 0;
    c.safe_stall_ms = 0;
    fake_init(&f, &d, &c);
    run(&f, &d, 200);
    f.pressure = WSM_MEM_PRESSURE_CRITICAL;
    f.t_ms += 60000;
    run(&f, &d, 100);
    CHECK(!d.safe);
}

/* Free-page hints: on quiet ticks, macOS's free memory above a reserve is handed to Windows; again only when the free
   memory grew; never while the balloon moves or under pressure; off for good when the kext cannot. */
static void test_free_page_hints(void)
{
    struct fake f;
    struct wsm_memd d;
    char js[2048];
    fake_init(&f, &d, NULL);
    run(&f, &d, 200);                                   /* settled: 3 GB allowed, ~1 GB of it free + cache */
    int calls = f.hint_calls;
    CHECK(calls <= 1);                                  /* half of a 1 GB headroom is free here: at most one pass */
    f.free_extra = 1536 * MIB;                          /* an app quit: 1.5 GB more free (the model takes it from cache) */
    f.app -= 1536 * MIB;
    run(&f, &d, 1);
    /* the same tick shrinks (more surplus now), so no hint yet; once the balloon is quiet the free memory goes */
    run(&f, &d, 40);
    CHECK(f.hint_calls > calls);
    CHECK(f.hint_max_seen <= p_hint_max(&d));
    CHECK(f.hint_max_seen % CHUNK == 0);
    CHECK(d.hint_total == f.hinted);
    CHECK_INT(f.last_g.hinted_mib, (uint32_t)(f.hinted >> 20));
    CHECK(log_has(&f, "free-page hint:"));
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"hints\":true") != NULL);
    CHECK(strstr(js, "\"hint_passes\":") != NULL);

    /* steady: the free memory did not grow, so no pass after pass on the same pages */
    calls = f.hint_calls;
    run(&f, &d, 120);
    CHECK(f.hint_calls - calls <= 1);

    /* not under pressure */
    calls = f.hint_calls;
    f.pressure = WSM_MEM_PRESSURE_WARN;
    f.free_extra += 512 * MIB;
    run(&f, &d, 30);
    CHECK_INT(f.hint_calls, calls);
    f.pressure = WSM_MEM_PRESSURE_NORMAL;

    /* not in decommit mode */
    f.caps = WSMBUS_BAL_CAP_RELEASE | WSMBUS_BAL_CAP_UNCOMMIT | ((uint64_t)WSMBUS_BAL_MODE_DECOMMIT << 32);
    f.free_extra += 512 * MIB;
    run(&f, &d, 30);
    CHECK_INT(f.hint_calls, calls);

    /* an older kext: one try, then off */
    fake_init(&f, &d, NULL);
    f.hint_rc = WSMBUS_E_IO;
    run(&f, &d, 200);
    f.free_extra = 2 * GIB;
    run(&f, &d, 60);
    CHECK_INT(f.hint_calls, 1);
    CHECK(d.hint_off);
    CHECK(log_has(&f, "free-page hints: not available"));
    CHECK(wsm_memd_status_json(&d, js, sizeof(js)) > 0);
    CHECK(strstr(js, "\"hints\":false") != NULL);

    /* hint_s = 0: off */
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    c.hint_interval_ms = 0;
    fake_init(&f, &d, &c);
    f.free_extra = 2 * GIB;
    run(&f, &d, 200);
    CHECK_INT(f.hint_calls, 0);
}

int main(void)
{
    unused_helpers();
    test_converges_and_reports();
    test_status_mode();
    test_no_balloon_watches_only();
    test_host_off_limit_low();
    test_config_disabled_and_reload();
    test_inflate_short();
    test_release();
    test_safety();
    test_free_page_hints();
    return test_summary("test_memd_core");
}
