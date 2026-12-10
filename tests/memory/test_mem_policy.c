/* Tests for the adaptive-memory policy (src/wsm-guest-agent/memory/wsm_mem_policy.c, docs/adaptive-memory.md).
 * Unit checks plus scenarios run against a small model of macOS's memory manager:
 *   - apps want A bytes of anonymous memory; what does not fit is compressed (ratio 2.5) and counted as compressions;
 *   - the file cache takes whatever is free, up to the size of the files in use, and is dropped first;
 *   - wired = the kernel's own + the balloon;
 *   - optionally (squeeze_pct, the idle trace measured on a live guest): each balloon step makes macOS compress that
 *     share of it out of the apps' idle pages, even with file cache left, and a big step reads as warn pressure for a
 *     tick. Those pages stay compressed (idle) unless the apps touch them again (touch_pct per second: refaults).
 *   - memory the apps free comes out of the compressor first, without a decompression (macOS frees compressed pages). */
#include "../guest/wsm_test.h"
#include "wsm_mem_policy.h"

static void unused_helpers(void) { (void)read_file; }

#define MIB WSM_MEM_MIB
#define GIB (1024 * MIB)

/* ---- the model ---- */
struct mac {
    uint64_t total, kernel_wired, files, min_free;
    uint64_t want_app;          /* anonymous memory the apps want */
    uint64_t balloon;
    uint64_t compressed_orig;   /* original bytes living in the compressor */
    uint64_t compressions, swapouts, decompressions;
    uint64_t t_ms;
    /* the idle trace: compression caused by our own balloon steps */
    unsigned squeeze_pct, touch_pct;
    uint64_t squeezed;          /* original bytes macOS compressed because the balloon took pages */
    uint64_t last_balloon;      /* balloon at the previous sample */
    uint64_t prev_compressions, prev_t, last_want;
    /* what a run saw */
    uint64_t peak_compressed, starved_ticks, ticks, grows, shrinks, max_allowance, min_allowance;
    uint64_t self_ticks, max_compress_rate, warn_ticks;
};

static void mac_init(struct mac *m, uint64_t total, uint64_t app)
{
    memset(m, 0, sizeof(*m));
    m->total = total;
    m->kernel_wired = 1200 * MIB;
    m->files = 6 * GIB;
    m->min_free = 64 * MIB;
    m->want_app = app;
    m->min_allowance = UINT64_MAX;
    m->last_want = app;
}

static void mac_sample(struct mac *m, struct wsm_mem_sample *s)
{
    uint64_t cap = m->total - m->balloon - m->kernel_wired - m->min_free;  /* for app + compressor + cache */
    uint64_t resident, comp_phys, orig, need, cache, prev = m->compressed_orig, squeeze_now = 0;
    int big_squeeze = 0;

    if (m->squeeze_pct && m->balloon > m->last_balloon) {
        /* the balloon took pages: macOS compresses a share of them out of the apps' idle half */
        uint64_t idle = m->want_app / 2;
        squeeze_now = (m->balloon - m->last_balloon) * m->squeeze_pct / 100;
        if (m->squeezed + squeeze_now > idle) squeeze_now = idle > m->squeezed ? idle - m->squeezed : 0;
        m->squeezed += squeeze_now;
        big_squeeze = squeeze_now >= 64 * MIB;
    }
    if (m->squeezed > m->want_app / 2) m->squeezed = m->want_app / 2;   /* the apps shrank */
    if (m->touch_pct && m->squeezed) m->squeezed -= m->squeezed * m->touch_pct / 100;
    m->last_balloon = m->balloon;
    if (m->want_app < m->last_want) {   /* freed: compressed pages go first, and are not decompressed */
        uint64_t freed = m->last_want - m->want_app;
        prev = prev > freed ? prev - freed : 0;
    }
    m->last_want = m->want_app;

    if (m->want_app <= cap) {
        need = 0;
    } else {
        /* resident + orig = want; resident + orig / 2.5 = cap  =>  orig = (want - cap) / 0.6 */
        need = (m->want_app - cap) * 5 / 3;
        if (need > m->want_app) need = m->want_app;   /* cannot compress more than there is: the rest would swap */
    }
    orig = need > m->squeezed ? need : m->squeezed;
    comp_phys = orig * 2 / 5;
    resident = m->want_app - orig;
    if (resident + comp_phys > cap) {                  /* swap what still does not fit */
        uint64_t over = resident + comp_phys - cap;
        m->swapouts += over / 4096;
        resident -= over < resident ? over : resident;
    }
    if (orig > prev) m->compressions += (orig - prev) / 4096;
    if (orig < prev) m->decompressions += (prev - orig) / 4096;
    m->compressed_orig = orig;
    cache = cap > resident + comp_phys ? cap - resident - comp_phys : 0;
    if (cache > m->files) cache = m->files;

    memset(s, 0, sizeof(*s));
    s->t_ms = m->t_ms;
    s->total = m->total;
    s->balloon = m->balloon;
    s->internal = resident;
    s->purgeable = 0;
    s->external = cache;
    s->inactive = cache * 3 / 4;                       /* most of the file cache sits on the inactive queue */
    s->wired = m->kernel_wired + m->balloon;
    s->compressor = comp_phys;
    s->compressed_orig = orig;
    s->free_b = cap - resident - comp_phys - cache + m->min_free;
    s->compressions = m->compressions;
    s->swapouts = m->swapouts;
    s->decompressions = m->decompressions;
    s->pressure = need > GIB ? WSM_MEM_PRESSURE_CRITICAL : (need > 256 * MIB || big_squeeze) ? WSM_MEM_PRESSURE_WARN : 0;
    if (s->pressure) m->warn_ticks++;
    if (m->ticks && m->t_ms > m->prev_t) {
        uint64_t r = (m->compressions - m->prev_compressions) * 1000 / (m->t_ms - m->prev_t);
        if (r > m->max_compress_rate) m->max_compress_rate = r;
    }
    m->prev_compressions = m->compressions;
    m->prev_t = m->t_ms;
    if (orig > m->peak_compressed) m->peak_compressed = orig;
}

