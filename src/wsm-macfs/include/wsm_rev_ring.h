/*
 * wsm_rev_ring.h - the reverse channel's shared-memory primitives (layout and rules: src/wsm-fs-kext/wsm_fs_proto.h,
 * "REVERSE CHANNEL"). Plain C, header-only, no allocation, no OS calls: used by the Mac daemon (C, clang), the Windows
 * client (C++, MSVC or clang) and the portable tests (Linux). Every function works on a `base` pointer to the start of
 * the reverse region and never trusts a value the other side wrote without range checks.
 *
 * Roles: "host" functions are called by the Windows client, "guest" functions by the Mac daemon. Each ring has exactly
 * one producer and one consumer thread *at a time*; callers serialise their own threads (a mutex per ring end).
 */
#ifndef WSM_REV_RING_H
#define WSM_REV_RING_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "wsm_fs_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- atomics shim (x86-64 and arm64; acquire/release + full fence) ------------------------------------------------ */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static __inline uint32_t wsmr_ld32(const volatile uint32_t *p) { uint32_t v = *p; _ReadWriteBarrier(); return v; }
static __inline uint64_t wsmr_ld64(const volatile uint64_t *p) { uint64_t v = *p; _ReadWriteBarrier(); return v; }
static __inline void wsmr_st32(volatile uint32_t *p, uint32_t v) { _ReadWriteBarrier(); *p = v; }
static __inline void wsmr_st64(volatile uint64_t *p, uint64_t v) { _ReadWriteBarrier(); *p = v; }
static __inline void wsmr_fence(void) { _ReadWriteBarrier(); _mm_mfence(); _ReadWriteBarrier(); }
static __inline uint32_t wsmr_cas32(volatile uint32_t *p, uint32_t expect, uint32_t desired)
{ return (uint32_t)_InterlockedCompareExchange((volatile long *)p, (long)desired, (long)expect); }
#else
static inline uint32_t wsmr_ld32(const volatile uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline uint64_t wsmr_ld64(const volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void wsmr_st32(volatile uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void wsmr_st64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void wsmr_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline uint32_t wsmr_cas32(volatile uint32_t *p, uint32_t expect, uint32_t desired)
{ __atomic_compare_exchange_n(p, &expect, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); return expect; }
#endif

/* ---- accessors ------------------------------------------------------------------------------------------------------ */
static inline struct wsmfs_rev_hdr *wsmr_hdr(void *base) { return (struct wsmfs_rev_hdr *)((uint8_t *)base + WSMFS_REV_HDR_OFF); }
static inline struct wsmfs_rev_ring *wsmr_sq(void *base) { return (struct wsmfs_rev_ring *)((uint8_t *)base + WSMFS_REV_SQ_OFF); }
static inline struct wsmfs_rev_ring *wsmr_cq(void *base) { return (struct wsmfs_rev_ring *)((uint8_t *)base + WSMFS_REV_CQ_OFF); }
static inline struct wsmfs_rev_evring *wsmr_evr(void *base) { return (struct wsmfs_rev_evring *)((uint8_t *)base + WSMFS_REV_EVH_OFF); }
static inline struct wsmfs_rev_event *wsmr_ev(void *base, uint32_t i)
{ return (struct wsmfs_rev_event *)((uint8_t *)base + WSMFS_REV_EV_OFF) + (i % WSMFS_REV_EV_ENTRIES); }
static inline uint8_t *wsmr_slot(void *base, uint32_t i) { return (uint8_t *)base + WSMFS_REV_SLOT_BASE + (size_t)i * WSMFS_REV_SLOT_SIZE; }
static inline struct wsmfs_rev_slot_hdr *wsmr_slot_hdr(void *base, uint32_t i) { return (struct wsmfs_rev_slot_hdr *)wsmr_slot(base, i); }
static inline uint8_t *wsmr_slot_req(void *base, uint32_t i) { return wsmr_slot(base, i) + WSMFS_REV_REQ_OFF; }
static inline uint8_t *wsmr_slot_rsp(void *base, uint32_t i) { return wsmr_slot(base, i) + WSMFS_REV_RSP_OFF; }

/* ---- device: (re)initialise the geometry. Called by QEMU at creation and reset, and by tests. ---------------------
 * full = 1: zero everything (new region). full = 0 (device reset, guest rebooted): keep the host fields and the host's
 * rings, clear the guest fields and bump dev_epoch, so an attached host notices and resets the session. */
static inline void wsmr_device_init(void *base, int full, uint32_t qemu_pid)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t dev_epoch = full ? 0 : wsmr_ld32(&h->dev_epoch);
    if (full) memset(base, 0, WSMFS_REV_SLOT_BASE);   /* header, rings and events; slot payloads need no clearing */
    h->magic = WSMFS_REV_MAGIC;
    h->version = WSMFS_REV_VERSION;
    h->region_size = WSMFS_REV_SIZE;
    h->nslots = WSMFS_REV_NSLOTS;
    h->slot_size = WSMFS_REV_SLOT_SIZE;
    h->slot_base = WSMFS_REV_SLOT_BASE;
    h->ring_entries = WSMFS_REV_RING_ENTRIES;
    h->ev_entries = WSMFS_REV_EV_ENTRIES;
    h->qemu_pid = qemu_pid;
    wsmr_st32(&h->guest_sleeping, 0);
    wsmr_st32(&h->guest_status, 0);
    wsmr_st64(&h->guest_heartbeat, 0);
    wsmr_st32(&h->guest_ack, 0);
    wsmr_st32(&h->guest_epoch, 0);
    h->guest_msg[0] = 0;
    h->guest_info[0] = 0;
    wsmr_fence();
    wsmr_st32(&h->dev_epoch, dev_epoch + 1);
}

/* 0 if the geometry matches this build; otherwise a short reason. */
static inline const char *wsmr_check_geometry(void *base, size_t mapped)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    if (mapped < WSMFS_REV_SIZE) return "mapping smaller than the reverse region";
    if (h->magic != WSMFS_REV_MAGIC) return "no reverse channel (bad magic)";
    if (h->version != WSMFS_REV_VERSION) return "unsupported reverse channel version";
    if (h->region_size != WSMFS_REV_SIZE || h->nslots != WSMFS_REV_NSLOTS || h->slot_size != WSMFS_REV_SLOT_SIZE ||
        h->slot_base != WSMFS_REV_SLOT_BASE || h->ring_entries != WSMFS_REV_RING_ENTRIES || h->ev_entries != WSMFS_REV_EV_ENTRIES)
        return "reverse channel geometry differs from this build";
    return 0;
}

/* ---- slot-reference rings (SQ: host produces; CQ: guest produces) ------------------------------------------------- */
/* Producer. Returns 0, or -1 if the ring is full (cannot happen while every slot is referenced at most once). */
static inline int wsmr_ring_push(struct wsmfs_rev_ring *r, uint64_t entry)
{
    uint32_t head = r->head;                    /* own index: plain read */
    uint32_t tail = wsmr_ld32(&r->tail);
    if (head - tail >= WSMFS_REV_RING_ENTRIES) return -1;
    r->entries[head % WSMFS_REV_RING_ENTRIES] = entry;
    wsmr_st32(&r->head, head + 1);
    return 0;
}
/* Consumer. Returns 1 and the entry, 0 if empty, -1 if the producer's index is impossible (corrupt: caller resets). */
static inline int wsmr_ring_pop(struct wsmfs_rev_ring *r, uint64_t *entry)
{
    uint32_t tail = r->tail;
    uint32_t head = wsmr_ld32(&r->head);
    if (head == tail) return 0;
    if (head - tail > WSMFS_REV_RING_ENTRIES) return -1;
    *entry = wsmr_ld64(&r->entries[tail % WSMFS_REV_RING_ENTRIES]);
    wsmr_st32(&r->tail, tail + 1);
    return 1;
}
static inline int wsmr_ring_empty(struct wsmfs_rev_ring *r) { return wsmr_ld32(&r->head) == wsmr_ld32(&r->tail); }

/* ---- change events (guest produces, host consumes) --------------------------------------------------------------- */
/* Returns 0, or -1 if the ring was full: then overflow is set and the event is dropped (the host drops all caches). */
static inline int wsmr_ev_push(void *base, uint32_t kind, const char *path, size_t len, uint32_t fse_flags)
{
    struct wsmfs_rev_evring *r = wsmr_evr(base);
    uint32_t head = r->head, tail = wsmr_ld32(&r->tail);
    struct wsmfs_rev_event *e;
    if (head - tail >= WSMFS_REV_EV_ENTRIES || len > WSMFS_REV_EV_PATH_MAX) {
        wsmr_st32(&r->overflow, 1);
        return -1;
    }
    e = wsmr_ev(base, head);
    e->kind = kind;
    e->path_len = (uint32_t)len;
    e->fse_flags = fse_flags;
    e->pad = 0;
    if (len) memcpy(e->path, path, len);
    wsmr_st32(&r->head, head + 1);
    return 0;
}
/* Consumer: *overflow is set (and cleared in shared memory) when events were lost. Returns 1 with a copy of the next
 * event, 0 if none, -1 if the indices are corrupt (caller: drop all caches and resync tail = head). */
static inline int wsmr_ev_pop(void *base, struct wsmfs_rev_event *out, int *overflow)
{
    struct wsmfs_rev_evring *r = wsmr_evr(base);
    uint32_t tail = r->tail, head;
    if (wsmr_ld32(&r->overflow)) {
        wsmr_st32(&r->overflow, 0);
        *overflow = 1;
    }
    head = wsmr_ld32(&r->head);
    if (head == tail) return 0;
    if (head - tail > WSMFS_REV_EV_ENTRIES) {
        wsmr_st32(&r->tail, head);
        *overflow = 1;
        return -1;
    }
    memcpy(out, wsmr_ev(base, tail), sizeof(*out));
    if (out->path_len > WSMFS_REV_EV_PATH_MAX) { out->path_len = 0; out->kind = WSMFS_REV_EV_ALL; }
    wsmr_st32(&r->tail, tail + 1);
    return 1;
}

/* ---- session (see "Session" in wsm_fs_proto.h) -------------------------------------------------------------------- */
static inline int wsmr_session_valid(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t ready = wsmr_ld32(&h->ready);
    uint32_t he = wsmr_ld32(&h->host_epoch), ha = wsmr_ld32(&h->host_ack);
    uint32_t ge = wsmr_ld32(&h->guest_epoch), ga = wsmr_ld32(&h->guest_ack);
    return ready == 1 && he != 0 && ge != 0 && ha == ge && ga == he;
}

/* Host: start a new session epoch (attach, or after it noticed a guest restart). Clears ready first. */
static inline uint32_t wsmr_host_begin_reset(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t e = wsmr_ld32(&h->host_epoch) + 1;
    if (e == 0) e = 1;
    wsmr_st32(&h->ready, 0);
    wsmr_fence();
    wsmr_st32(&h->host_epoch, e);
    wsmr_fence();
    return e;
}
/* Host: may the rings be reset now? (guest quiescent for our epoch, or no guest at all) */
static inline int wsmr_host_may_reset(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t ge = wsmr_ld32(&h->guest_epoch);
    return ge == 0 || wsmr_ld32(&h->guest_ack) == wsmr_ld32(&h->host_epoch);
}
/* Host: reset rings and slots, then publish ready. Only after wsmr_host_may_reset() returned true (ready is 0). */
static inline void wsmr_host_reset(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    struct wsmfs_rev_ring *sq = wsmr_sq(base), *cq = wsmr_cq(base);
    struct wsmfs_rev_evring *ev = wsmr_evr(base);
    uint32_t i, ge;
    wsmr_st32(&sq->head, 0); wsmr_st32(&sq->tail, 0);
    wsmr_st32(&cq->head, 0); wsmr_st32(&cq->tail, 0);
    wsmr_st32(&ev->head, 0); wsmr_st32(&ev->tail, 0);
    wsmr_st32(&ev->overflow, 0);
    for (i = 0; i < WSMFS_REV_NSLOTS; i++) {
        struct wsmfs_rev_slot_hdr *s = wsmr_slot_hdr(base, i);
        s->state = WSMFS_REV_FREE;
        s->rsp_len = 0;
    }
    wsmr_st32(&h->host_sleeping, 0);
    wsmr_fence();
    ge = wsmr_ld32(&h->guest_epoch);
    wsmr_st32(&h->host_ack, ge);
    wsmr_fence();
    wsmr_st32(&h->ready, 1);
}
/* Host: does the session need a reset? (guest restarted since the last reset). The caller tracks dev_epoch itself. */
static inline int wsmr_host_guest_changed(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    return wsmr_ld32(&h->guest_epoch) != wsmr_ld32(&h->host_ack);
}

/* Guest: announce a (re)start. new_epoch must be random-ish; it is forced != old and != 0. Returns the epoch used. */
static inline uint32_t wsmr_guest_start(void *base, uint32_t new_epoch)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    uint32_t old = wsmr_ld32(&h->guest_epoch);
    if (new_epoch == 0 || new_epoch == old) new_epoch = old + 0x9E3779B9u;
    if (new_epoch == 0) new_epoch = 1;
    wsmr_st32(&h->guest_sleeping, 0);
    wsmr_st32(&h->guest_epoch, new_epoch);
    wsmr_fence();
    wsmr_st32(&h->guest_ack, wsmr_ld32(&h->host_epoch));    /* a fresh process touches nothing yet: quiescent */
    wsmr_fence();
    return new_epoch;
}
/* Guest: the host started a new epoch that we have not acknowledged. The caller must quiesce its workers first. */
static inline int wsmr_guest_must_ack(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    return wsmr_ld32(&h->host_epoch) != wsmr_ld32(&h->guest_ack);
}
static inline void wsmr_guest_ack(void *base)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    wsmr_fence();
    wsmr_st32(&h->guest_ack, wsmr_ld32(&h->host_epoch));
    wsmr_fence();
}

