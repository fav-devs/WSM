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
    c->shrink_step = 256 * WSM_MEM_MIB;
    c->shrink_after_ms = 60000;
    c->starve_rate = 2560;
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
    CLAMP(shrink_after_ms, 5000u, 3600000u);
    CLAMP(starve_rate, 64, 1u << 24);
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

void wsm_mem_policy_step(struct wsm_mem_policy *p, const struct wsm_mem_sample *s, struct wsm_mem_decision *d)
{
    const struct wsm_mem_config *c = &p->cfg;
    uint64_t total = s->total;
    uint64_t floor_ = min_u(c->floor, total);
    uint64_t ceiling = c->ceiling ? min_u(c->ceiling, total) : total;
    uint64_t balloon = min_u(s->balloon, total);
    uint64_t allowance = total - balloon;
    uint64_t used = wsm_mem_used(s);
    uint64_t events = s->compressions + s->swapouts;
    uint64_t target, surplus_thr;
    int starved = 0;

    if (ceiling < floor_) ceiling = floor_;

    /* ---- shortage: macOS says so, or it is compressing / swapping fast ---- */
    p->rate = 0;
    if (p->have_prev && s->t_ms > p->prev_t_ms && events >= p->prev_events) {
        uint64_t dt = s->t_ms - p->prev_t_ms;
        p->rate = (events - p->prev_events) * 1000 / dt;
    }
    p->have_prev = 1;
    p->prev_t_ms = s->t_ms;
    p->prev_events = events;
    if (s->pressure >= WSM_MEM_PRESSURE_WARN || p->rate > c->starve_rate) starved = 1;
    if (starved) {
        p->last_starve_ms = s->t_ms;
        p->ever_starved = 1;
    }

    /* ---- target = used + headroom (one headroom more while starved), rounded, clamped ---- */
    target = round_up(used + c->headroom, c->granule);
    if (starved) target = max_u(target, round_up(allowance + c->headroom, c->granule));
    if (s->host_limit) {
        /* the host's cap wins over the headroom, but never over what macOS needs right now */
        uint64_t need = round_up(used + c->headroom / 4, c->granule);
        if (target > s->host_limit) target = max_u(s->host_limit, need);
    }
    target = max_u(min_u(target, ceiling), floor_);

    d->used = used;
    d->target = target;
    d->allowance = allowance;
    d->new_allowance = allowance;
    d->starved = starved;
    d->action = WSM_MEM_HOLD;
    d->reason = "steady";

    /* the hysteresis only decides when a surplus starts; once it has, the shrink goes all the way to the target */
    surplus_thr = p->surplus ? 0 : c->hysteresis;
    if (allowance > ceiling) {
        /* above the ceiling (a new, smaller ceiling or host limit): come down like a shrink, but without the wait */
        if (!starved) {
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
        d->reason = starved ? (s->pressure >= WSM_MEM_PRESSURE_WARN ? "memory pressure" : "compressing/swapping")
                            : "in use grew";
    } else if (allowance > target + surplus_thr && !starved) {
        int quick = s->host_low != 0;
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
        } else {
            uint64_t step = quick ? 4 * c->shrink_step : c->shrink_step;
            d->action = WSM_MEM_SHRINK;
            d->new_allowance = allowance - min_u(step, allowance - target);
            d->reason = quick ? "the PC needs memory" : "unused for a while";
        }
    }
    if (d->action != WSM_MEM_SHRINK && !(allowance > target + surplus_thr && !starved)) p->surplus = 0;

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
                else if (key_is(k, ke, "shrink_after_s")) c->shrink_after_ms = (uint32_t)(n > 3600 ? 3600000 : n * 1000);
                else if (key_is(k, ke, "starve_rate")) c->starve_rate = n;
                else bad++;
            }
        }
        line = *end ? end + 1 : NULL;
    }
    return bad;
}