/* one tick: sample, decide, apply (the kext reaches the new balloon size before the next tick) */
static void mac_tick(struct mac *m, struct wsm_mem_policy *p, struct wsm_mem_decision *d)
{
    struct wsm_mem_sample s;
    struct wsm_mem_decision dd;
    if (!d) d = &dd;
    mac_sample(m, &s);
    wsm_mem_policy_step(p, &s, d);
    if (d->starved) m->starved_ticks++;
    if (d->self_induced) m->self_ticks++;
    if (d->action == WSM_MEM_GROW) m->grows++;
    if (d->action == WSM_MEM_SHRINK) m->shrinks++;
    m->balloon = d->new_balloon;
    if (m->total - m->balloon > m->max_allowance) m->max_allowance = m->total - m->balloon;
    if (m->total - m->balloon < m->min_allowance) m->min_allowance = m->total - m->balloon;
    m->ticks++;
    m->t_ms += 1000;
}

static void run_for(struct mac *m, struct wsm_mem_policy *p, int seconds)
{
    for (int i = 0; i < seconds; i++) mac_tick(m, p, NULL);
}

static uint64_t allowance(const struct mac *m) { return m->total - m->balloon; }

static void test_used(void)
{
    struct wsm_mem_sample s = {0};
    s.internal = 3 * GIB;
    s.purgeable = 512 * MIB;
    s.wired = 5 * GIB;
    s.balloon = 4 * GIB;
    s.compressor = 256 * MIB;
    s.external = 2 * GIB;   /* file cache: not counted */
    s.free_b = 300 * MIB;
    CHECK_INT(wsm_mem_used(&s), 2560 * MIB + GIB + 256 * MIB);
    CHECK_INT(wsm_mem_need(&s), wsm_mem_used(&s));            /* compressed size not known: as it is */
    s.compressed_orig = 640 * MIB;                            /* 640 MiB of pages in 256 MiB: counted in full */
    CHECK_INT(wsm_mem_need(&s), 2560 * MIB + GIB + 640 * MIB);
    CHECK_INT(wsm_mem_reclaimable(&s), 300 * MIB + 2 * GIB + 512 * MIB);   /* free + file cache + purgeable */
    s.purgeable = 4 * GIB;  /* nonsense input saturates instead of wrapping */
    s.balloon = 6 * GIB;
    CHECK_INT(wsm_mem_used(&s), 256 * MIB);
}

static void test_defaults_and_sanitize(void)
{
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    CHECK_INT(c.headroom, GIB);
    CHECK_INT(c.floor, 2 * GIB);
    CHECK_INT(c.shrink_step, 128 * MIB);
    CHECK_INT(c.shrink_interval_ms, 2000);
    CHECK_INT(c.shrink_step_max, GIB);
    CHECK_INT(c.shrink_pct, 50);
    CHECK_INT(c.shrink_fast_interval_ms, 1000);
    CHECK_INT(c.hold_ms, 10000);         /* the only wait, and short */
    CHECK_INT(c.backoff_ms, 5000);
    CHECK_INT(c.hint_interval_ms, 10000);
    CHECK_INT(c.hint_max, 2 * GIB);
    CHECK_INT(wsm_mem_config_sanitize(&c), 0);
    c.hint_interval_ms = 0;              /* 0 = no free-page hints: allowed */
    CHECK_INT(wsm_mem_config_sanitize(&c), 0);
    c.headroom = 1;
    c.floor = 0;
    c.hold_ms = 600000;                  /* a long hold is what this design removes: at most a minute */
    c.backoff_ms = 0;
    c.shrink_interval_ms = 0;
    c.refault_rate = 0;
    c.shrink_step_max = MIB;             /* below the smallest step */
    c.shrink_pct = 400;
    c.shrink_fast_interval_ms = 999999;  /* slower than the slow interval */
    c.hint_interval_ms = 500;
    c.hint_max = 0;
    c.ceiling = 512 * MIB;
    CHECK_INT(wsm_mem_config_sanitize(&c), 1);
    CHECK_INT(c.headroom, 256 * MIB);
    CHECK_INT(c.floor, GIB);
    CHECK_INT(c.hold_ms, 60000);
    CHECK_INT(c.backoff_ms, 1000);
    CHECK_INT(c.shrink_interval_ms, 1000);
    CHECK_INT(c.refault_rate, 64);
    CHECK_INT(c.shrink_step_max, c.shrink_step);
    CHECK_INT(c.shrink_pct, 100);
    CHECK_INT(c.shrink_fast_interval_ms, c.shrink_interval_ms);
    CHECK_INT(c.hint_interval_ms, 2000);
    CHECK_INT(c.hint_max, 2 * MIB);
    CHECK_INT(c.ceiling, GIB);
}