/* ---- guest request intake / completion ---------------------------------------------------------------------------- */
/* Guest: take the next valid request. Returns 1 (slot, seq set; state is now BUSY), 0 (empty), -1 (corrupt ring). Stale
 * or bogus entries are skipped and counted in *bad. */
static inline int wsmr_guest_take(void *base, uint32_t *slot, uint32_t *seq, uint32_t *bad)
{
    uint64_t e;
    int r;
    while ((r = wsmr_ring_pop(wsmr_sq(base), &e)) == 1) {
        uint32_t s = WSMFS_REV_ENTRY_SLOT(e), q = WSMFS_REV_ENTRY_SEQ(e);
        struct wsmfs_rev_slot_hdr *sh;
        if (s >= WSMFS_REV_NSLOTS) { if (bad) (*bad)++; continue; }
        sh = wsmr_slot_hdr(base, s);
        if (sh->seq != q || wsmr_cas32(&sh->state, WSMFS_REV_SUBMITTED, WSMFS_REV_BUSY) != WSMFS_REV_SUBMITTED) {
            if (bad) (*bad)++;
            continue;
        }
        *slot = s;
        *seq = q;
        return 1;
    }
    return r;
}
/* Guest: publish a reply that is already in the slot's reply area. Returns 1 if the host should be woken (it sleeps). */
static inline int wsmr_guest_complete(void *base, uint32_t slot, uint32_t seq, uint32_t rsp_len)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    struct wsmfs_rev_slot_hdr *sh = wsmr_slot_hdr(base, slot);
    sh->rsp_len = rsp_len;
    wsmr_st32(&sh->state, WSMFS_REV_DONE);
    if (wsmr_ring_push(wsmr_cq(base), WSMFS_REV_ENTRY(slot, seq)) != 0) return 0;   /* impossible by construction */
    wsmr_fence();
    return wsmr_ld32(&h->host_sleeping) != 0;
}

