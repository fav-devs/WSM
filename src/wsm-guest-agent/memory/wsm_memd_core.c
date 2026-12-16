/* wsm_memd_core.c - see wsm_memd_core.h and docs/adaptive-memory.md. */
#include "wsm_memd_core.h"
#include "wsm_bus_uc.h"   /* WSMBUS_BALLOON_CHUNK */

#include <stdio.h>
#include <string.h>

#define MIB WSM_MEM_MIB
#define GIB_ (1024 * MIB)

static uint32_t mib(uint64_t b) { return (uint32_t)(b / MIB > 0xFFFFFFFFu ? 0xFFFFFFFFu : b / MIB); }

static void logf_(struct wsm_memd *d, const char *line)
{
    if (d->ops.log) d->ops.log(d->ops.ctx, line);
}

static void set_error(struct wsm_memd *d, const char *msg)
{
    if (strcmp(d->error, msg) != 0) {
        snprintf(d->error, sizeof(d->error), "%s", msg);
        if (*msg) logf_(d, msg);
    }
}

static const char *balloon_error_text(int rc)
{
    switch (rc) {
    case WSMBUS_E_BUSY: return "another process owns the balloon";
    case WSMBUS_E_PERM: return "the balloon needs root";
    case WSMBUS_E_NOENT: return "no WsmBus.kext / wsm-bus-pci in this Mac";
    case WSMBUS_E_IO: return "this VM has no balloon (wsm-bus-pci too old, or the kext could not set it up)";
    default: return "the balloon call failed";
    }
}

void wsm_memd_init(struct wsm_memd *d, const struct wsm_memd_ops *ops, const struct wsm_mem_config *cfg)
{
    memset(d, 0, sizeof(*d));
    d->ops = *ops;
    wsm_mem_policy_init(&d->policy, cfg);
}

void wsm_memd_reconfigure(struct wsm_memd *d, const struct wsm_mem_config *cfg)
{
    d->policy.cfg = *cfg;
    wsm_mem_config_sanitize(&d->policy.cfg);
    if (d->safe) {
        d->safe = 0;
        d->safe_trips = 0;
        d->crit_since_ms = 0;
        logf_(d, "safety: settings reloaded, steering again");
    }
}

static int call_balloon(struct wsm_memd *d, uint64_t target, uint64_t step)
{
    struct wsm_memd_balloon b;
    int prev = d->balloon_err;
    int rc = d->ops.balloon(d->ops.ctx, target, step, &b);
    d->balloon_err = rc;
    if (rc != 0) {
        d->have_balloon = 0;
        set_error(d, balloon_error_text(rc));
        return rc;
    }
    d->have_balloon = 1;
    if (!b.caps && d->bal.caps) b.caps = d->bal.caps;   /* the caps do not change while the kext runs: keep them */
    d->bal = b;
    if (!step) {
        /* a report-only call: the kext's last_error is only about moves, so keep what the last move said; only a
           "cannot reach the balloon" from before is over now */
        if (prev && !strcmp(d->error, balloon_error_text(prev))) set_error(d, "");
        return 0;
    }
    if (b.last_error == 0x100) {
        set_error(d, "macOS had no memory to give right now");
    } else if (b.last_error) {
        set_error(d, "Windows refused a balloon request (see the QEMU log)");
    } else if (*d->error && !d->safe) {   /* a trip's reason stays until it is over */
        set_error(d, "");
    }
    return 0;
}