static void test_parse(void)
{
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    int bad = wsm_mem_config_parse(&c, "# adaptive memory\n headroom_mib = 1536\nfloor_mib=3072\r\n"
                                       "hold_s = 8\nstarve_rate=5000\nbogus = 1\nheadroom_mib = -1\nno equals\n"
                                       "ceiling_mib = 99999999999999\n\nshrink_interval_s = 10\nbackoff_s=3\n"
                                       "refault_rate = 4000\nshrink_step_max_mib = 512\nshrink_pct = 50\n"
                                       "shrink_fast_interval_s = 2\nhint_s = 20\nhint_max_mib = 1024\n"
                                       "safe_critical_s = 40\nsafe_stall_s = 0\nsafe_retry_s = 600\n"
                                       /* an older install's memory.conf: the long waits are accepted and ignored */
                                       "shrink_after_s = 60\nclean_wait_s = 15\ncooldown_s = 90\nwarn_pause_s = 30\n");
    CHECK_INT(bad, 4);
    CHECK_INT(c.safe_critical_ms, 40000);
    CHECK_INT(c.safe_stall_ms, 0);
    CHECK_INT(c.safe_retry_ms, 600000);
    c.safe_critical_ms = 1000;                          /* too short to tell a spike from a hang */
    CHECK(wsm_mem_config_sanitize(&c));
    CHECK_INT(c.safe_critical_ms, 5000);
    CHECK_INT(c.safe_stall_ms, 0);                      /* 0 stays off */
    CHECK_INT(c.shrink_interval_ms, 10000);
    CHECK_INT(c.hold_ms, 8000);
    CHECK_INT(c.backoff_ms, 3000);
    CHECK_INT(c.refault_rate, 4000);
    CHECK_INT(c.shrink_step_max, 512 * MIB);
    CHECK_INT(c.shrink_pct, 50);
    CHECK_INT(c.shrink_fast_interval_ms, 2000);
    CHECK_INT(c.hint_interval_ms, 20000);
    CHECK_INT(c.hint_max, GIB);
    CHECK_INT(c.headroom, 1536 * MIB);
    CHECK_INT(c.floor, 3072 * MIB);
    CHECK_INT(c.starve_rate, 5000);
    CHECK_INT(c.ceiling, 0);
}

/* ---- scenarios ---- */

/* The owner's example: macOS uses ~2 GB -> it gets ~3 GB; it grows to ~3 GB -> it gets ~4 GB. */
static void test_idle_settles_at_use_plus_headroom(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    c.floor = GIB;
    wsm_mem_policy_init(&p, &c);
    mac_init(&m, 10 * GIB, 800 * MIB);   /* 0.8 GB of apps + 1.2 GB kernel = 2 GB used */

    run_for(&m, &p, 10);
    CHECK_INT(allowance(&m), 10 * GIB);  /* a surplus must last (15 s when clean, as here) */
    run_for(&m, &p, 260);                /* then in proportion: 1 GB steps a second, 128 MiB every 3 s near the end */
    CHECK_INT(allowance(&m), 3 * GIB);   /* 2 GB used + 1 GB headroom */
    CHECK_INT(m.peak_compressed, 0);     /* the shrink only pushed out file cache */
    CHECK_INT(m.grows, 0);

    for (int i = 0; i < 4; i++) {        /* now 3 GB used (over 4 s; a whole headroom in one second is the next test) */
        m.want_app += 256 * MIB;
        mac_tick(&m, &p, NULL);
    }
    run_for(&m, &p, 2);
    CHECK_INT(allowance(&m), 4 * GIB);
    CHECK_INT(m.peak_compressed, 0);
}

/* The floor holds even when macOS uses almost nothing. */
static void test_floor(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);       /* floor 2 GB */
    mac_init(&m, 8 * GIB, 0);
    m.kernel_wired = 600 * MIB;
    run_for(&m, &p, 300);
    CHECK_INT(allowance(&m), 2 * GIB);
}

/* A build that ramps up: the allowance follows it step by step, never jumps to the maximum, and macOS does not
   run out on the way. */
static void test_build_ramp(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 12 * GIB, 1 * GIB);
    run_for(&m, &p, 400);                /* settle: 2.2 GB used -> 3.25 GB (rounded to 64 MiB) */
    CHECK(allowance(&m) <= 3300 * MIB);
    uint64_t start = allowance(&m);

    for (int i = 0; i < 25; i++) {       /* +200 MiB per second for 25 s: 1 GB -> 6 GB of apps */
        m.want_app += 200 * MIB;
        mac_tick(&m, &p, NULL);
        CHECK(allowance(&m) < m.total);  /* stays well below the maximum on the way */
    }
    run_for(&m, &p, 2);
    CHECK_INT(m.peak_compressed, 0);     /* grew ahead of the build: nothing was compressed */
    CHECK_INT(m.starved_ticks, 0);
    CHECK(m.grows >= 5);                 /* in steps */
    CHECK(allowance(&m) > start);
    CHECK(allowance(&m) >= 7200 * MIB && allowance(&m) <= 8300 * MIB);  /* 7.2 GB used + ~1 GB */
}

/* A burst too fast to stay ahead of (1.5 GB in one second): macOS compresses briefly, the policy sees the shortage
   and gives an extra headroom at once. */
static void test_fast_burst(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 12 * GIB, 1 * GIB);
    run_for(&m, &p, 400);
    m.want_app += 1536 * MIB;
    mac_tick(&m, &p, &d);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK(d.starved);
    CHECK(m.peak_compressed > 0);
    mac_tick(&m, &p, &d);                /* after the grow the compressor empties out (in the model, at once) */
    run_for(&m, &p, 5);
    struct wsm_mem_sample s;
    mac_sample(&m, &s);
    CHECK_INT(s.compressor, 0);
    CHECK(allowance(&m) >= wsm_mem_used(&s) + GIB / 2);
    CHECK(allowance(&m) < m.total);
}

