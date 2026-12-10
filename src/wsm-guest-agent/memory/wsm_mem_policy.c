/* wsm_mem_policy.c - see wsm_mem_policy.h and docs/adaptive-memory.md. */
#include "wsm_mem_policy.h"

#include <stddef.h>

#define GIB (1024 * WSM_MEM_MIB)

static uint64_t sub_sat(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }
static uint64_t min_u(uint64_t a, uint64_t b) { return a < b ? a : b; }
static uint64_t max_u(uint64_t a, uint64_t b) { return a > b ? a : b; }
static uint64_t round_up(uint64_t v, uint64_t g) { return g ? (v + g - 1) / g * g : v; }

void wsm_mem_config_default(struct wsm_mem_config *c)
{
    c->enabled = 1;
    c->headroom = GIB;
    c->floor = 2 * GIB;
    c->ceiling = 0;
    c->granule = 64 * WSM_MEM_MIB;
    c->hysteresis = 256 * WSM_MEM_MIB;
    c->shrink_step = 128 * WSM_MEM_MIB;
    c->shrink_step_max = GIB;
    c->shrink_pct = 50;
    c->shrink_interval_ms = 2000;
    c->shrink_fast_interval_ms = 1000;
    c->hold_ms = 10000;
    c->backoff_ms = 5000;
    c->starve_rate = 2560;
    c->refault_rate = 2560;
    c->hint_interval_ms = 10000;
    c->hint_max = 2 * GIB;
    c->safe_critical_ms = 20000;
    c->safe_stall_ms = 30000;
    c->safe_retry_ms = 1800000;
}

#define CLAMP(field, lo, hi)                                                                                           \
    do {                                                                                                               \
        if (c->field < (lo)) { c->field = (lo); changed = 1; }                                                         \
        if (c->field > (hi)) { c->field = (hi); changed = 1; }                                                         \
    } while (0)

int wsm_mem_config_sanitize(struct wsm_mem_config *c)
{
    int changed = 0;
    CLAMP(headroom, 256 * WSM_MEM_MIB, 16 * GIB);
    CLAMP(floor, GIB, 256 * GIB);
    CLAMP(granule, 2 * WSM_MEM_MIB, GIB);
    if (c->hysteresis > 8 * GIB) { c->hysteresis = 8 * GIB; changed = 1; }
    CLAMP(shrink_step, 2 * WSM_MEM_MIB, 8 * GIB);
    CLAMP(shrink_step_max, c->shrink_step, 8 * GIB);
    CLAMP(shrink_pct, 1u, 100u);
    CLAMP(shrink_interval_ms, 1000u, 600000u);
    CLAMP(shrink_fast_interval_ms, 1000u, c->shrink_interval_ms);
    CLAMP(hold_ms, 1000u, 60000u);
    CLAMP(backoff_ms, 1000u, 60000u);
    CLAMP(starve_rate, 64, 1u << 24);
    CLAMP(refault_rate, 64, 1u << 24);
    /* 0 turns hints off; otherwise not more often than every 2 s, at least one balloon chunk */
    if (c->hint_interval_ms && c->hint_interval_ms < 2000u) { c->hint_interval_ms = 2000u; changed = 1; }
    if (c->hint_interval_ms > 3600000u) { c->hint_interval_ms = 3600000u; changed = 1; }
    CLAMP(hint_max, 2 * WSM_MEM_MIB, 64 * GIB);
    /* 0 turns each off; otherwise not so short that a normal spike trips it */
    if (c->safe_critical_ms && c->safe_critical_ms < 5000u) { c->safe_critical_ms = 5000u; changed = 1; }
    if (c->safe_stall_ms && c->safe_stall_ms < 10000u) { c->safe_stall_ms = 10000u; changed = 1; }
    if (c->safe_retry_ms && c->safe_retry_ms < 60000u) { c->safe_retry_ms = 60000u; changed = 1; }
    if (c->ceiling && c->ceiling < c->floor) { c->ceiling = c->floor; changed = 1; }
    return changed;
}

void wsm_mem_policy_init(struct wsm_mem_policy *p, const struct wsm_mem_config *cfg)
{
    struct wsm_mem_policy z = {0};
    *p = z;
    if (cfg) p->cfg = *cfg;
    else wsm_mem_config_default(&p->cfg);
    wsm_mem_config_sanitize(&p->cfg);
}

void wsm_mem_policy_rebase(struct wsm_mem_policy *p) { p->have_prev = 0; }

uint64_t wsm_mem_used(const struct wsm_mem_sample *s)
{
    uint64_t app = sub_sat(s->internal, s->purgeable);
    uint64_t wired = sub_sat(s->wired, s->balloon);
    return app + wired + s->compressor;
}

