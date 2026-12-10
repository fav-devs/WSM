/*
 * wsm_bus_ring.h - single-producer / single-consumer frame rings of the WSM bus (wire format: wsm_bus_proto.h).
 * Plain C, no allocation, no locks, no libc beyond memcpy/memset: the same file builds into the guest kext
 * (WsmBus.kext), the guest user library (libwsmbus) and the Linux tests. The host has a C++ twin
 * (src/wsm-runtime/include/wsm/bus/ring.hpp); tests/bus/ checks that each one reads what the other writes.
 *
 * Everything read from the shared memory is treated as untrusted: a peer that scribbles over the ring makes calls fail
 * with WSMBUS_E_IO (the caller closes the channel), never read or write outside the ring.
 */
#ifndef WSM_BUS_RING_H
#define WSM_BUS_RING_H
#include <stdint.h>
#include <string.h>   /* size_t, NULL, memcpy: also present in Kernel.framework */
#include "wsm_bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wsmbus_ring_view {
    struct wsmbus_ring *r;
    uint8_t *data;
    uint32_t size;             /* data bytes (power of two), copied at attach: never re-read from shared memory */
    uint32_t max_payload;      /* copied at attach */
    uint32_t window;           /* consumer: credit window in bytes (0 = whole ring) */
    uint64_t peek_next;        /* consumer: tail after the frame returned by the last peek, 0 if none */
};

/* Total bytes a ring needs for `data_size` bytes of frames. */
static inline uint32_t wsmbus_ring_bytes(uint32_t data_size) { return WSMBUS_RING_HDR + data_size; }
/* Bytes one frame with `len` payload bytes takes in the ring. */
static inline uint32_t wsmbus_frame_bytes(uint32_t len)
{
    return (uint32_t)((sizeof(struct wsmbus_frame) + (uint64_t)len + WSMBUS_FRAME_ALIGN - 1) & ~(uint64_t)(WSMBUS_FRAME_ALIGN - 1));
}

/* Host side (and tests): write a fresh ring header into `mem` (total_bytes = header + data, data a power of two >= 4096).
   max_payload 0 = the largest allowed (data_size / 2 - frame header). Returns 0 or WSMBUS_E_INVAL. */
int wsmbus_ring_format(void *mem, uint32_t total_bytes, uint32_t max_payload);
/* Reset counters of an existing ring (both sides idle). */
void wsmbus_ring_reset(void *mem);
/* Both sides: check the header and fill a view. Returns 0 or WSMBUS_E_INVAL / WSMBUS_E_IO. */
int wsmbus_ring_attach(struct wsmbus_ring_view *v, void *mem, uint32_t total_bytes);

/* ---- producer ---- */
/* Payload bytes a single frame could carry right now (0 if nothing fits). */
uint32_t wsmbus_ring_writable(const struct wsmbus_ring_view *v);
/* Publish one frame made of two parts (p2 may be NULL). Returns 0, WSMBUS_E_AGAIN (no space or credit: nothing written),
   WSMBUS_E_TOOBIG or WSMBUS_E_IO. `seq` is taken from the ring's frame counter. */
int wsmbus_ring_write2(struct wsmbus_ring_view *v, uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns,
                       const void *p1, uint32_t l1, const void *p2, uint32_t l2);
static inline int wsmbus_ring_write(struct wsmbus_ring_view *v, uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns,
                                    const void *p, uint32_t len)
{
    return wsmbus_ring_write2(v, type, flags, aux, ts_ns, p, len, NULL, 0);
}
/* Lossy write: like write, but a full ring counts a drop instead of failing. Returns 0 (written), 1 (dropped) or error. */
int wsmbus_ring_write_or_drop(struct wsmbus_ring_view *v, uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns,
                              const void *p, uint32_t len);
/* After a successful write: returns 1 if the consumer asked to be woken (and clears its flag). */
int wsmbus_ring_take_consumer_wake(struct wsmbus_ring_view *v);
/* Producer about to wait for space: sets prod_wait, full barrier; returns 1 if it should sleep (still no room for `len`),
   0 if room appeared meanwhile (flag cleared again). */
int wsmbus_ring_producer_prepare_wait(struct wsmbus_ring_view *v, uint32_t len);

/* ---- consumer ---- */
/* Set the credit window (bytes the producer may have queued; 0 = whole ring) and publish credit = tail + window. */
void wsmbus_ring_set_window(struct wsmbus_ring_view *v, uint32_t window);
/* Look at the next frame without consuming it. Returns 1 (hdr and *payload filled; payload points INTO the ring and is only
   valid until wsmbus_ring_consume), 0 (empty) or WSMBUS_E_IO (corrupt ring). PAD frames are skipped internally. */
int wsmbus_ring_peek(struct wsmbus_ring_view *v, struct wsmbus_frame *hdr, const uint8_t **payload);
/* Release the frame returned by the last peek, and move credit forward. */
void wsmbus_ring_consume(struct wsmbus_ring_view *v);
/* Copying read: peek + copy up to cap bytes + consume. Returns payload length (may exceed cap: truncated), 0 empty, <0 error.
   A frame with a zero-length payload returns 0 too but fills *hdr with hdr->type != 0; callers check hdr->len. */
int wsmbus_ring_read(struct wsmbus_ring_view *v, struct wsmbus_frame *hdr, void *buf, uint32_t cap, int *got_frame);
/* Bytes queued (head - tail). */
uint64_t wsmbus_ring_queued(const struct wsmbus_ring_view *v);
/* Consumer about to sleep: sets cons_wait, full barrier; returns 1 if it should sleep (still empty), else 0. */
int wsmbus_ring_consumer_prepare_wait(struct wsmbus_ring_view *v);
/* After consuming: returns 1 if the producer is waiting for space (and clears its flag). */
int wsmbus_ring_take_producer_wake(struct wsmbus_ring_view *v);

#ifdef __cplusplus
}
#endif
#endif /* WSM_BUS_RING_H */