/* The release, timed: 8 GB at boot with ~2 GB used comes down to ~3 GB well inside 90 s (15 s clean wait, then steps
   of a quarter of the slack, at most 1 GB a second, 128 MiB every 3 s near the target). */
static void test_release_is_fast(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 8 * GIB, 800 * MIB);    /* 2 GB used */
    uint64_t prev = allowance(&m), biggest = 0, seconds = 0;
    while (allowance(&m) > 3200 * MIB && seconds < 300) {
        mac_tick(&m, &p, NULL);
        seconds++;
        if (prev - allowance(&m) > biggest) biggest = prev - allowance(&m);
        prev = allowance(&m);
    }
    CHECK(seconds < 60);
    CHECK(biggest <= GIB);               /* never more than shrink_step_max at once */
    CHECK(biggest > 512 * MIB);          /* but big steps while far away */
    run_for(&m, &p, 60);
    CHECK_INT(allowance(&m), 3 * GIB);
    CHECK_INT(m.grows, 0);
    CHECK_INT(m.peak_compressed, 0);
}

/* A build that grew the allowance by use alone and ended (a clean signal): the memory goes back after the short wait,
   big steps first and small ones near the target. */
static void test_release_after_clean_build(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 12 * GIB, GIB);
    run_for(&m, &p, 300);
    for (int i = 0; i < 25; i++) {       /* +200 MiB a second: followed by use, nothing compressed */
        m.want_app += 200 * MIB;
        mac_tick(&m, &p, NULL);
    }
    run_for(&m, &p, 5);
    uint64_t high = allowance(&m);
    CHECK(high >= 7 * GIB);
    CHECK_INT(m.starved_ticks, 0);
    m.want_app = GIB;                    /* the build ends */
    run_for(&m, &p, 10);
    CHECK_INT(allowance(&m), high);      /* a short hold */
    uint64_t prev = allowance(&m), first = 0, last = 0;
    int t = 0;
    for (; t < 120 && allowance(&m) > 3300 * MIB; t++) {
        mac_tick(&m, &p, NULL);
        uint64_t stepped = prev - allowance(&m);
        if (stepped && !first) first = stepped;
        if (stepped) last = stepped;
        prev = allowance(&m);
    }
    CHECK(t < 50);                       /* ~8 GB -> ~3.25 GB in well under a minute after the hold */
    CHECK(first >= 512 * MIB);
    CHECK(last <= 256 * MIB);
    CHECK_INT(m.peak_compressed, 0);
}

/* A build that ran out (compressing, pressure): earlier pressure does not keep the allowance up. Once the build ends the
   allowance is within use + 1.5 GB in 30 s. */
static void test_no_hold_after_pressure(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_sample s;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 12 * GIB, GIB);
    run_for(&m, &p, 300);
    m.want_app += 4 * GIB;               /* all at once: macOS compresses, pressure, a shortage */
    run_for(&m, &p, 10);
    CHECK(m.starved_ticks > 0);
    CHECK(allowance(&m) >= 7 * GIB);
    m.want_app = GIB;
    run_for(&m, &p, 30);
    mac_sample(&m, &s);
    CHECK(allowance(&m) <= wsm_mem_used(&s) + GIB + GIB / 2);
    run_for(&m, &p, 60);
    CHECK(allowance(&m) <= 3300 * MIB);  /* and all the way to use + headroom */
}

/* A big app opened by mistake: the allowance rises by what it really uses (here 700 MB), not to the maximum,
   and goes back down within seconds of closing it. */
static void test_app_opened_by_mistake(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 16 * GIB, 1 * GIB);
    run_for(&m, &p, 600);
    uint64_t base = allowance(&m);
    m.want_app += 700 * MIB;
    run_for(&m, &p, 5);
    CHECK(allowance(&m) <= base + 768 * MIB);
    CHECK(allowance(&m) < 5 * GIB);
    m.want_app -= 700 * MIB;
    run_for(&m, &p, 8);
    CHECK(allowance(&m) > base);         /* a short hold (10 s) ... */
    run_for(&m, &p, 22);
    CHECK_INT(allowance(&m), base);      /* ... and it is back within 30 s */
}

/* Jitter around a steady load (+-200 MiB every second) does not make the balloon swing. */
static void test_no_oscillation(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 10 * GIB, 2 * GIB);
    run_for(&m, &p, 400);
    uint64_t g0 = m.grows, s0 = m.shrinks, lo = UINT64_MAX, hi = 0;
    unsigned seed = 1;
    for (int i = 0; i < 1800; i++) {     /* 30 minutes of +-200 MiB noise */
        seed = seed * 1103515245u + 12345u;
        m.want_app = 2 * GIB - 200 * MIB + (uint64_t)((seed >> 8) % 400) * MIB;
        mac_tick(&m, &p, NULL);
        if (i < 60) continue;            /* the first minute finds the top of the noise */
        if (allowance(&m) < lo) lo = allowance(&m);
        if (allowance(&m) > hi) hi = allowance(&m);
    }
    /* the hold is short (10 s), so a dip that lasts it gives back one small step, and the next peak takes it again:
       a step or two of 64-128 MiB, about once every two minutes. Never a big swing. */
    CHECK(m.grows - g0 <= 24);
    CHECK(m.shrinks - s0 <= 14);
    CHECK(hi - lo <= 192 * MIB);
    CHECK_INT(m.peak_compressed, 0);
}