uint64_t wsm_mem_need(const struct wsm_mem_sample *s)
{
    return wsm_mem_used(s) - s->compressor + max_u(s->compressor, s->compressed_orig);
}

uint64_t wsm_mem_reclaimable(const struct wsm_mem_sample *s)
{
    return s->free_b + s->external + min_u(s->purgeable, s->internal);
}

/* a cumulative counter's rate in pages/s; 0 on the first tick and when it went backwards (a restart) */
static uint64_t rate_of(uint64_t now, uint64_t prev, uint64_t dt_ms)
{
    return (dt_ms && now >= prev) ? (now - prev) * 1000 / dt_ms : 0;
}

/* need_x + headroom, rounded, under the host's cap (never below need_x + a quarter headroom), clamped */
static uint64_t target_for(const struct wsm_mem_config *c, const struct wsm_mem_sample *s, uint64_t need_x,
                           uint64_t at_least, uint64_t floor_, uint64_t ceiling)
{
    uint64_t t = max_u(round_up(need_x + c->headroom, c->granule), at_least);
    if (s->host_limit) {
        uint64_t need = round_up(need_x + c->headroom / 4, c->granule);
        if (t > s->host_limit) t = max_u(s->host_limit, need);
    }
    return max_u(min_u(t, ceiling), floor_);
}

/* A shrink step: a share of the slack above the target (big while there is a lot to give back, small near the target),
   between shrink_step and shrink_step_max, and under `cap` (0 = none: halved each time macOS reacts to a shrink). */
static uint64_t shrink_step_for(const struct wsm_mem_config *c, uint64_t slack, uint64_t cap)
{
    uint64_t share = slack / 100 * c->shrink_pct;
    uint64_t hi = cap ? min_u(cap, c->shrink_step_max) : c->shrink_step_max;
    return max_u(c->shrink_step, min_u(hi, share));
}

