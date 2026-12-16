/*
 * wsm_bus_core.h - guest side of the WSM bus control protocol (docs/wsm-bus.md), in plain C with no allocation.
 * Built into WsmBus.kext (kernel) and into the Linux tests (tests/bus/), where it talks to the host C++ library
 * (src/wsm-runtime/include/wsm/bus/host_bus.hpp) over a loopback transport.
 *
 * The core owns channel 0 (HELLO, device announce/remove, open/close, ping/pong). Data channels are only tracked here
 * (state, generation, descriptor); their rings are used by whoever opened them: a kernel client (the HID devices) or a
 * user process that mapped the channel region through the kext's user client (audio plug-in, camera extension).
 *
 * Not thread safe: the caller serialises every call (the kext holds its gate lock, tests are single threaded).
 */
#ifndef WSM_BUS_CORE_H
#define WSM_BUS_CORE_H
#include <stdint.h>
#include "wsm_bus_proto.h"
#include "wsm_bus_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WSMBUS_DESC_MAX 4096u   /* largest class descriptor kept per channel (HID report descriptors are far smaller) */

enum wsmbus_open_state { WSMBUS_OS_CLOSED = 0, WSMBUS_OS_OPENING = 1, WSMBUS_OS_OPEN = 2, WSMBUS_OS_CLOSING = 3 };

struct wsmbus_guest_dev {
    uint32_t present;          /* announced and not removed */
    uint32_t gen;
    uint32_t dev_class, dev_id, flags;
    char     name[64];
    uint32_t desc_len;
    uint8_t  desc[WSMBUS_DESC_MAX];
    int32_t  open_state;       /* enum wsmbus_open_state */
    int32_t  last_status;      /* OPEN_ACK status / CLOSE reason */
    uint64_t owner;            /* opaque id of the opener (user client), 0 = none */
    uint32_t ack_pending;      /* host CLOSE seen, CLOSE_ACK held back (wsmbus_guest_ack_close); the channel cannot reopen */
    uint32_t ack_gen;
};

enum wsmbus_event_kind {
    WSMBUS_EV_SESSION_UP = 1,  /* HELLO exchanged; chan = 0 */
    WSMBUS_EV_SESSION_DOWN,    /* host detached or restarted: every channel is closed, every device removed */
    WSMBUS_EV_DEV_ADDED,
    WSMBUS_EV_DEV_REMOVED,
    WSMBUS_EV_OPENED,          /* status = OPEN_ACK status (0 = live) */
    WSMBUS_EV_CLOSED,          /* status = reason */
    WSMBUS_EV_DATA,            /* pending bit seen for an open channel */
};

struct wsmbus_guest;
struct wsmbus_guest_ops {
    void (*doorbell)(void *ctx, uint32_t chan);   /* write BAR0 DOORBELL */
    uint64_t (*now_ns)(void *ctx);                /* monotonic clock (mach_absolute_time in ns) */
    void (*event)(void *ctx, struct wsmbus_guest *g, int kind, uint32_t chan, int32_t status);
};

struct wsmbus_guest {
    uint8_t *shm;
    uint64_t size;
    struct wsmbus_shm_hdr *hdr;
    const struct wsmbus_guest_ops *ops;
    void *ctx;
    uint32_t guest_epoch;
    uint32_t host_epoch;       /* epoch the control rings were attached for; 0 = not attached */
    int      session;          /* 0 none, 1 HELLO sent, 2 established */
    uint16_t peer_major, peer_minor;
    uint64_t features;         /* negotiated */
    struct wsmbus_ring_view ctl_rx, ctl_tx;
    /* clock sync: host_ns ~= guest_ns + clock_offset_ns (best of the recent samples, by round-trip time) */
    int64_t  clock_offset_ns;
    uint64_t clock_rtt_ns;     /* 0 = no sample yet */
    uint32_t clock_samples;
    uint32_t ping_id;
    uint64_t proto_errors;
    /* Set by the event callback while handling WSMBUS_EV_CLOSED with in_host_close != 0: the core then holds the
       CLOSE_ACK until wsmbus_guest_ack_close(). The kext uses it to give a user process (coreaudiod's IO thread) time to
       stop touching the rings before their mapping is revoked and the host may reuse the region. */
    int      in_host_close;
    int      defer_ack;
    struct wsmbus_guest_dev dev[WSMBUS_MAX_CHANNELS];
};

/* Attach to the shared memory. Returns 0, or WSMBUS_E_INVAL if `size` cannot hold the layout. The host may format later:
   wsmbus_guest_service() notices it. guest_epoch: a number that changes on every driver start. */
int wsmbus_guest_start(struct wsmbus_guest *g, void *shm, uint64_t size, const struct wsmbus_guest_ops *ops, void *ctx,
                       uint32_t guest_epoch);
/* Mark the guest side gone (the host closes everything it had open for us). */
void wsmbus_guest_stop(struct wsmbus_guest *g);
/* Do all pending work: (re)attach after a host format, drain the control ring, report data on open channels.
   Call on every interrupt and from a slow timer (1 s) as a safety net. Returns the number of messages handled or < 0. */
int wsmbus_guest_service(struct wsmbus_guest *g);
/* Ask the host to open `chan` (must be announced and closed). params: class-specific (wsm_bus_devices.h). */
int wsmbus_guest_open(struct wsmbus_guest *g, uint32_t chan, uint64_t owner, const void *params, uint32_t params_len);
int wsmbus_guest_close(struct wsmbus_guest *g, uint32_t chan, int32_t reason);
/* Send the CLOSE_ACK held back for `chan` (see defer_ack). Returns 0, or WSMBUS_E_NOENT if none was pending. */
int wsmbus_guest_ack_close(struct wsmbus_guest *g, uint32_t chan);
/* Close every channel that `owner` holds (its process died). Returns how many. */
int wsmbus_guest_close_owner(struct wsmbus_guest *g, uint64_t owner);
int wsmbus_guest_ping(struct wsmbus_guest *g);
/* Validated ring views of an OPEN channel: rx = host->guest, tx = guest->host. */
int wsmbus_guest_rings(struct wsmbus_guest *g, uint32_t chan, struct wsmbus_ring_view *rx, struct wsmbus_ring_view *tx);
/* Validated [offset, size) of a channel region inside the shared memory (for user-client mappings). */
int wsmbus_guest_region(struct wsmbus_guest *g, uint32_t chan, uint64_t *off, uint32_t *size);
/* After writing to a data ring: set the pending bit and ring the doorbell if the host is asleep. */
void wsmbus_guest_notify(struct wsmbus_guest *g, uint32_t chan);
/* Before the driver sleeps (no interrupt pending): returns 1 if it may sleep, 0 if work arrived meanwhile. */
int wsmbus_guest_prepare_sleep(struct wsmbus_guest *g);
/* host_ns -> guest_ns using the clock estimate (identity until the first PONG). */
uint64_t wsmbus_guest_host_to_local(const struct wsmbus_guest *g, uint64_t host_ns);

#ifdef __cplusplus
}
#endif
#endif /* WSM_BUS_CORE_H */
