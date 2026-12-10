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
    c->shrink_interval_ms = 3000;
    c->shrink_after_ms = 60000;
    c->cooldown_ms = 90000;
    c->starve_rate = 2560;
    c->refault_rate = 2560;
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
    CLAMP(shrink_interval_ms, 1000u, 600000u);
    CLAMP(shrink_after_ms, 5000u, 3600000u);
    if (c->cooldown_ms > 3600000u) { c->cooldown_ms = 3600000u; changed = 1; }
    CLAMP(starve_rate, 64, 1u << 24);
    CLAMP(refault_rate, 64, 1u << 24);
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

uint64_t wsm_mem_used(const struct wsm_mem_sample *s)
{
    uint64_t app = sub_sat(s->internal, s->purgeable);
    uint64_t wired = sub_sat(s->wired, s->balloon);
    return app + wired + s->compressor;
}

/* a cumulative counter's rate in pages/s; 0 on the first tick and when it went backwards (a restart) */
static uint64_t rate_of(uint64_t now, uint64_t prev, uint64_t dt_ms)
{
    return (dt_ms && now >= prev) ? (now - prev) * 1000 / dt_ms : 0;
}

/* used_x + headroom, rounded, under the host's cap (never below used_x + a quarter headroom), clamped */
static uint64_t target_for(const struct wsm_mem_config *c, const struct wsm_mem_sample *s, uint64_t used_x,
                           uint64_t at_least, uint64_t floor_, uint64_t ceiling)
{
    uint64_t t = max_u(round_up(used_x + c->headroom, c->granule), at_least);
    if (s->host_limit) {
        uint64_t need = round_up(used_x + c->headroom / 4, c->granule);
        if (t > s->host_limit) t = max_u(s->host_limit, need);
    }
    return max_u(min_u(t, ceiling), floor_);
}

void wsm_mem_policy_step(struct wsm_mem_policy *p, const struct wsm_mem_sample *s, struct wsm_mem_decision *d)
{
    const struct wsm_mem_config *c = &p->cfg;
    uint64_t total = s->total;
    uint64_t floor_ = min_u(c->floor, total);
    uint64_t ceiling = c->ceiling ? min_u(c->ceiling, total) : total;
    uint64_t balloon = min_u(s->balloon, total);
    uint64_t allowance = total - balloon;
    uint64_t used = wsm_mem_used(s);
    uint64_t events = s->compressions + s->swapouts, refaults = s->decompressions + s->swapins;
    uint64_t target, keep, surplus_thr, avail = s->free_b + s->inactive, dt = 0, back;
    int low = avail < c->headroom / 2;
    int cooling, ours, self = 0, quick = s->host_low != 0, warn = s->pressure >= WSM_MEM_PRESSURE_WARN;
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

    /* ---- the highest use of the last cooldown: what a shrink aims at ---- */
    if (used >= p->used_hi || s->t_ms - p->used_hi_ms >= c->cooldown_ms) {
        p->used_hi = used;
        p->used_hi_ms = s->t_ms;
    }

    /* ---- shortage, or our own doing ---- */
    cooling = p->ever_shrank && s->t_ms - p->last_shrink_ms < c->cooldown_ms;
    ours = cooling && used <= p->used_at_shrink + c->headroom / 4;   /* nothing new wants memory since the shrink */
    back = p->refault + (low ? p->pagein : 0);
    if (s->pressure >= WSM_MEM_PRESSURE_CRITICAL) {
        why = "memory pressure";
    } else if (back > (cooling ? 2 * c->refault_rate : c->refault_rate)) {
        why = "paging back in";
    } else if (warn) {
        if (ours) self = 1;
        else why = "memory pressure";
    } else if (p->rate > c->starve_rate) {
        if (ours) self = 1;
        else if (low) why = "compressing/swapping";
    }
    if (why) {
        p->last_starve_ms = s->t_ms;
        p->ever_starved = 1;
    }
    if (self) {
        p->self_holds++;
        if (warn) p->pause_until_ms = s->t_ms + c->cooldown_ms;
    }

    /* ---- target = used + headroom (one headroom more on a shortage), rounded, clamped ---- */
    target = target_for(c, s, used, why ? round_up(allowance + c->headroom, c->granule) : 0, floor_, ceiling);
    keep = quick ? target : max_u(target, target_for(c, s, p->used_hi, 0, floor_, ceiling));

    d->used = used;
    d->target = target;
    d->allowance = allowance;
    d->new_allowance = allowance;
    d->starved = why != NULL;
    d->self_induced = self;
    d->action = WSM_MEM_HOLD;
    d->reason = self ? "macOS adjusting to our shrink" : "steady";

    /* the hysteresis only decides when a surplus starts; once it has, the shrink goes all the way to the target */
    surplus_thr = p->surplus ? 0 : c->hysteresis;
    if (allowance > ceiling) {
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
        if (!quick && s->t_ms - p->surplus_since_ms < c->shrink_after_ms) {
            d->reason = "surplus, waiting";
        } else if (!quick && p->ever_grew && s->t_ms - p->last_grow_ms < c->shrink_after_ms) {
            d->reason = "recently grew, waiting";
        } else if (!quick && p->ever_starved && s->t_ms - p->last_starve_ms < c->shrink_after_ms) {
            d->reason = "recent shortage, waiting";
        } else if (warn || s->t_ms < p->pause_until_ms) {
            d->reason = "macOS adjusting to our shrink, waiting";
        } else if (!quick && p->ever_shrank && s->t_ms - p->last_shrink_ms < c->shrink_interval_ms) {
            d->reason = self ? "macOS adjusting to our shrink" : "shrinking slowly";
        } else if (allowance <= keep) {
            d->reason = "used more a moment ago, waiting";
        } else {
            uint64_t step = quick ? 4 * c->shrink_step : c->shrink_step;
            d->action = WSM_MEM_SHRINK;
            d->new_allowance = allowance - min_u(step, allowance - keep);
            d->reason = quick ? "the PC needs memory" : "unused for a while";
        }
    }
    if (d->action != WSM_MEM_SHRINK && !(allowance > target + surplus_thr && !why)) p->surplus = 0;

    if (d->new_allowance > ceiling) d->new_allowance = ceiling;
    if (d->new_allowance < floor_) d->new_allowance = floor_;
    if (d->new_allowance == allowance) d->action = WSM_MEM_HOLD;
    if (d->action == WSM_MEM_GROW) {
        p->grows++;
        p->last_grow_ms = s->t_ms;
        p->ever_grew = 1;
        p->surplus = 0;
    } else if (d->action == WSM_MEM_SHRINK) {
        p->shrinks++;
        p->last_shrink_ms = s->t_ms;
        p->ever_shrank = 1;
        p->used_at_shrink = used;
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
                else if (key_is(k, ke, "shrink_after_s")) c->shrink_after_ms = secs_ms(n);
                else if (key_is(k, ke, "cooldown_s")) c->cooldown_ms = secs_ms(n);
                else if (key_is(k, ke, "starve_rate")) c->starve_rate = n;
                else if (key_is(k, ke, "refault_rate")) c->refault_rate = n;
                else bad++;
            }
        }
        line = *end ? end + 1 : NULL;
    }
    return bad;
}
