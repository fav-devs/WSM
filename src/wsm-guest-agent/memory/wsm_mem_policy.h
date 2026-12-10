/*
 * wsm_mem_policy.h - the adaptive-memory policy (docs/adaptive-memory.md). Pure C99: no macOS API, no allocation,
 * no clock of its own. wsm-memd feeds it one sample per tick and applies its decision through WsmBus.kext's balloon.
 * The same file builds on Linux for the tests (tests/memory).
 *
 * The rule, in the owner's words: "if the Mac is using 2 GB, Windows gives it 3 GB; if it grows to 3 GB, give it 4 GB."
 * And after real use (Xcode): the allowance follows what macOS ACTUALLY uses, within seconds, in both directions; it is
 * never held high for minutes because of a past spike.
 *
 *     allowance = what macOS may use        = RAM macOS booted with - balloon
 *     used      = what macOS cannot drop    = anonymous memory (active, inactive and speculative; without purgeable)
 *                 + wired (without the balloon) + the compressor (Activity Monitor's "Memory Used")
 *     need      = used, with compressed pages counted at their full size (what the target is built on)
 *     reclaimable = free + file cache + purgeable: macOS drops these as soon as something else needs the page, so a
 *                 cache full of Xcode's files never holds RAM
 *     target    = need + headroom
 *
 *  - GROW at once (deflate the balloon) as soon as need + headroom is above the allowance (in `granule` steps), and by
 *    one more headroom when macOS shows a REAL shortage:
 *      - the memory-pressure level is critical;
 *      - pages come back from the compressor / swap (decompressions + swapins) faster than `refault_rate`, or file
 *        pages are read back in that fast while free + inactive is low;
 *      - the level is warn, or macOS compresses / swaps out faster than `starve_rate` while free + inactive is below
 *        half the headroom, and neither is our own doing (below).
 *    Growing follows the use; it never jumps to the maximum.
 *  - SHRINK in proportion (inflate the balloon): a step is `shrink_pct` of the slack above the target, between
 *    `shrink_step` and `shrink_step_max` (1 GiB, 1 GiB, 512 MiB, ... near the target 128 MiB), one per
 *    `shrink_fast_interval_ms` while the steps are big and per `shrink_interval_ms` near the target, and never more than
 *    the reclaimable memory less half a headroom. The only waits are short (`hold_ms`, 10 s): the surplus must have
 *    lasted that long, the last grow must be that old, and a shrink aims at the highest need of that window. Nothing
 *    earlier (a shortage a minute ago, a peak) keeps the allowance up.
 *  - THE COMPRESSOR: taking pages from macOS can make it compress idle pages (and briefly report warn) even with file
 *    cache left. Counting compressed pages at their full size keeps that from pulling the target down (it flapped at
 *    idle before). Within `hold_ms` after a shrink, while the need has not grown by a quarter headroom since:
 *      - compressing / warn are put down to the shrink: no grow; the next steps are half as big and wait `backoff_ms`;
 *      - pages coming back (refaults, page-ins with little left) near the bottom (less than two headrooms macOS could
 *        drop) mean it went one step too far: that step is given back at once (once per step), then `backoff_ms` and
 *        half-size steps. Pages coming back with plenty to drop are churn (macOS compressed instead of dropping
 *        cache), and after a back-off macOS filling the room it got back: no grow. Critical pressure always counts.
 *    A release starts only once the slack above the highest need of the hold is a `hysteresis` or more (noise does not
 *    pump the balloon); once it runs it goes all the way to the target.
 *  - The Windows side short of memory (host_low): no waiting, 4 steps per tick, but still not under warn pressure.
 *  - Never below `floor`, never above `ceiling` (default: everything macOS booted with), never above the host's limit
 *    unless macOS needs it (the host limit gives way to need + headroom / 4).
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
    uint64_t compressed_orig;   /* what the pages in the compressor hold, uncompressed (0 = not known: = compressor) */
    uint64_t compressions;      /* pages compressed (cumulative) */
    uint64_t swapouts;          /* pages swapped out (cumulative) */
    uint64_t decompressions;    /* pages taken back out of the compressor (cumulative) */
    uint64_t swapins;           /* pages swapped back in (cumulative) */
    uint64_t pageins;           /* file pages read in (cumulative) */
    uint64_t inactive;          /* inactive pages (macOS takes these first when it needs a page) */
    int pressure;               /* enum wsm_mem_pressure */
    uint64_t host_limit;        /* the Windows side's cap on the allowance, 0 = none */
    int host_low;               /* the Windows side is short of memory: shrink without the usual wait */
};