/* ---- host submission / reaping ------------------------------------------------------------------------------------ */
/* Host: publish a request that is already in the slot (req_len, rsp_cap, tag set by the caller). Returns 1 if the guest
 * sleeps and must be woken. */
static inline int wsmr_host_submit(void *base, uint32_t slot, uint32_t seq)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(base);
    struct wsmfs_rev_slot_hdr *sh = wsmr_slot_hdr(base, slot);
    sh->seq = seq;
    sh->rsp_len = 0;
    wsmr_st32(&sh->state, WSMFS_REV_SUBMITTED);
    if (wsmr_ring_push(wsmr_sq(base), WSMFS_REV_ENTRY(slot, seq)) != 0) return 0;
    wsmr_fence();
    return wsmr_ld32(&h->guest_sleeping) != 0;
}

/* Either side: the "sleeping" handshake. Set the flag, fence, and tell the caller whether it may really block now. */
static inline int wsmr_prepare_sleep(volatile uint32_t *sleeping_flag, struct wsmfs_rev_ring *watched)
{
    wsmr_st32(sleeping_flag, 1);
    wsmr_fence();
    if (watched && !wsmr_ring_empty(watched)) { wsmr_st32(sleeping_flag, 0); return 0; }
    return 1;
}

#ifdef __cplusplus
}
#endif
#endif /* WSM_REV_RING_H */