static void publish(struct wsm_memd *d)
{
    struct wsmbus_mem_guest g;
    const struct wsm_mem_sample *s = &d->last;
    memset(&g, 0, sizeof(g));
    g.flags = (d->have_balloon && !d->disabled && !d->safe) ? WSMBUS_MEMF_ACTIVE : 0;
    g.action = (uint32_t)d->dec.action;
    g.total_mib = mib(s->total);
    g.used_mib = mib(d->dec.used);
    g.allowance_mib = mib(s->total - (d->bal.bytes < s->total ? d->bal.bytes : s->total));
    g.target_mib = mib(d->dec.target);
    g.balloon_mib = mib(d->bal.bytes);        /* the kext overwrites these two with its own count */
    g.released_mib = mib(d->bal.released);
    g.cache_mib = mib(s->external);
    g.compressed_mib = mib(s->compressor);
    g.free_mib = mib(s->free_b);
    g.headroom_mib = mib(d->policy.cfg.headroom);
    g.hinted_mib = mib(d->hint_total);
    g.pressure = (uint32_t)s->pressure;
    g.grows = d->policy.grows;
    g.shrinks = d->policy.shrinks;
    snprintf(g.reason, sizeof(g.reason), "%s", d->dec.reason ? d->dec.reason : "");
    if (d->ops.report(d->ops.ctx, &g, &d->host) != 0 || d->host.magic != WSMBUS_MEM_HOST_MAGIC)
        memset(&d->host, 0, sizeof(d->host));
}

/* Self-protection. A balloon must never be the reason macOS hangs: when the pressure stays critical although the
   policy grew (it grows at once on critical), or macOS stalls (two ticks far apart: the VM froze, or wsm-memd got no
   CPU), give everything back and stop steering for safe_retry_ms; after the third trip until a restart or a reload. */
static void trip(struct wsm_memd *d, const struct wsm_mem_sample *s, const char *why, const char *reason)
{
    const struct wsm_mem_config *c = &d->policy.cfg;
    char line[240];
    d->safe = 1;
    d->safe_trips++;
    d->safe_until_ms = (c->safe_retry_ms && d->safe_trips < 3) ? s->t_ms + c->safe_retry_ms : 0;
    d->crit_since_ms = 0;
    d->safe_reason = reason;
    snprintf(d->safe_why, sizeof(d->safe_why), "%s", why);
    if (d->safe_until_ms)
        snprintf(line, sizeof(line), "safety: %s while the balloon held %u MiB: macOS gets everything back; steering again in %u min (trip %u)",
                 why, mib(d->bal.bytes), c->safe_retry_ms / 60000u, d->safe_trips);
    else
        snprintf(line, sizeof(line), "safety: %s while the balloon held %u MiB: macOS gets everything back; off until wsm-memd restarts "
                 "(trip %u; wsmg memory setup)", why, mib(d->bal.bytes), d->safe_trips);
    logf_(d, line);
    set_error(d, d->safe_why);
}

static void safety_check(struct wsm_memd *d, const struct wsm_mem_sample *s)
{
    const struct wsm_mem_config *c = &d->policy.cfg;
    const uint64_t gap = d->prev_tick_ms && s->t_ms > d->prev_tick_ms ? s->t_ms - d->prev_tick_ms : 0;
    char why[96];
    d->prev_tick_ms = s->t_ms;
    if (d->disabled) {
        d->crit_since_ms = 0;
        return;
    }
    if (d->safe) {
        if (d->safe_until_ms && s->t_ms >= d->safe_until_ms) {
            d->safe = 0;
            d->crit_since_ms = 0;
            logf_(d, "safety: steering again");
            set_error(d, "");
        }
        return;
    }
    const int held = d->have_balloon && d->bal.bytes > 0;
    if (!held) {
        d->crit_since_ms = 0;
        return;
    }
    if (c->safe_stall_ms && gap >= c->safe_stall_ms) {
        /* A stall with macOS under pressure after it may be the balloon's doing: trip. With normal pressure it was
           Windows (a busy host, a paused VM): steering goes on from where it was (the rates restart). */
        if (s->pressure >= WSM_MEM_PRESSURE_WARN) {
            snprintf(why, sizeof(why), "macOS stalled for %llu s", (unsigned long long)(gap / 1000));
            trip(d, s, why, "safety: macOS stalled");
            return;
        }
        d->stalls++;
        snprintf(why, sizeof(why), "macOS was stalled for %llu s (pressure normal: Windows was busy); steering on",
                 (unsigned long long)(gap / 1000));
        logf_(d, why);
    }
    if (s->pressure >= WSM_MEM_PRESSURE_CRITICAL) {
        if (!d->crit_since_ms) d->crit_since_ms = s->t_ms ? s->t_ms : 1;
        if (c->safe_critical_ms && s->t_ms - d->crit_since_ms >= c->safe_critical_ms) {
            snprintf(why, sizeof(why), "memory pressure critical for %u s", c->safe_critical_ms / 1000u);
            trip(d, s, why, "safety: pressure stayed critical");
        }
    } else {
        d->crit_since_ms = 0;
    }
}