void wsm_mem_policy_step(struct wsm_mem_policy *p, const struct wsm_mem_sample *s, struct wsm_mem_decision *d)
{
    const struct wsm_mem_config *c = &p->cfg;
    uint64_t total = s->total;
    uint64_t floor_ = min_u(c->floor, total);
    uint64_t ceiling = c->ceiling ? min_u(c->ceiling, total) : total;
    uint64_t balloon = min_u(s->balloon, total);
    uint64_t allowance = total - balloon;
    uint64_t used = wsm_mem_used(s), need = wsm_mem_need(s);
    uint64_t events = s->compressions + s->swapouts, refaults = s->decompressions + s->swapins;
    uint64_t target, keep, surplus_thr, avail = s->free_b + s->inactive, dt = 0, back, reclaim;
    int low = avail < c->headroom / 2;
    int tight = low || wsm_mem_reclaimable(s) < 2 * c->headroom;   /* near the bottom of what macOS can drop */
    int recent, ours, self = 0, backoff = 0, quick = s->host_low != 0, warn = s->pressure >= WSM_MEM_PRESSURE_WARN;
    const char *why = NULL;

    if (ceiling < floor_) ceiling = floor_;

    /* ---- rates of the cumulative counters ---- */
    if (p->have_prev && s->t_ms > p->prev_t_ms) dt = s->t_ms - p->prev_t_ms;
    p->rate = rate_of(events, p->prev_events, dt);
    p->refault = rate_of(refaults, p->prev_refaults, dt);
    p->pagein = rate_of(s->pageins, p->prev_pageins, dt);
    p->have_prev = 1;
    p->prev_t_ms = s->t_ms;
    p->prev_events = events;
    p->prev_refaults = refaults;
    p->prev_pageins = s->pageins;

    /* ---- shortage, or our own doing ---- */
    recent = p->ever_shrank && s->t_ms - p->last_shrink_ms < c->hold_ms;
    ours = recent && need <= p->need_at_shrink + c->headroom / 4;   /* nothing new wants memory since the shrink */
    back = p->refault + (low ? p->pagein : 0);
    if (s->pressure >= WSM_MEM_PRESSURE_CRITICAL) {
        why = "memory pressure";
    } else if (back > c->refault_rate) {
        if (ours && tight && !p->backed_off && p->last_step) backoff = 1;   /* one step too far: give it back */
        else if (ours && !low) self = 1;   /* churn with cache to spare, or macOS filling the room it got back */
        else why = "paging back in";
    } else if (warn) {
        if (ours) self = 1;
        else why = "memory pressure";
    } else if (p->rate > c->starve_rate) {
        if (ours) self = 1;
        else if (low) why = "compressing/swapping";
    }
    if (self) p->self_holds++;
    if ((self && warn) || backoff) {
        /* macOS felt that one: a short pause, then steps half the size of the one that did it */
        if (s->t_ms >= p->pause_until_ms || backoff)
            p->step_cap = max_u(c->shrink_step, (p->step_cap && p->step_cap < p->last_step ? p->step_cap : p->last_step) / 2);
        p->pause_until_ms = s->t_ms + c->backoff_ms;
    }

    /* ---- the highest need of the last hold: what a shrink aims at (a moment's dip does not count, a past peak does
       not either) ---- */
    if (need >= p->used_hi || s->t_ms - p->used_hi_ms >= c->hold_ms) {
        p->used_hi = need;
        p->used_hi_ms = s->t_ms;
    }

    /* ---- target = need + headroom (one headroom more on a shortage), rounded, clamped ---- */
    target = target_for(c, s, need, why ? round_up(allowance + c->headroom, c->granule) : 0, floor_, ceiling);
    keep = quick ? target : max_u(target, target_for(c, s, p->used_hi, 0, floor_, ceiling));

    d->used = used;
    d->need = need;
    d->target = target;
    d->allowance = allowance;
    d->new_allowance = allowance;
    d->starved = why != NULL;
    d->self_induced = self || backoff;
    d->action = WSM_MEM_HOLD;
    d->reason = self ? "macOS adjusting to our shrink" : "steady";

    /* the hysteresis only decides when a surplus starts; once it has, the shrink goes all the way to the target */
    surplus_thr = p->surplus ? 0 : c->hysteresis;
    if (backoff) {
        d->action = WSM_MEM_GROW;
        d->new_allowance = max_u(round_up(allowance + p->last_step, c->granule), target);
        d->reason = "macOS needed that back";
        p->backed_off = 1;
        p->backoffs++;
    } else if (allowance > ceiling) {
        /* above the ceiling (a new, smaller ceiling or host limit): come down like a shrink, but without the wait */
        if (!why) {
            d->action = WSM_MEM_SHRINK;
            d->new_allowance = max_u(allowance - min_u(c->shrink_step, allowance - ceiling), target);
            d->reason = "above the ceiling";
        }
    } else if (allowance < floor_) {
        d->action = WSM_MEM_GROW;
        d->new_allowance = floor_;
        d->reason = "below the floor";
    } else if (target > allowance) {
        d->action = WSM_MEM_GROW;
        d->new_allowance = target;
        d->reason = why ? why : "in use grew";
    } else if (allowance > target + surplus_thr && !why) {
        if (!p->surplus) {
            p->surplus = 1;
            p->surplus_since_ms = s->t_ms;
        }
        uint64_t slack = allowance > keep ? allowance - keep : 0;
        uint64_t step = shrink_step_for(c, slack, p->step_cap);
        uint32_t interval = step >= 2 * c->shrink_step ? c->shrink_fast_interval_ms : c->shrink_interval_ms;
        /* only shrink into what macOS can drop (free, file cache, purgeable), keeping half a headroom of it */
        reclaim = wsm_mem_reclaimable(s);
        reclaim = reclaim > c->headroom / 2 ? reclaim - c->headroom / 2 : 0;
        if (quick) step = max_u(step, 4 * c->shrink_step);
        step = min_u(min_u(step, slack), reclaim);
        if (!quick && s->t_ms - p->surplus_since_ms < c->hold_ms) {
            d->reason = "surplus, waiting";
        } else if (!quick && p->ever_grew && s->t_ms - p->last_grow_ms < c->hold_ms) {
            d->reason = "recently grew, waiting";
        } else if (warn || s->t_ms < p->pause_until_ms) {
            d->reason = "macOS adjusting to our shrink, waiting";
        } else if (!quick && p->ever_shrank && s->t_ms - p->last_shrink_ms < interval) {
            d->reason = self ? "macOS adjusting to our shrink" : "shrinking";
        } else if (allowance <= keep || (!p->releasing && slack < c->hysteresis)) {
            /* a release starts only when the surplus is there for the whole hold, so noise does not pump it */
            d->reason = "used more a moment ago, waiting";
        } else if (!step) {
            d->reason = "nothing macOS can drop";
        } else {
            d->action = WSM_MEM_SHRINK;
            d->new_allowance = allowance - step;
            d->reason = quick ? "the PC needs memory" : "unused";
            p->last_step = step;
            p->backed_off = 0;
            p->releasing = 1;
            if (step >= slack && keep <= target) {   /* reached the target itself: the next release starts afresh */
                p->step_cap = 0;
                p->releasing = 0;
            }
        }
    }
    if (d->action != WSM_MEM_SHRINK && !(allowance > target + surplus_thr && !why)) p->surplus = p->releasing = 0;

    if (d->new_allowance > ceiling) d->new_allowance = ceiling;
    if (d->new_allowance < floor_) d->new_allowance = floor_;
    if (d->new_allowance == allowance) d->action = WSM_MEM_HOLD;
    if (d->action == WSM_MEM_GROW) {
        p->grows++;
        p->surplus = p->releasing = 0;
        if (!backoff) {   /* a back-off has its own short pause; a real grow resets the pace and holds */
            p->step_cap = 0;
            p->last_grow_ms = s->t_ms;
            p->ever_grew = 1;
        }
    } else if (d->action == WSM_MEM_SHRINK) {
        p->shrinks++;
        p->last_shrink_ms = s->t_ms;
        p->ever_shrank = 1;
        p->need_at_shrink = need;
    }
    d->new_balloon = total - d->new_allowance;
}

