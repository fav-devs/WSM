/*
 * wsm_memd_core.h - the loop of wsm-memd, the adaptive-memory daemon in the Mac (docs/adaptive-memory.md), without any
 * macOS API: the platform (wsm_memd_mac.c, or the tests' fakes) supplies samples and talks to WsmBus.kext.
 *
 * One tick:  sample macOS  ->  add the host's limit / "PC is low" / "off" from the last host block  ->  policy decision
 *            ->  move the balloon (grow: all at once; shrink: one proportional step)  ->  on a quiet tick, hand macOS's
 *            free pages to Windows (free-page hint)  ->  publish the report, read the host block for the next tick
 *            ->  status JSON for `wsmg memory status`.
 */
#ifndef WSM_MEMD_CORE_H
#define WSM_MEMD_CORE_H
#include <stddef.h>
#include <stdint.h>
#include "wsm_mem_policy.h"
#include "wsm_bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wsm_memd_balloon {          /* the kext's answer (struct wsmbus_balloon_state without the IOKit header) */
    uint64_t bytes, released, caps, max;
    uint32_t last_error;
};

struct wsm_memd_ops {
    void *ctx;
    /* Fill everything but balloon / host_limit / host_low (the core sets those). 0 or negative errno. */
    int (*sample)(void *ctx, struct wsm_mem_sample *s);
    /* Move the balloon toward target, at most max_step bytes (0 = report only). 0 or a negative WSMBUS_E_*. */
    int (*balloon)(void *ctx, uint64_t target, uint64_t max_step, struct wsm_memd_balloon *out);
    /* Publish the report, receive the host block. 0 or a negative WSMBUS_E_*. */
    int (*report)(void *ctx, const struct wsmbus_mem_guest *g, struct wsmbus_mem_host *h);
    void (*log)(void *ctx, const char *line);   /* one line per action / problem; may be NULL */
    /* Free-page hint: take up to max_bytes of macOS's free memory, have the host release it, and give it straight back
       (QEMU's working set drops; macOS keeps the pages). *done = bytes handed over. 0 or a negative WSMBUS_E_*. May be
       NULL (and an older kext answers WSMBUS_E_NOTSUP or similar): no hints. */
    int (*hint)(void *ctx, uint64_t max_bytes, uint64_t *done);
};

struct wsm_memd {
    struct wsm_memd_ops ops;
    struct wsm_mem_policy policy;
    struct wsm_mem_sample last;    /* last sample, with the balloon filled in */
    struct wsm_mem_decision dec;
    struct wsm_memd_balloon bal;
    struct wsmbus_mem_host host;
    int have_balloon;              /* the kext has a balloon and lets us steer it */
    int balloon_err;               /* last WSMBUS_E_* from ops.balloon (WSMBUS_E_BUSY: another daemon owns it) */
    int sample_err;
    int disabled;                  /* config enabled = 0, or the host said off */
    uint64_t ticks;
    char error[96];                /* last problem, for the status */
    /* self-protection (config safe_*): critical pressure or a stalled macOS while the balloon holds memory gives
       everything back and stops steering, for safe_retry_ms or (third trip) until a restart / reload */
    int safe;                      /* tripped: the balloon stays empty */
    uint32_t safe_trips;
    uint64_t safe_until_ms;        /* steer again from then, 0 = not before a restart / reload */
    uint64_t crit_since_ms;        /* critical pressure (with the balloon holding memory) since, 0 = not now */
    uint64_t prev_tick_ms;         /* t_ms of the previous sample */
    char safe_why[96];             /* why it tripped, for the log and the status */
    const char *safe_reason;       /* the short form (fits the bus report's 40 bytes; starts "safety:") */
    uint64_t stalls;               /* gaps of safe_stall_ms or more with normal pressure (Windows busy): no trip */
    /* free-page hints (config hint_*) */
    int hint_off;                  /* the kext cannot (older kext, decommit mode): no more tries */
    uint64_t last_hint_ms;         /* t_ms of the last pass */
    uint64_t hint_mark;            /* macOS's free memory right after the last pass (a new pass when it grew) */
    uint64_t hint_last, hint_total, hint_passes;   /* bytes in the last pass, in all; passes */
};

void wsm_memd_init(struct wsm_memd *d, const struct wsm_memd_ops *ops, const struct wsm_mem_config *cfg);
/* Replace the policy settings (SIGHUP); keeps the history so a reload does not reset the shrink timers. A reload also
   ends a self-protection trip (the user changed something: try again). */
void wsm_memd_reconfigure(struct wsm_memd *d, const struct wsm_mem_config *cfg);
/* One tick (call once a second). Returns the action taken (enum wsm_mem_action). */
int  wsm_memd_tick(struct wsm_memd *d);
/* Give everything back (SIGTERM, disable). */
void wsm_memd_release(struct wsm_memd *d);
/* Status as one JSON object (no newline). Returns the length, or -1 if buf is too small. */
int  wsm_memd_status_json(const struct wsm_memd *d, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
#endif /* WSM_MEMD_CORE_H */