/* Free-page hint. Pages macOS has free were touched once and stay in QEMU's working set although nothing uses them; the
   balloon only frees what it holds. On a quiet tick (no balloon move, normal pressure), when macOS's free memory grew
   since the last pass, the kext takes that free memory, the host releases it, and the kext gives it straight back:
   macOS keeps the pages (they come back on the next touch), Windows gets the RAM until then. Not in decommit mode (a
   page given back must be re-committed there, which can fail), never below a reserve of free memory. */
static void free_page_hint(struct wsm_memd *d, const struct wsm_mem_sample *s)
{
    const struct wsm_mem_config *c = &d->policy.cfg;
    uint64_t reserve = c->headroom / 2 > 512 * MIB ? c->headroom / 2 : 512 * MIB, amount, done = 0;
    char line[160];
    int rc;
    if (!d->ops.hint || d->hint_off || !c->hint_interval_ms || !d->have_balloon) return;
    if (!(d->bal.caps & WSMBUS_BAL_CAP_RELEASE) || (uint32_t)(d->bal.caps >> 32) == WSMBUS_BAL_MODE_DECOMMIT) return;
    if (s->pressure != WSM_MEM_PRESSURE_NORMAL || s->host_low) return;
    if (s->free_b < d->hint_mark) d->hint_mark = s->free_b;   /* used since: count new free pages from here */
    if (d->hint_passes && (s->t_ms - d->last_hint_ms < c->hint_interval_ms || s->free_b < d->hint_mark + 256 * MIB)) return;
    if (s->free_b < reserve + 64 * MIB) return;
    amount = s->free_b - reserve;
    if (amount > c->hint_max) amount = c->hint_max;
    amount = amount / WSMBUS_BALLOON_CHUNK * WSMBUS_BALLOON_CHUNK;
    rc = d->ops.hint(d->ops.ctx, amount, &done);
    d->last_hint_ms = s->t_ms;
    d->hint_mark = s->free_b;
    if (rc != 0) {
        d->hint_off = 1;
        logf_(d, "free-page hints: not available from this kext (only the balloon releases memory)");
        return;
    }
    d->hint_passes++;
    d->hint_last = done;
    d->hint_total += done;
    if (d->hint_passes == 1 || done >= GIB_) {
        snprintf(line, sizeof(line), "free-page hint: %u MiB of macOS's free memory handed to Windows", mib(done));
        logf_(d, line);
    }
}

