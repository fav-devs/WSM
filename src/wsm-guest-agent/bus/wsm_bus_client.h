/*
 * wsm_bus_client.h - libwsmbus: user-space access to WSM bus channels on the Mac (through WsmBus.kext's user client).
 * Used by the WSM Audio plug-in, the camera extension, the Companion (status) and wsmbusctl. A channel, once open, is
 * plain shared memory in the caller's address space: reads and writes are lock-free ring operations (wsm_bus_ring.h)
 * with no system call; only wsmbus_client_notify (after a write, if the host sleeps) and _wait enter the kernel.
 * Thread safety: a client may be used from several threads; one channel's rx ring by one thread, its tx ring by one thread.
 */
#ifndef WSM_BUS_CLIENT_H
#define WSM_BUS_CLIENT_H
#include <stdint.h>
#include "wsm_bus_proto.h"
#include "wsm_bus_ring.h"
#include "wsm_bus_uc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wsmbus_client wsmbus_client;

struct wsmbus_client_info {
    uint32_t version, session;       /* session 2 = connected to the Windows host */
    uint32_t host_epoch, guest_epoch;
    uint64_t proto_errors, present_mask;
};

struct wsmbus_channel {
    uint32_t chan, gen, dev_class;
    struct wsmbus_ring_view rx;      /* host -> guest */
    struct wsmbus_ring_view tx;      /* guest -> host */
    void *base;                      /* mapping (owned by the kext; revoked when the channel closes) */
    uint64_t size;
};

/* Returns 0 or a negative WSMBUS_E_* (WSMBUS_E_NOENT: no WsmBus.kext / no wsm-bus-pci device in this Mac). */
int  wsmbus_client_open(wsmbus_client **out);
void wsmbus_client_close(wsmbus_client *c);
int  wsmbus_client_info(wsmbus_client *c, struct wsmbus_client_info *info);
int  wsmbus_client_device(wsmbus_client *c, uint32_t chan, struct wsmbus_uc_device *d);
int  wsmbus_client_descriptor(wsmbus_client *c, uint32_t chan, void *buf, uint32_t *len);
/* First present device of a class whose name contains `name_part` (NULL = any). Returns its channel or < 0. */
int  wsmbus_client_find(wsmbus_client *c, uint32_t dev_class, const char *name_part, struct wsmbus_uc_device *d);
/* Open (blocks up to 3 s for the host), map and attach the rings. *status gets the host's answer (0 = live). */
int  wsmbus_client_open_channel(wsmbus_client *c, const struct wsmbus_uc_device *d, const void *params, uint32_t plen,
                                struct wsmbus_channel *ch, int32_t *status);
void wsmbus_client_close_channel(wsmbus_client *c, struct wsmbus_channel *ch);
/* After writing to ch->tx: tell the host (cheap when the host is polling: the kext only rings the doorbell if needed). */
int  wsmbus_client_notify(wsmbus_client *c, const struct wsmbus_channel *ch);
/* Block until one of `mask`'s channels has news (data, or closed) or timeout_ms passes. *got = channels with news. */
int  wsmbus_client_wait(wsmbus_client *c, uint64_t mask, uint32_t timeout_ms, uint64_t *got);
/* Clock mapping: host_ns = guest_ns + *offset_ns (valid when *rtt_ns != 0). */
int  wsmbus_client_clock(wsmbus_client *c, int64_t *offset_ns, uint64_t *rtt_ns);

/* Adaptive memory (docs/adaptive-memory.md). Both need root. The first caller of _balloon owns the balloon until it
   closes the client (then macOS gets everything back); others get WSMBUS_E_BUSY. No balloon (older QEMU device): E_IO. */
struct wsmbus_balloon_state {
    uint64_t bytes;          /* held by the balloon */
    uint64_t released;       /* of which Windows actually freed */
    uint64_t caps;           /* BAL_CAPS: WSMBUS_BAL_CAP_* | mode << 32 */
    uint64_t max;            /* largest balloon the kext allows */
    uint32_t last_error;     /* WSMBUS_BAL_E_*, or 0x100 = macOS had no memory to give right now */
};
/* Move the balloon toward `target` bytes, at most `max_step` bytes now (0 = just report). */
int  wsmbus_client_balloon(wsmbus_client *c, uint64_t target, uint64_t max_step, struct wsmbus_balloon_state *st);
/* Publish the memory report for the Windows side; get the host's block back (zeroed when absent). */
int  wsmbus_client_mem_report(wsmbus_client *c, const struct wsmbus_mem_guest *g, struct wsmbus_mem_host *h);
/* Free-page hint (the balloon's owner): hand up to max_bytes of macOS's free memory to Windows and take it straight back.
   *done = bytes handed over now. WSMBUS_E_IO when this kext or mode cannot (an older kext, decommit). */
int  wsmbus_client_free_hint(wsmbus_client *c, uint64_t max_bytes, uint64_t *done);

#ifdef __cplusplus
}
#endif
#endif /* WSM_BUS_CLIENT_H */