/* The memory-pressure level alone (with room on paper) also counts as a shortage. */
static void test_pressure_grows(void)
{
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    struct wsm_mem_sample s = {0};
    wsm_mem_policy_init(&p, NULL);
    s.total = 8 * GIB;
    s.balloon = 4 * GIB;                 /* allowance 4 GB */
    s.wired = 5 * GIB;
    s.internal = GIB;                    /* used 2 GB, slack 2 GB: no reason to grow ... */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    s.t_ms = 1000;
    s.pressure = WSM_MEM_PRESSURE_WARN;  /* ... unless macOS says it is short */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK_INT(d.new_allowance, 5 * GIB);
    CHECK_STR(d.reason, "memory pressure");
    s.t_ms = 2000;                       /* and it keeps growing by a headroom per tick while the pressure lasts */
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.new_allowance, 6 * GIB);
}

/* Compressing fast (without a pressure level) counts too; a counter that goes backwards (wsm-memd restarted, a new
   boot) is ignored. */
static void test_compression_rate(void)
{
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    struct wsm_mem_sample s = {0};
    wsm_mem_policy_init(&p, NULL);
    s.total = 8 * GIB;
    s.balloon = 4 * GIB;
    s.wired = 5 * GIB;
    s.internal = GIB;
    s.compressions = 1000000;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    s.t_ms = 1000;
    s.compressions += 1000;              /* 4 MB/s: background noise */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    s.t_ms = 2000;
    s.compressions += 50000;             /* 200 MB/s */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(d.starved);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK_STR(d.reason, "compressing/swapping");
    s.t_ms = 3000;
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;
    s.compressions = 10;                 /* went backwards */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
}

/* ---- the idle trace (measured live, trim-reset on a clone) ----
   Idle, macOS ~2 GB used in 8 GB. Each balloon step made macOS compress part of it out of idle app pages although file
   cache was left, at far more than starve_rate; the old policy read that as a shortage and grew by a whole headroom
   (~34 grows against 61 shrinks in the first minutes). */
static void idle_trace_init(struct mac *m, struct wsm_mem_policy *p, const struct wsm_mem_config *c)
{
    wsm_mem_policy_init(p, c);
    mac_init(m, 8 * GIB, 800 * MIB);     /* 0.8 GB apps + 1.2 GB kernel */
    m->squeeze_pct = 30;                 /* macOS compresses 30% of each balloon step out of idle app pages */
}

static void test_idle_trace_no_flapping(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    idle_trace_init(&m, &p, NULL);
    run_for(&m, &p, 600);
    CHECK(m.max_compress_rate > p.cfg.starve_rate);   /* the trace has the compression that set the old policy off */
    CHECK_INT(m.grows, 0);
    CHECK_INT(m.starved_ticks, 0);
    CHECK(m.self_ticks > 0);                          /* seen, and put down to our own shrinks */
    CHECK(m.shrinks <= 48);                           /* 8 GB -> ~3 GB in 128 MiB steps, no pumping */
    CHECK(allowance(&m) >= 2560 * MIB && allowance(&m) <= 3 * GIB);
    struct wsm_mem_sample s;
    mac_sample(&m, &s);
    CHECK(allowance(&m) >= wsm_mem_used(&s) + p.cfg.headroom);   /* the headroom is still there */

    /* then half an hour of idle: nothing moves */
    uint64_t g0 = m.grows, s0 = m.shrinks, a0 = allowance(&m);
    run_for(&m, &p, 1800);
    CHECK_INT(m.grows - g0, 0);
    CHECK(m.shrinks - s0 <= 2);
    CHECK(a0 - allowance(&m) <= 256 * MIB);

    /* the live check: a 4200 MB hog in the guest. The allowance follows within ~30 s (live: 3 -> 5 GB in ~30 s) */
    for (int i = 0; i < 6; i++) {
        m.want_app += 700 * MIB;
        mac_tick(&m, &p, NULL);
    }
    run_for(&m, &p, 24);
    mac_sample(&m, &s);
    CHECK(allowance(&m) >= 6 * GIB);
    CHECK(allowance(&m) >= wsm_mem_used(&s) + GIB / 2);
    CHECK(m.grows - g0 >= 1);
}


/* A hog that starts while the idle shrink is still going: the use grows past the shrink, so the pressure is real and
   is not put down to the shrink. */
static void test_hog_during_shrink(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    idle_trace_init(&m, &p, NULL);
    for (int i = 0; i < 120 && allowance(&m) > 6 * GIB; i++) mac_tick(&m, &p, NULL);   /* in the middle of shrinking */
    CHECK(allowance(&m) < 7 * GIB && allowance(&m) > 4 * GIB);
    CHECK(p.ever_shrank && m.t_ms - p.last_shrink_ms < p.cfg.hold_ms);
    uint64_t g0 = m.grows;
    for (int i = 0; i < 6; i++) {
        m.want_app += 700 * MIB;
        mac_tick(&m, &p, NULL);
    }
    run_for(&m, &p, 24);
    struct wsm_mem_sample s;
    mac_sample(&m, &s);
    CHECK(m.grows > g0);
    CHECK(allowance(&m) >= wsm_mem_used(&s) + GIB / 2);
}