int wsm_memd_tick(struct wsm_memd *d)
{
    struct wsm_mem_sample s;
    char line[200];
    int rc;

    d->ticks++;
    /* where the balloon is (and whether we may steer it): a report-only call */
    if (call_balloon(d, d->bal.bytes, 0) != 0) memset(&d->bal, 0, sizeof(d->bal));

    memset(&s, 0, sizeof(s));
    rc = d->ops.sample(d->ops.ctx, &s);
    d->sample_err = rc;
    if (rc != 0 || !s.total) {
        set_error(d, "cannot read macOS memory statistics");
        return WSM_MEM_HOLD;
    }
    s.balloon = d->bal.bytes;
    if (d->host.magic == WSMBUS_MEM_HOST_MAGIC) {
        s.host_limit = (uint64_t)d->host.limit_mib * MIB;
        s.host_low = (d->host.flags & WSMBUS_MEMF_HOST_LOW) != 0;
    }
    d->disabled = !d->policy.cfg.enabled || (d->host.magic == WSMBUS_MEM_HOST_MAGIC && (d->host.flags & WSMBUS_MEMF_HOST_OFF));
    /* a long gap (a stall): counters over it give rates that mean nothing; the next tick starts them afresh */
    if (d->prev_tick_ms && s.t_ms > d->prev_tick_ms + 10000) wsm_mem_policy_rebase(&d->policy);
    safety_check(d, &s);

    if (d->disabled || d->safe) {
        /* off (or tripped): everything back to macOS, then just report */
        memset(&d->dec, 0, sizeof(d->dec));
        d->dec.used = wsm_mem_used(&s);
        d->dec.need = wsm_mem_need(&s);
        d->dec.allowance = d->dec.new_allowance = d->dec.target = s.total - (s.balloon < s.total ? s.balloon : s.total);
        d->dec.reason = d->disabled ? (d->policy.cfg.enabled ? "turned off on Windows" : "turned off") : d->safe_reason;
        if (d->have_balloon && d->bal.bytes) {
            snprintf(line, sizeof(line), "%s: giving macOS its %u MiB back", d->disabled ? "off" : "safety", mib(d->bal.bytes));
            logf_(d, line);
            call_balloon(d, 0, d->bal.bytes);
        }
        d->last = s;
        publish(d);
        return WSM_MEM_HOLD;
    }

    wsm_mem_policy_step(&d->policy, &s, &d->dec);
    if (d->have_balloon && d->dec.new_balloon != d->bal.bytes) {
        uint64_t from = d->bal.bytes;
        uint64_t step = d->dec.new_balloon > from ? d->dec.new_balloon - from : from - d->dec.new_balloon;
        call_balloon(d, d->dec.new_balloon, step);
        snprintf(line, sizeof(line), "%s: macOS %u -> %u MiB (in use %u MiB, target %u MiB): %s",
                 d->dec.action == WSM_MEM_GROW ? "grow" : d->dec.action == WSM_MEM_SHRINK ? "shrink" : "adjust",
                 mib(s.total - from), mib(s.total - d->bal.bytes), mib(d->dec.used), mib(d->dec.target), d->dec.reason);
        logf_(d, line);
    } else if (!d->have_balloon) {
        d->dec.reason = "watching only (no balloon)";
    }
    if (d->dec.action == WSM_MEM_HOLD) free_page_hint(d, &s);
    d->last = s;
    publish(d);
    return d->have_balloon ? d->dec.action : WSM_MEM_HOLD;
}

void wsm_memd_release(struct wsm_memd *d)
{
    if (d->have_balloon && d->bal.bytes) call_balloon(d, 0, d->bal.bytes);
}

static const char *action_name(int a)
{
    return a == WSM_MEM_GROW ? "grow" : a == WSM_MEM_SHRINK ? "shrink" : "hold";
}

static const char *mode_name(uint32_t mode)
{
    switch (mode) {
    case WSMBUS_BAL_MODE_OFF: return "off";
    case WSMBUS_BAL_MODE_DISCARD: return "discard";
    case WSMBUS_BAL_MODE_RESET: return "reset";
    case WSMBUS_BAL_MODE_DECOMMIT: return "decommit";
    case WSMBUS_BAL_MODE_TRIM: return "trim";
    case WSMBUS_BAL_MODE_TRIM_RESET: return "trim-reset";
    default: return NULL;
    }
}

/* How Windows frees what the balloon holds. The device's BAL_CAPS is the word on it; when the kext has not passed
   them on (no balloon yet, an older kext), what Windows says it started QEMU with. A mode this build does not know is
   shown by number, never as "off" (an older wsm-memd once showed trim-reset as "off"). */
static void balloon_mode(const struct wsm_memd *d, char *buf, size_t len, const char **from)
{
    uint32_t mode;
    const char *n;
    if (d->bal.caps) {
        mode = (uint32_t)(d->bal.caps >> 32);
        *from = "device";
    } else if (d->host.magic == WSMBUS_MEM_HOST_MAGIC && d->host.bal_mode) {
        mode = d->host.bal_mode - 1;
        *from = "windows";
    } else {
        snprintf(buf, len, "%s", d->bal.released ? "releasing" : "off");
        *from = "none";
        return;
    }
    n = mode_name(mode);
    if (n) snprintf(buf, len, "%s", n);
    else snprintf(buf, len, "mode-%u", mode);
}

