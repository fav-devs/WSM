/*
 * wsmfs_chan.h - transport ("channel") between the VFS code and a wsm-fs-pci device (or the in-memory fake).
 *
 * A channel owns N slots in shared memory laid out as in wsm_fs_proto.h. The VFS side allocates a slot, writes a
 * complete FUSE request into its request area, submits it, waits (short spin, then sleep woken by the completion
 * interrupt or a 10 ms re-check), reads the reply straight out of the slot's response area, and puts the slot back.
 *
 * Lifetime: a channel is reference counted. The device holds one reference while attached, each mount holds one.
 * When the device goes away (wsmfs_chan_kill) every new or waiting call fails with ENXIO, but the shared-memory
 * mappings stay valid until the last reference is dropped (ops->destroy), so a mount can never touch unmapped memory.
 *
 * All functions may block (they take a lck_mtx) unless noted; none may be called from interrupt context except
 * wsmfs_chan_complete(), which must be called from a thread (e.g. an IOWorkLoop action), never a primary filter.
 */
#ifndef WSMFS_CHAN_H
#define WSMFS_CHAN_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wsmfs_chan;
struct wsmfs_slot;

struct wsmfs_chan_ops {
	void     (*kick)(void *ctx);                 /* tell the host to scan slots (doorbell); may be a no-op with HOST_POLL */
	uint64_t (*read_epoch)(void *ctx);           /* EPOCH register, or 0 */
	void     (*set_host_poll)(void *ctx, int on);/* rewrite CTRL; may be NULL */
	void     (*destroy)(void *ctx);              /* last reference gone: unmap and free device-side state */
};

struct wsmfs_iov {
	const void *base;
	size_t      len;
};

/* wsmfs_slot_get flags */
#define WSMFS_SLOT_NOWAIT 0x1   /* fail with EAGAIN instead of waiting for a free slot */

/* Creation / registration (device side). slot_base[i] is the kernel VA of slot i (hdr at +0, req at +REQ_OFF,
 * rsp at +RSP_OFF). The channel takes ownership of `ctx` lifetime via ops->destroy. */
int  wsmfs_chan_create(uint32_t nslots, uint8_t *const *slot_base, const struct wsmfs_chan_ops *ops, void *ctx,
                       const char *name, struct wsmfs_chan **out);
void wsmfs_chan_publish(struct wsmfs_chan *ch);   /* make it the default device for mounts (takes a reference) */
void wsmfs_chan_kill(struct wsmfs_chan *ch);      /* device gone: unpublish, fail everything with ENXIO */
void wsmfs_chan_complete(struct wsmfs_chan *ch);
int  wsmfs_chan_irq_filter(struct wsmfs_chan *ch); /* PRIMARY interrupt context: wake DONE waiters; !=0: run complete() */  /* completion interrupt (thread context): wake waiters, reap */
void wsmfs_chan_ref(struct wsmfs_chan *ch);
void wsmfs_chan_unref(struct wsmfs_chan *ch);

/* Consumers (VFS). Returns a referenced channel or ENODEV. */
int  wsmfs_chan_get_default(struct wsmfs_chan **out);
#if WSMFS_SELFTEST
int  wsmfs_chan_get_fake(struct wsmfs_chan **out);
#endif
uint32_t wsmfs_chan_generation(struct wsmfs_chan *ch);  /* bumps when the host EPOCH changes */
int  wsmfs_chan_is_dead(struct wsmfs_chan *ch);

/* Invalidation ring (wsm_fs_proto.h, host -> guest). The device side sets the ring; mounts subscribe; anyone calls
 * drain (cheap when empty: two loads, no VM exit). Callbacks run in the draining thread, serialized, with no
 * transport or VFS lock held by the drainer; e == NULL means "drop everything" (ALL or overflow). */
struct wsmfs_notify;
typedef void (*wsmfs_notify_cb)(void *arg, const struct wsmfs_notify *e);
void wsmfs_chan_set_ring(struct wsmfs_chan *ch, void *ring);
int  wsmfs_chan_has_ring(struct wsmfs_chan *ch);
int  wsmfs_chan_notify_subscribe(struct wsmfs_chan *ch, wsmfs_notify_cb cb, void *arg);
void wsmfs_chan_notify_unsubscribe(struct wsmfs_chan *ch, wsmfs_notify_cb cb, void *arg);
void wsmfs_chan_notify_drain(struct wsmfs_chan *ch);

/* Slot API */
int   wsmfs_slot_get(struct wsmfs_chan *ch, int flags, struct wsmfs_slot **out);
void *wsmfs_slot_req(struct wsmfs_slot *s, size_t *cap);
int   wsmfs_slot_submit(struct wsmfs_slot *s, size_t req_len, size_t rsp_cap, uint64_t tag);
int   wsmfs_slot_done(struct wsmfs_slot *s);   /* non-blocking: 1 if the reply is there (or the slot failed) */
int   wsmfs_slot_wait(struct wsmfs_slot *s, const uint8_t **rsp, size_t *rsp_len);  /* 0 / EIO (timeout) / ENXIO */
void  wsmfs_slot_put(struct wsmfs_slot *s);    /* in flight -> orphaned (freed when the host completes it) */

/* Convenience: gather `niov` parts into one request, wait, copy up to rsp_cap reply bytes into rsp. */
int   wsmfs_call(struct wsmfs_chan *ch, const struct wsmfs_iov *iov, int niov, void *rsp, size_t rsp_cap,
                 size_t *rsp_len);
/* Fire and forget (FORGET / BATCH_FORGET / RELEASE from reclaim): never waits for the reply. */
int   wsmfs_call_nowait(struct wsmfs_chan *ch, const struct wsmfs_iov *iov, int niov, int slot_flags);

/* Tunables (sysctl vfs.wsmfs.*) */
extern int      wsmfs_spin_us;      /* spin before sleeping, microseconds */
extern int      wsmfs_timeout_s;    /* per-request timeout -> EIO */
extern int      wsmfs_host_poll;    /* CTRL.HOST_POLL on the default device */
extern int      wsmfs_debug;        /* verbose logging */

/* Statistics */
struct wsmfs_chan_stats {
	uint64_t submits, spin_hits, sleeps, wakeups, irqs, timeouts, orphans, reaped, epoch_changes, slot_waits;
	uint64_t lat_n, lat_sleep_ns, lat_irq_n, lat_to_irq_ns, lat_irq_wake_ns;
	uint64_t notify_entries, notify_all, notify_bad;
};
extern struct wsmfs_chan_stats wsmfs_stats;

/* Internal glue */
uint64_t wsmfs_now_ns(void);
int      wsmfs_chan_globals_init(void);
void     wsmfs_chan_globals_fini(void);

#define WSMFS_LOG(fmt, ...) printf("WsmFsClient: " fmt "\n", ##__VA_ARGS__)
#define WSMFS_DBG(fmt, ...) do { if (wsmfs_debug) printf("WsmFsClient: " fmt "\n", ##__VA_ARGS__); } while (0)

#ifdef __cplusplus
}
#endif
#endif /* WSMFS_CHAN_H */