/* A warn about one of our shrinks halves the step size for the rest of that release, after a short pause. */
static void test_warn_halves_the_step(void)
{
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    struct wsm_mem_sample s = {0};
    wsm_mem_policy_init(&p, NULL);
    s.total = 16 * GIB;
    s.wired = GIB;
    s.internal = GIB;                    /* 2 GB used, 16 GB allowed */
    s.free_b = 8 * GIB;
    s.inactive = 4 * GIB;
    s.external = 5 * GIB;
    uint64_t t = 0;
    do {
        s.t_ms = t;
        wsm_mem_policy_step(&p, &s, &d);
        t += 1000;
    } while (d.action != WSM_MEM_SHRINK && t < 100000);
    CHECK_INT(t, 11000);                                 /* the surplus lasted the hold (10 s) */
    CHECK_INT(d.allowance - d.new_allowance, GIB);       /* far from the target: the biggest step */
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;
    s.free_b -= GIB;
    s.t_ms = t;
    s.pressure = WSM_MEM_PRESSURE_WARN;                  /* macOS felt it */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    s.pressure = 0;
    uint64_t warned = t;
    for (t += 1000; d.action != WSM_MEM_SHRINK && t < 200000; t += 1000) {
        s.t_ms = t;
        wsm_mem_policy_step(&p, &s, &d);
    }
    CHECK(t - 1000 - warned >= 5000);                    /* the pause: 5 s, not half a minute */
    CHECK(t - 1000 - warned <= 6000);
    CHECK_INT(d.allowance - d.new_allowance, GIB / 2);   /* and half the step */
}

/* The rules one by one, on hand-made samples. */
static void test_hold_rules(void)
{
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    struct wsm_mem_sample s = {0};
    struct wsm_mem_config c;
    wsm_mem_config_default(&c);
    c.hold_ms = 5000;
    c.shrink_step_max = c.shrink_step;   /* fixed steps: the rules, not the pace */
    wsm_mem_policy_init(&p, &c);
    s.total = 8 * GIB;
    s.wired = GIB;
    s.internal = GIB;                    /* 2 GB used, 8 GB allowed: a surplus */
    s.free_b = 3 * GIB;
    s.inactive = 2 * GIB;
    s.external = 2 * GIB;
    for (int i = 0; i <= 5; i++) {
        s.t_ms = (uint64_t)i * 1000;
        wsm_mem_policy_step(&p, &s, &d);
    }
    CHECK_INT(d.action, WSM_MEM_SHRINK);
    CHECK_INT(d.allowance - d.new_allowance, 128 * MIB);
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;

    /* 1 s later: macOS compresses 40 MB/s because of it. Not a shortage, no grow; too soon for the next step anyway */
    s.t_ms = 6000;
    s.compressions += 10000;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    CHECK_STR(d.reason, "macOS adjusting to our shrink");

    /* warn right after the shrink: no grow, and the next shrink waits backoff (5 s) */
    s.t_ms = 7000;
    s.pressure = WSM_MEM_PRESSURE_WARN;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    s.pressure = 0;
    for (uint64_t t = 8000; t < 7000 + c.backoff_ms; t += 1000) {
        s.t_ms = t;
        wsm_mem_policy_step(&p, &s, &d);
        CHECK_INT(d.action, WSM_MEM_HOLD);
        if (d.action != WSM_MEM_HOLD) return;
    }
    CHECK_STR(d.reason, "macOS adjusting to our shrink, waiting");
    s.t_ms = 7000 + c.backoff_ms;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_SHRINK);  /* and then carries on */
    uint64_t before = d.allowance;
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;

    /* pages coming back right after our shrink with cache to spare: churn, no grow */
    s.t_ms += 1000;
    s.decompressions += 2 * c.refault_rate * 2;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    CHECK_INT(p.backoffs, 0);

    /* ... near the bottom (less than two headrooms macOS could drop): that step went too far. It is given back at once
       (no shortage, no extra headroom), once */
    s.free_b = GIB;
    s.external = 512 * MIB;
    s.inactive = GIB;
    s.t_ms += 1000;
    s.decompressions += 2 * c.refault_rate * 2;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK_STR(d.reason, "macOS needed that back");
    CHECK_INT(d.new_allowance, before);
    CHECK_INT(p.backoffs, 1);
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;
    /* still coming back after the back-off, with plenty left: macOS filling the room it got back, no grow */
    s.t_ms += 1000;
    s.decompressions += 2 * c.refault_rate * 2;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(d.self_induced);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    /* ... with little left: a real shortage */
    s.t_ms += 1000;
    s.decompressions += 2 * c.refault_rate * 2;
    s.free_b = 100 * MIB;
    s.inactive = 100 * MIB;
    wsm_mem_policy_step(&p, &s, &d);
    s.free_b = 3 * GIB;
    s.inactive = 2 * GIB;
    s.external = 2 * GIB;
    CHECK(d.starved);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK_STR(d.reason, "paging back in");
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;

    /* outside the hold: compressing with plenty of free + inactive is not a shortage, with little it is */
    wsm_mem_policy_init(&p, &c);
    s.balloon = 4 * GIB;
    s.wired = GIB + s.balloon;
    s.t_ms = 0;
    s.compressions = 0;
    s.decompressions = 0;
    wsm_mem_policy_step(&p, &s, &d);
    s.t_ms = 1000;
    s.compressions += 50000;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    CHECK(!d.self_induced);
    s.t_ms = 2000;
    s.compressions += 50000;
    s.free_b = 100 * MIB;
    s.inactive = 200 * MIB;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(d.starved);
    CHECK_STR(d.reason, "compressing/swapping");

    /* file page-ins count only when little is left */
    wsm_mem_policy_init(&p, &c);
    s.t_ms = 0;
    s.free_b = 3 * GIB;
    s.inactive = 2 * GIB;
    s.pageins = 0;
    wsm_mem_policy_step(&p, &s, &d);
    s.t_ms = 1000;
    s.pageins += 20000;                  /* an app launch reading its files */
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(!d.starved);
    s.t_ms = 2000;
    s.pageins += 20000;
    s.free_b = 100 * MIB;
    s.inactive = 100 * MIB;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(d.starved);
    CHECK_STR(d.reason, "paging back in");

    /* a shrink only goes into what macOS can drop: free + file cache + purgeable, less half a headroom */
    wsm_mem_policy_init(&p, NULL);
    memset(&s, 0, sizeof(s));
    s.total = 8 * GIB;
    s.wired = GIB;
    s.internal = GIB;                    /* 2 GB used, 8 GB allowed: 5 GB of slack on paper ... */
    s.free_b = 512 * MIB + 200 * MIB;    /* ... but macOS reports only 712 MB it could drop */
    for (int i = 0; i <= 11; i++) {
        s.t_ms = (uint64_t)i * 1000;
        wsm_mem_policy_step(&p, &s, &d);
    }
    CHECK_INT(d.action, WSM_MEM_SHRINK);
    CHECK_INT(d.allowance - d.new_allowance, 200 * MIB);
    s.balloon = d.new_balloon;
    s.wired = GIB + s.balloon;
    s.free_b = 512 * MIB;
    s.t_ms += 3000;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_HOLD);
    CHECK_STR(d.reason, "nothing macOS can drop");
}