int wsm_memd_status_json(const struct wsm_memd *d, char *buf, size_t len)
{
    const struct wsm_mem_sample *s = &d->last;
    uint64_t allowance = s->total - (d->bal.bytes < s->total ? d->bal.bytes : s->total);
    char err[sizeof(d->error) * 2], why[sizeof(d->safe_why) * 2], mode[24];
    const char *from = "none", *win = NULL;
    size_t j = 0;
    for (const char *p = d->error; *p && j + 2 < sizeof(err); p++) {   /* the messages are ours; escape anyway */
        if (*p == '"' || *p == '\\') err[j++] = '\\';
        err[j++] = (*p >= 0x20) ? *p : ' ';
    }
    err[j] = 0;
    j = 0;
    for (const char *p = d->safe ? d->safe_why : ""; *p && j + 2 < sizeof(why); p++) {
        if (*p == '"' || *p == '\\') why[j++] = '\\';
        why[j++] = (*p >= 0x20) ? *p : ' ';
    }
    why[j] = 0;
    balloon_mode(d, mode, sizeof(mode), &from);
    if (d->host.magic == WSMBUS_MEM_HOST_MAGIC && d->host.bal_mode) win = mode_name(d->host.bal_mode - 1);
    int n = snprintf(buf, len,
                     "{\"enabled\":%s,\"active\":%s,\"balloon_mode\":\"%s\",\"balloon_mode_from\":\"%s\","
                     "\"windows_mode\":\"%s\",\"total_mib\":%u,\"used_mib\":%u,"
                     "\"allowance_mib\":%u,\"target_mib\":%u,\"balloon_mib\":%u,\"released_mib\":%u,\"cache_mib\":%u,"
                     "\"compressed_mib\":%u,\"free_mib\":%u,\"headroom_mib\":%u,\"floor_mib\":%u,\"pressure\":%d,"
                     "\"action\":\"%s\",\"reason\":\"%s\",\"grows\":%llu,\"shrinks\":%llu,\"host_limit_mib\":%u,"
                     "\"host_low\":%s,\"qemu_ws_mib\":%u,\"self_holds\":%llu,\"error\":\"%s\","
                     "\"need_mib\":%u,\"reclaimable_mib\":%u,\"backoffs\":%llu,\"stalls\":%llu,"
                     "\"hint_last_mib\":%u,\"hint_total_mib\":%u,\"hint_passes\":%llu,\"hints\":%s,"
                     "\"safe_mode\":%s,\"safe_trips\":%u,\"safe_retry_s\":%llu,\"safe_why\":\"%s\"}",
                     d->disabled ? "false" : "true", (d->have_balloon && !d->disabled) ? "true" : "false",
                     mode, from, win ? win : "", mib(s->total), mib(d->dec.used), mib(allowance), mib(d->dec.target),
                     mib(d->bal.bytes), mib(d->bal.released), mib(s->external), mib(s->compressor), mib(s->free_b),
                     mib(d->policy.cfg.headroom), mib(d->policy.cfg.floor), s->pressure, action_name(d->dec.action),
                     d->dec.reason ? d->dec.reason : "", (unsigned long long)d->policy.grows,
                     (unsigned long long)d->policy.shrinks, mib(s->host_limit), s->host_low ? "true" : "false",
                     d->host.magic == WSMBUS_MEM_HOST_MAGIC ? d->host.qemu_ws_mib : 0u,
                     (unsigned long long)d->policy.self_holds, err, mib(d->dec.need), mib(wsm_mem_reclaimable(s)),
                     (unsigned long long)d->policy.backoffs, (unsigned long long)d->stalls, mib(d->hint_last),
                     mib(d->hint_total), (unsigned long long)d->hint_passes,
                     (d->ops.hint && !d->hint_off && d->policy.cfg.hint_interval_ms) ? "true" : "false",
                     d->safe ? "true" : "false", d->safe_trips,
                     (unsigned long long)(d->safe && d->safe_until_ms > s->t_ms ? (d->safe_until_ms - s->t_ms + 999) / 1000 : 0),
                     why);
    return (n < 0 || (size_t)n >= len) ? -1 : n;
}