/* ---- config text ------------------------------------------------------------------------------------------------- */
static int is_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r'; }

static int parse_u64(const char *a, const char *b, uint64_t *out)
{
    uint64_t v = 0;
    if (a == b) return 0;
    for (; a < b; a++) {
        if (*a < '0' || *a > '9') return 0;
        if (v > (UINT64_MAX - 9) / 10) return 0;
        v = v * 10 + (uint64_t)(*a - '0');
    }
    *out = v;
    return 1;
}

static uint32_t secs_ms(uint64_t n) { return (uint32_t)(n > 3600 ? 3600000 : n * 1000); }

static int key_is(const char *k, const char *ke, const char *name)
{
    for (; k < ke && *name; k++, name++)
        if (*k != *name) return 0;
    return k == ke && !*name;
}

int wsm_mem_config_parse(struct wsm_mem_config *c, const char *text)
{
    int bad = 0;
    const char *line = text;
    while (line && *line) {
        const char *end = line, *k, *ke, *v, *ve, *eq = NULL;
        uint64_t n;
        while (*end && *end != '\n') end++;
        k = line;
        while (k < end && is_space(*k)) k++;
        if (k < end && *k != '#') {
            for (eq = k; eq < end && *eq != '='; eq++) {}
            if (eq == end) {
                bad++;
            } else {
                ke = eq;
                while (ke > k && is_space(ke[-1])) ke--;
                v = eq + 1;
                while (v < end && is_space(*v)) v++;
                ve = end;
                while (ve > v && is_space(ve[-1])) ve--;
                if (!parse_u64(v, ve, &n) || n > ((uint64_t)1 << 30)) bad++;
                else if (key_is(k, ke, "enabled") && n <= 1) c->enabled = (int)n;
                else if (key_is(k, ke, "headroom_mib")) c->headroom = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "floor_mib")) c->floor = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "ceiling_mib")) c->ceiling = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "granule_mib")) c->granule = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "hysteresis_mib")) c->hysteresis = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "shrink_step_mib")) c->shrink_step = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "shrink_interval_s")) c->shrink_interval_ms = secs_ms(n);
                else if (key_is(k, ke, "shrink_fast_interval_s")) c->shrink_fast_interval_ms = secs_ms(n);
                else if (key_is(k, ke, "shrink_step_max_mib")) c->shrink_step_max = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "shrink_pct")) c->shrink_pct = (uint32_t)n;
                else if (key_is(k, ke, "hold_s")) c->hold_ms = secs_ms(n);
                else if (key_is(k, ke, "backoff_s")) c->backoff_ms = secs_ms(n);
                else if (key_is(k, ke, "starve_rate")) c->starve_rate = n;
                else if (key_is(k, ke, "refault_rate")) c->refault_rate = n;
                else if (key_is(k, ke, "hint_s")) c->hint_interval_ms = secs_ms(n);
                else if (key_is(k, ke, "hint_max_mib")) c->hint_max = n * WSM_MEM_MIB;
                else if (key_is(k, ke, "shrink_after_s") || key_is(k, ke, "clean_wait_s") || key_is(k, ke, "cooldown_s") ||
                         key_is(k, ke, "warn_pause_s")) {}   /* the old long waits: gone (memory.conf of older installs) */
                else if (key_is(k, ke, "safe_critical_s")) c->safe_critical_ms = secs_ms(n);
                else if (key_is(k, ke, "safe_stall_s")) c->safe_stall_ms = secs_ms(n);
                else if (key_is(k, ke, "safe_retry_s")) c->safe_retry_ms = secs_ms(n);
                else bad++;
            }
        }
        line = *end ? end + 1 : NULL;
    }
    return bad;
}