/* ---- the Xcode spike (seen on the real Mac): 10 GB macOS, ~4 GB used; Xcode opens and pushes it to ~9 GB, then it
   drops back to ~4 GB. The old policy kept 9 GB for minutes (a 5 GB gap between what macOS used and what Windows gave
   it). Now: QEMU's working set (here: the allowance, every page of which macOS has touched, the file cache filling the
   rest) is within used + 1.5 GB 20 s after the spike ends and at used + headroom by 30 s, the release starts within
   the short hold, and a cache full of Xcode's files holds nothing. ---- */
static void xcode_init(struct mac *m, struct wsm_mem_policy *p)
{
    wsm_mem_policy_init(p, NULL);
    mac_init(m, 10 * GIB, 2800 * MIB);   /* 2.8 GB apps + 1.2 GB kernel = 4 GB used */
    m->files = 12 * GIB;                 /* Xcode's index, SDKs, DerivedData: more than fits; the cache takes it all */
    run_for(m, p, 120);                  /* settled at 4 GB + headroom */
}

/* 30 s after the spike ended: 1 if the allowance was within used + 1.5 GB by 20 s and at the target (used + headroom,
   rounded) by 30 s */
static int spike_end_check(struct mac *m, struct wsm_mem_policy *p, int *first_shrink_s)
{
    struct wsm_mem_sample s;
    uint64_t start = allowance(m);
    int ok = 1;
    *first_shrink_s = -1;
    for (int t = 1; t <= 30; t++) {
        mac_tick(m, p, NULL);
        if (*first_shrink_s < 0 && allowance(m) < start) *first_shrink_s = t;
        mac_sample(m, &s);
        if (t == 20 && allowance(m) > wsm_mem_used(&s) + GIB + GIB / 2) ok = 0;
    }
    if (allowance(m) > wsm_mem_used(&s) + GIB + 64 * MIB) ok = 0;
    return ok;
}

static void test_xcode_spike(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_sample s;
    int first;
    xcode_init(&m, &p);
    mac_sample(&m, &s);
    CHECK_INT(wsm_mem_used(&s), 4000 * MIB);
    CHECK(allowance(&m) <= 5 * GIB + 128 * MIB);
    CHECK(s.external > 0);               /* the cache fills what is left ... */
    CHECK(s.free_b < 256 * MIB);         /* ... and holds nothing: the target ignores it */

    for (int i = 0; i < 10; i++) {       /* Xcode opens: +500 MB a second, 4 -> 9 GB */
        m.want_app += 500 * MIB;
        mac_tick(&m, &p, NULL);
    }
    run_for(&m, &p, 60);                 /* a minute of indexing at 9 GB */
    mac_sample(&m, &s);
    CHECK(wsm_mem_used(&s) >= 8900 * MIB);
    CHECK(allowance(&m) >= wsm_mem_used(&s) + GIB / 2);   /* grew with it */
    CHECK_INT(m.starved_ticks, 0);

    m.want_app -= 2500 * MIB;            /* indexing done, windows closed: back to 4 GB in 2 s */
    mac_tick(&m, &p, NULL);
    m.want_app -= 2500 * MIB;
    CHECK(spike_end_check(&m, &p, &first));
    CHECK(first > 0 && first <= 12);     /* the release starts within the hold */
    run_for(&m, &p, 60);
    mac_sample(&m, &s);
    CHECK(allowance(&m) <= wsm_mem_used(&s) + GIB + 64 * MIB);   /* and ends at use + headroom */
    CHECK_INT(m.peak_compressed, 0);
}

/* The same spike too fast to stay ahead of (5 GB at once: compression, pressure, a shortage): the earlier pressure
   does not hold the allowance up either. */
static void test_xcode_spike_with_pressure(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_sample s;
    int first;
    xcode_init(&m, &p);
    m.want_app += 5 * GIB;
    run_for(&m, &p, 30);
    CHECK(m.starved_ticks > 0);
    CHECK(m.peak_compressed > 0);
    mac_sample(&m, &s);
    CHECK(allowance(&m) >= wsm_mem_used(&s));
    m.want_app -= 5 * GIB;
    CHECK(spike_end_check(&m, &p, &first));
    CHECK(first > 0 && first <= 12);
    run_for(&m, &p, 60);
    mac_sample(&m, &s);
    CHECK(allowance(&m) <= wsm_mem_used(&s) + GIB + 64 * MIB);
}

