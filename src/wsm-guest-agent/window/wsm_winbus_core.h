/*
 * wsm_winbus_core.h - the guest end of the window-pictures channel (WSMBUS_CLASS_WINDOW, docs/window-bus.md).
 * wsm-winbus relays the channel to wsm_winshot's TCP port (127.0.0.1:4445), so the helper serves the host exactly as it
 * serves an ssh tunnel: no change to the helper, no ssh in the picture path. This file is the relay without the Mac
 * parts (no IOKit, no libwsmbus): plain C11 + POSIX threads and sockets. tests/bus/ runs it on Linux against the host's
 * window::Link over real rings, with a socketpair standing in for the helper.
 *
 * Threads: the "up" thread (wsmwin_relay_up) is the ONLY producer on the g2h ring: it reads the helper's socket and
 * writes WIN_BYTES, and sends every WIN_RESET. The "down" side (wsmwin_relay_down, called by the owner's loop) is the
 * only consumer of the h2g ring: it starts sessions, connects to the helper on a session's first bytes and writes the
 * commands to it. Keeping one producer per ring avoids a three-way wait (see the .c file).
 */
#ifndef WSM_WINBUS_CORE_H
#define WSM_WINBUS_CORE_H
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "wsm_bus_proto.h"
#include "wsm_bus_devices.h"
#include "wsm_bus_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wsmwin_io {
    void (*notify)(void *ctx);       /* ring the host after writing g2h or consuming h2g it waits on */
    /* g2h ring full: sleep a little (the host will make room). Nonzero = give up (stopping). */
    int  (*wait_room)(void *ctx);
    /* Open a fresh connection to the helper; returns a connected stream fd, or -1. */
    int  (*connect_helper)(void *ctx);
    void *ctx;
};

/* Writes n bytes (n = 0: one empty frame) as `type` frames with aux = session, at most max_chunk bytes each (0 = the
   ring's max). Waits for room via io->wait_room. Returns 0, or WSMBUS_E_AGAIN (gave up), or WSMBUS_E_IO (ring broken). */
int wsmwin_send(struct wsmbus_ring_view *tx, const struct wsmwin_io *io, uint16_t type, uint32_t session,
                const void *p, size_t n, uint32_t max_chunk);

struct wsmwin_relay {
    struct wsmbus_ring_view *rx;     /* h2g: commands */
    struct wsmbus_ring_view *tx;     /* g2h: the helper's output */
    struct wsmwin_io io;
    uint32_t max_chunk;              /* 0 = ring max */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    /* under mu */
    int fd;                          /* connection to the helper for `session` (the up thread reads it), -1 none */
    int wfd;                         /* dup of it for commands; only wsmwin_relay_down touches it (no lock needed) */
    uint32_t session;                /* current host session, 0 none */
    uint32_t failed;                 /* session whose connect failed (its later bytes are ignored) */
    uint32_t reset_pending;          /* session the up thread must report as ended, 0 none */
    int stop;
    /* statistics (under mu) */
    uint64_t sessions, connects, connect_failures, bytes_up, bytes_down, stale, errors;
};

void wsmwin_relay_init(struct wsmwin_relay *r, struct wsmbus_ring_view *rx, struct wsmbus_ring_view *tx,
                       const struct wsmwin_io *io, uint32_t max_chunk);
void wsmwin_relay_destroy(struct wsmwin_relay *r);   /* after stop + join */
/* Thread body: helper -> g2h. Returns when wsmwin_relay_stop was called or the ring broke. */
void *wsmwin_relay_up(void *relay);
/* Handles every queued h2g frame now. Returns the number handled (0: ring empty), or WSMBUS_E_IO. */
int  wsmwin_relay_down(struct wsmwin_relay *r);
/* Ends both sides: closes the helper connection and wakes the up thread. */
void wsmwin_relay_stop(struct wsmwin_relay *r);

#ifdef __cplusplus
}
#endif
#endif /* WSM_WINBUS_CORE_H */
