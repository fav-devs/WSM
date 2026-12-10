/*
 * wsm_mem_policy.h - the adaptive-memory policy (docs/adaptive-memory.md). Pure C99: no macOS API, no allocation,
 * no clock of its own. wsm-memd feeds it one sample per tick and applies its decision through WsmBus.kext's balloon.
 * The same file builds on Linux for the tests (tests/memory).
 *
 * The rule, in the owner's words: "if the Mac is using 2 GB, Windows gives it 3 GB; if it grows to 3 GB, give it 4 GB."
 *
 *     allowance = what macOS may use        = RAM macOS booted with - balloon
 *     used      = what macOS actually needs = app memory + wired (without the balloon) + compressed
 *                 (Activity Monitor's "Memory Used"; the file cache is NOT counted: macOS fills any free RAM with it
 *                 and drops it as soon as something else needs the page)
 *     target    = used + headroom
 *
 *  - GROW at once (deflate the balloon) as soon as used + headroom is above the allowance (in `granule` steps), and by
 *    one more headroom when macOS shows real shortage: the memory-pressure level is warn/critical, or it is compressing /
 *    swapping faster than `starve_rate`. Growing follows the use; it never jumps to the maximum.
 *  - SHRINK slowly (inflate the balloon): only after the surplus (allowance - target) has stayed above `hysteresis`
 *    for `shrink_after_ms`, not within `shrink_after_ms` of a grow or of a shortage, and at most `shrink_step` per tick.
 *  - Never below `floor`, never above `ceiling` (default: everything macOS booted with), never above the host's limit
 *    unless macOS needs it (the host limit gives way to used + headroom / 4).
 */
#ifndef WSM_MEM_POLICY_H
#define WSM_MEM_POLICY_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_MEM_MIB ((uint64_t)1024 * 1024)

enum wsm_mem_pressure { WSM_MEM_PRESSURE_NORMAL = 0, WSM_MEM_PRESSURE_WARN = 1, WSM_MEM_PRESSURE_CRITICAL = 2 };

/* One reading of macOS's memory state. Byte counts, except the cumulative event counters (pages, never reset by macOS;
   a counter that goes backwards is treated as a restart and ignored for one tick). */
struct wsm_mem_sample {
    uint64_t t_ms;              /* monotonic milliseconds */
    uint64_t total;             /* RAM macOS booted with (hw.memsize) */
    uint64_t balloon;           /* held by the balloon right now (WsmBus.kext), counted inside `wired` by macOS */
    uint64_t free_b;            /* free + speculative */
    uint64_t internal;          /* anonymous pages (internal_page_count) */
    uint64_t purgeable;         /* purgeable pages (part of internal; macOS may drop them) */
    uint64_t external;          /* file-backed pages (the file cache) */
    uint64_t wired;             /* wired, INCLUDING the balloon */
    uint64_t compressor;        /* physical memory the compressor occupies */
    uint64_t compressions;      /* pages compressed (cumulative) */
    uint64_t swapouts;          /* pages swapped out (cumulative) */
    int pressure;               /* enum wsm_mem_pressure */
    uint64_t host_limit;        /* the Windows side's cap on the allowance, 0 = none */
    int host_low;               /* the Windows side is short of memory: shrink without the usual wait */
};

struct wsm_mem_config {
    int enabled;                /* wsm-memd only: 0 = give macOS everything and stay out of the way. Default 1 */
    uint64_t headroom;          /* slack kept above `used`. Default 1 GiB */
    uint64_t floor;             /* smallest allowance. Default 2 GiB */
    uint64_t ceiling;           /* largest allowance, 0 = total. Clamped to total */
    uint64_t granule;           /* allowance targets are rounded up to this. Default 64 MiB */
    uint64_t hysteresis;        /* surplus that is ignored. Default 256 MiB */
    uint64_t shrink_step;       /* most the allowance drops per tick. Default 256 MiB */
    uint32_t shrink_after_ms;   /* surplus must last this long, and no grow/shortage for this long. Default 60 s */
    uint64_t starve_rate;       /* compressions + swapouts, pages per second, that count as a shortage. Default 2560
                                   (10 MiB/s): macOS compresses a little all the time; a build that runs out compresses
                                   hundreds of MiB per second */
};

enum wsm_mem_action { WSM_MEM_HOLD = 0, WSM_MEM_GROW = 1, WSM_MEM_SHRINK = 2 };

struct wsm_mem_decision {
    int action;                 /* enum wsm_mem_action */
    uint64_t used;              /* as defined above */
    uint64_t target;            /* used + headroom, rounded and clamped */
    uint64_t allowance;         /* total - balloon, before this decision */
    uint64_t new_allowance;     /* after it (== allowance for HOLD) */
    uint64_t new_balloon;       /* total - new_allowance: what to ask WsmBus.kext for */
    int starved;                /* this tick saw a shortage */
    const char *reason;         /* short, static, for the log and `wsmg memory status` */
};

struct wsm_mem_policy {
    struct wsm_mem_config cfg;
    int have_prev;
    uint64_t prev_t_ms, prev_events;
    int surplus;                /* surplus seen on the previous tick */
    uint64_t surplus_since_ms;
    uint64_t last_grow_ms, last_starve_ms;
    int ever_grew, ever_starved;
    uint64_t grows, shrinks;    /* statistics */
    uint64_t rate;              /* last event rate (pages/s) */
};

void wsm_mem_config_default(struct wsm_mem_config *cfg);
/* Clamp a hand-edited config into sane ranges (headroom 256 MiB..16 GiB, floor >= 1 GiB, ...). Returns 1 if it changed. */
int  wsm_mem_config_sanitize(struct wsm_mem_config *cfg);
void wsm_mem_policy_init(struct wsm_mem_policy *p, const struct wsm_mem_config *cfg);
/* Feed one sample, get what to do. Never returns a balloon above total - floor or an allowance above the ceiling. */
void wsm_mem_policy_step(struct wsm_mem_policy *p, const struct wsm_mem_sample *s, struct wsm_mem_decision *d);
/* used, as defined above (saturating) */
uint64_t wsm_mem_used(const struct wsm_mem_sample *s);
/* Parse "key = value" lines (enabled, headroom_mib, floor_mib, ceiling_mib, granule_mib, hysteresis_mib, shrink_step_mib,
   shrink_after_s, starve_rate). Unknown keys and bad lines are skipped and counted in the return value. */
int  wsm_mem_config_parse(struct wsm_mem_config *cfg, const char *text);

#ifdef __cplusplus
}
#endif
#endif /* WSM_MEM_POLICY_H */
