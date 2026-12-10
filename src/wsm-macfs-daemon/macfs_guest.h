/*
 * macfs_guest.h - the GUEST end of the reverse channel (wsm_fs_proto.h "REVERSE CHANNEL"): takes requests from the
 * shared ring, runs them on worker threads through macfs_server, posts replies, keeps the session rules (quiesce before
 * acknowledging a new host epoch), heartbeats, and posts change events. Portable C + pthreads: the macOS daemon plugs in
 * the kext's user client (wait for the interrupt, ring the doorbell); the Linux tests plug in condition variables.
 */
#ifndef MACFS_GUEST_H
#define MACFS_GUEST_H
#include <stddef.h>
#include <stdint.h>
#include "macfs_server.h"

#ifdef __cplusplus
extern "C" {
#endif

struct macfs_guest_ops {
    void *ctx;
    /* Block until the host signals (interrupt) or timeout_ms passed. Spurious returns are fine. */
    void (*wait)(void *ctx, uint32_t timeout_ms);
    /* Guest -> host doorbell (RDOORBELL), used only when the host said it sleeps. */
    void (*kick)(void *ctx);
    /* Called once on each worker thread before it serves anything (the daemon switches the thread to the Mac user's
     * uid/gid there). Non-zero: the worker exits and the guest reports the failure. May be NULL. */
    int  (*worker_init)(void *ctx);
};

struct macfs_guest_opts {
    int      workers;          /* default 8 */
    uint32_t spin_us;          /* poll the ring this long after activity before sleeping (default 200) */
    uint32_t epoch_seed;       /* random value for the guest epoch (0: derived from time and pid) */
};

struct macfs_guest_stats {
    uint64_t requests, replies, dropped_stale, bad_entries, sleeps, kicks, events, event_drops, acks, sessions;
};

struct macfs_guest;

int  macfs_guest_start(void *base, size_t size, struct macfs_server *srv, const struct macfs_guest_ops *ops,
                       const struct macfs_guest_opts *opts, struct macfs_guest **out);
/* Stops serving: quiesces the workers and joins all threads. The guest fields stay as they are (a new daemon instance
 * announces itself with a new epoch). */
void macfs_guest_stop(struct macfs_guest *g);
/* Replaces the server (new exports); not concurrently with macfs_guest_stop. Quiesce, swap, announce a new guest epoch so the host starts a new session (its
 * nodeids belong to the old server). The old server is returned for the caller to destroy. */
struct macfs_server *macfs_guest_replace_server(struct macfs_guest *g, struct macfs_server *srv);

/* Change feed. kind = WSMFS_REV_EV_*; path in the client's namespace. Thread-safe. 0, or -1 (dropped: overflow set). */
int  macfs_guest_post_event(struct macfs_guest *g, uint32_t kind, const char *path, size_t len, uint32_t fse_flags);

/* Status shown on Windows (guest_status bits WSMFS_REV_GS_*, guest_msg, guest_info). msg/info may be NULL (unchanged). */
void macfs_guest_set_status(struct macfs_guest *g, uint32_t status, const char *msg, const char *info);
/* Copies the host's configuration text if config_gen differs from *gen; returns 1 (copied, *gen updated) or 0. */
int  macfs_guest_take_config(struct macfs_guest *g, uint32_t *gen, char *buf, size_t cap);
void macfs_guest_ack_config(struct macfs_guest *g, uint32_t gen);
int  macfs_guest_session_valid(struct macfs_guest *g);
void macfs_guest_stats(struct macfs_guest *g, struct macfs_guest_stats *out);

#ifdef __cplusplus
}
#endif
#endif