/* The idle trace where macOS touches some of the pages it compressed because of a shrink again (refaults): the policy
   gives a step back at most once per step and settles, no pumping, no shortage. */
static void test_idle_trace_refaults(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    idle_trace_init(&m, &p, NULL);
    m.touch_pct = 20;
    run_for(&m, &p, 600);
    CHECK_INT(m.starved_ticks, 0);
    CHECK(p.backoffs <= 8);
    CHECK(m.grows <= p.backoffs);        /* only back-offs, no shortage grows */
    struct wsm_mem_sample s;
    mac_sample(&m, &s);
    CHECK(allowance(&m) >= wsm_mem_need(&s) + p.cfg.headroom);
    /* within the hysteresis of the target (need + headroom, rounded up to 64 MiB) */
    CHECK(allowance(&m) <= wsm_mem_need(&s) + p.cfg.headroom + p.cfg.granule + p.cfg.hysteresis);
    uint64_t g0 = m.grows, s0 = m.shrinks;
    run_for(&m, &p, 1800);
    CHECK(m.grows - g0 <= 1);
    CHECK(m.shrinks - s0 <= 2);
}

/* Ceiling, host limit and "the PC needs memory". */
static void test_limits(void)
{
    struct mac m;
    struct wsm_mem_policy p;
    struct wsm_mem_config c;
    struct wsm_mem_sample s;
    struct wsm_mem_decision d;

    wsm_mem_config_default(&c);
    c.ceiling = 6 * GIB;
    wsm_mem_policy_init(&p, &c);
    mac_init(&m, 10 * GIB, 8 * GIB);     /* wants more than the ceiling */
    run_for(&m, &p, 10);
    CHECK(allowance(&m) <= 6 * GIB);     /* above the ceiling at start: comes down at once (no wait), in steps */
    run_for(&m, &p, 30);
    CHECK_INT(allowance(&m), 6 * GIB);   /* and never above it, even starved */

    /* host limit: honoured while macOS can live with it ... */
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 10 * GIB, GIB);
    run_for(&m, &p, 400);                /* 2.2 GB used -> 3.25 GB */
    mac_sample(&m, &s);
    s.host_limit = 3 * GIB;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK(d.target <= 3 * GIB);
    /* ... but not below what it uses + a quarter headroom */
    s.internal += 2 * GIB;
    s.t_ms += 1000;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_GROW);
    CHECK(d.new_allowance >= wsm_mem_used(&s) + GIB / 4);

    /* host_low: the surplus goes without waiting a minute, 4 steps a tick */
    wsm_mem_policy_init(&p, NULL);
    mac_init(&m, 10 * GIB, GIB);
    mac_sample(&m, &s);
    s.host_low = 1;
    wsm_mem_policy_step(&p, &s, &d);
    CHECK_INT(d.action, WSM_MEM_SHRINK);
    CHECK(d.allowance - d.new_allowance >= 4 * p.cfg.shrink_step);   /* in proportion, at least 4 small steps */
    CHECK(d.allowance - d.new_allowance <= p.cfg.shrink_step_max);
    CHECK_STR(d.reason, "the PC needs memory");
}

/* Invariants over random input: never above total - floor of balloon, never above the ceiling. */
static void test_random_invariants(void)
{
    struct wsm_mem_policy p;
    struct wsm_mem_decision d;
    struct wsm_mem_sample s;
    unsigned seed = 7;
    wsm_mem_policy_init(&p, NULL);
    for (int i = 0; i < 100000; i++) {
#define R(n) ((seed = seed * 1664525u + 1013904223u), (uint64_t)(seed >> 4) % (n))
        memset(&s, 0, sizeof(s));
        s.t_ms = (uint64_t)i * 1000;
        s.total = (1 + R(64)) * GIB;
        s.balloon = R(2) ? R(80) * GIB : 0;
        s.internal = R(80) * GIB;
        s.purgeable = R(10) * GIB;
        s.wired = R(80) * GIB;
        s.compressor = R(8) * GIB;
        s.compressions = R(1000000000);
        s.swapouts = R(1000);
        s.pressure = (int)R(3);
        s.host_limit = R(3) ? 0 : R(64) * GIB;
        s.host_low = (int)R(2);
        wsm_mem_policy_step(&p, &s, &d);
        uint64_t floor_ = s.total < 2 * GIB ? s.total : 2 * GIB;
        CHECK(d.new_allowance <= s.total);
        CHECK(d.new_allowance >= floor_);
        CHECK(d.new_balloon == s.total - d.new_allowance);
        CHECK(d.reason != NULL);
        if (g_failures) break;
#undef R
    }
}

int main(void)
{
    unused_helpers();
    test_used();
    test_defaults_and_sanitize();
    test_parse();
    test_idle_settles_at_use_plus_headroom();
    test_floor();
    test_build_ramp();
    test_fast_burst();
    test_release_is_fast();
    test_release_after_clean_build();
    test_no_hold_after_pressure();
    test_app_opened_by_mistake();
    test_no_oscillation();
    test_pressure_grows();
    test_compression_rate();
    test_idle_trace_no_flapping();
    test_hog_during_shrink();
    test_hold_rules();
    test_xcode_spike();
    test_xcode_spike_with_pressure();
    test_idle_trace_refaults();
    test_warn_halves_the_step();
    test_limits();
    test_random_invariants();
    return test_summary("test_mem_policy");
}