struct wsm_mem_config {
    int enabled;                /* wsm-memd only: 0 = give macOS everything and stay out of the way. Default 1 */
    uint64_t headroom;          /* slack kept above `need`. Default 1 GiB */
    uint64_t floor;             /* smallest allowance. Default 2 GiB */
    uint64_t ceiling;           /* largest allowance, 0 = total. Clamped to total */
    uint64_t granule;           /* allowance targets are rounded up to this. Default 64 MiB */
    uint64_t hysteresis;        /* surplus that is ignored. Default 256 MiB */
    uint64_t shrink_step;       /* smallest shrink step (near the target, and after macOS reacted). Default 128 MiB */
    uint64_t shrink_step_max;   /* largest shrink step. Default 1 GiB */
    uint32_t shrink_pct;        /* a step is this share of the slack above the target, within the two. Default 50 */
    uint32_t shrink_interval_ms;/* one shrink step per this near the target (steps under 2 x shrink_step). Default 2 s */
    uint32_t shrink_fast_interval_ms; /* ... and per this while the steps are bigger. Default 1 s */
    uint32_t hold_ms;           /* the only wait: a surplus must last this long, the last grow be this old; a shrink aims
                                   at the highest need of this long; compressing / warn this soon after a shrink are put
                                   down to it. Default 10 s (1..60 s) */
    uint32_t backoff_ms;        /* after macOS reacted to a shrink (warn, pages coming back): no shrink for this long,
                                   then steps half the size. Default 5 s (1..60 s) */
    uint64_t starve_rate;       /* compressions + swapouts, pages per second, that count as a shortage (with little free
                                   + inactive left). Default 2560 (10 MiB/s): macOS compresses a little all the time; a
                                   build that runs out compresses hundreds of MiB per second */
    uint64_t refault_rate;      /* decompressions + swapins, pages per second, that count as a shortage. Default 2560 */
    /* wsm-memd only (wsm_memd_core.c; the policy itself ignores these). Free-page hints: macOS's free pages are handed
       to Windows (taken, released, given straight back) so QEMU's working set drops to what macOS holds: */
    uint32_t hint_interval_ms;  /* at most this often, when free memory grew. Default 10 s; 0 = off */
    uint64_t hint_max;          /* at most this much per pass. Default 2 GiB */
    /* self-protection, while the balloon holds memory: */
    uint32_t safe_critical_ms;  /* critical pressure this long: give macOS everything back and stop. Default 20 s; 0 off */
    uint32_t safe_stall_ms;     /* a gap this long between two ticks AND macOS under pressure after it (a stall the
                                   balloon may have caused): the same. A stall with normal pressure (Windows was busy) only
                                   restarts the rates. Default 30 s; 0 off */
    uint32_t safe_retry_ms;     /* after a trip, steer again after this long (a third trip: never, until wsm-memd
                                   restarts or reloads its settings). Default 30 min; 0 = never */
};

enum wsm_mem_action { WSM_MEM_HOLD = 0, WSM_MEM_GROW = 1, WSM_MEM_SHRINK = 2 };

struct wsm_mem_decision {
    int action;                 /* enum wsm_mem_action */
    uint64_t used;              /* as defined above */
    uint64_t need;              /* used, compressed pages at full size */
    uint64_t target;            /* need + headroom, rounded and clamped */
    uint64_t allowance;         /* total - balloon, before this decision */
    uint64_t new_allowance;     /* after it (== allowance for HOLD) */
    uint64_t new_balloon;       /* total - new_allowance: what to ask WsmBus.kext for */
    int starved;                /* this tick saw a (real) shortage */
    int self_induced;           /* this tick saw compressing / warn / refaults put down to our own recent shrink */
    const char *reason;         /* short, static, for the log and `wsmg memory status` */
};

struct wsm_mem_policy {
    struct wsm_mem_config cfg;
    int have_prev;
    uint64_t prev_t_ms, prev_events, prev_refaults, prev_pageins;
    int surplus;                /* surplus seen on the previous tick */
    uint64_t surplus_since_ms;
    uint64_t last_grow_ms, last_shrink_ms;
    int ever_grew, ever_shrank;
    uint64_t pause_until_ms;    /* no shrink before this (macOS reacted to one) */
    uint64_t step_cap;          /* largest shrink step until the target is reached, 0 = none (halved on each reaction) */
    uint64_t last_step;         /* the last shrink step */
    int backed_off;             /* the last shrink step was given back already */
    int releasing;              /* a release is under way (it goes on to the target without the hysteresis) */
    uint64_t used_hi, used_hi_ms;   /* highest need of the last hold_ms (what a shrink aims at) */
    uint64_t need_at_shrink;    /* need at the last shrink step */
    uint64_t grows, shrinks, self_holds, backoffs;   /* statistics */
    uint64_t rate;              /* last compress + swap-out rate (pages/s) */
    uint64_t refault;           /* last decompress + swap-in rate (pages/s) */
    uint64_t pagein;            /* last file page-in rate (pages/s) */
};

void wsm_mem_config_default(struct wsm_mem_config *cfg);
/* Clamp a hand-edited config into sane ranges (headroom 256 MiB..16 GiB, floor >= 1 GiB, ...). Returns 1 if it changed. */
int  wsm_mem_config_sanitize(struct wsm_mem_config *cfg);
void wsm_mem_policy_init(struct wsm_mem_policy *p, const struct wsm_mem_config *cfg);
/* Feed one sample, get what to do. Never returns a balloon above total - floor or an allowance above the ceiling. */
void wsm_mem_policy_step(struct wsm_mem_policy *p, const struct wsm_mem_sample *s, struct wsm_mem_decision *d);
/* used, need and reclaimable, as defined above (saturating) */
uint64_t wsm_mem_used(const struct wsm_mem_sample *s);
uint64_t wsm_mem_need(const struct wsm_mem_sample *s);
uint64_t wsm_mem_reclaimable(const struct wsm_mem_sample *s);
/* A rate-restart: the next sample's counters are a new baseline (after a stall their rates mean nothing). */
void wsm_mem_policy_rebase(struct wsm_mem_policy *p);
/* Parse "key = value" lines (enabled, headroom_mib, floor_mib, ceiling_mib, granule_mib, hysteresis_mib, shrink_step_mib,
   shrink_step_max_mib, shrink_pct, shrink_interval_s, shrink_fast_interval_s, hold_s, backoff_s, starve_rate,
   refault_rate, hint_s, hint_max_mib, safe_critical_s, safe_stall_s, safe_retry_s). The keys of the old long waits
   (shrink_after_s, clean_wait_s, cooldown_s, warn_pause_s) are accepted and ignored. Unknown keys and bad lines are
   skipped and counted in the return value. */
int  wsm_mem_config_parse(struct wsm_mem_config *cfg, const char *text);

#ifdef __cplusplus
}
#endif
#endif /* WSM_MEM_POLICY_H */
