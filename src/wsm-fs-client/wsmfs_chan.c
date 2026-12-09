/*
 * wsmfs_chan.c - slot allocator and submit/complete logic for the wsm-fs-pci shared-memory transport.
 *
 * Protocol (wsm_fs_proto.h, "Ordering rule"):
 *   guest: write request bytes, req_len, rsp_cap, tag; store-release state = SUBMITTED; then (unless HOST_POLL) DOORBELL.
 *   host : SUBMITTED -> BUSY -> (response, rsp_len) -> store-release DONE -> interrupt (if CTRL.IRQ_ON_COMPLETE).
 *   guest: load-acquire DONE, read the response, store-release FREE.
 *
 * Guest-side slot states (struct wsmfs_slot.gstate), all protected by ch->mtx:
 *   GS_FREE     on the free list, hdr->state == FREE
 *   GS_OWNED    handed to a caller, not submitted yet (caller writes the request area)
 *   GS_INFLIGHT submitted; the host owns hdr/req/rsp until hdr->state == DONE
 *   GS_DONE     reply observed by the caller; caller still reads the response area
 *   GS_ORPHAN   caller gave up (timeout, ENXIO, fire-and-forget, discarded read-ahead) while the host still owns the
 *               slot; it returns to the free list only once the host marks it DONE (wsmfs_chan_reap_locked). A stuck
 *               host therefore leaks slots, never memory the host may still write.
 *
 * Locking: ch->mtx is a leaf lock (no calls out while held except wakeup/msleep). Never taken in interrupt context.
 */
#include "wsmfs_kern.h"

#include <sys/sysctl.h>

/* ---------------------------------------------------------------------------------------------------------------- */
/* tunables + stats                                                                                                   */

int wsmfs_spin_us = 300;
int wsmfs_timeout_s = 30;
int wsmfs_host_poll = 1;
int wsmfs_debug = 0;
struct wsmfs_chan_stats wsmfs_stats;

OSMallocTag wsmfs_tag = NULL;
lck_grp_t  *wsmfs_lck_grp = NULL;

static lck_mtx_t          *g_chan_mtx = NULL;      /* protects g_default_chan */
static struct wsmfs_chan  *g_default_chan = NULL;
static mach_timebase_info_data_t g_tb;

enum { GS_FREE = 0, GS_OWNED, GS_INFLIGHT, GS_DONE, GS_ORPHAN };

struct wsmfs_slot {
	struct wsmfs_chan              *ch;
	uint32_t                        idx;
	int                             gstate;
	int                             waiting;      /* a thread sleeps on this slot */
	int                             failed;       /* errno when the wait ended without a reply */
	struct wsmfs_slot_hdr volatile *hdr;
	uint8_t                        *req;
	uint8_t                        *rsp;
	uint32_t                        rsp_cap;
	uint64_t                        submit_ns;
	struct wsmfs_slot              *next_free;
};

struct wsmfs_chan {
	lck_mtx_t                *mtx;
	volatile int32_t          refs;
	int                       dead;
	uint32_t                  nslots;
	struct wsmfs_slot         slots[WSMFS_NSLOTS];
	struct wsmfs_slot        *free_list;
	uint32_t                  nfree;
	uint32_t                  norphans;
	uint32_t                  free_waiters;
	struct wsmfs_chan_ops     ops;
	void                     *ctx;
	uint64_t                  epoch;
	volatile uint64_t         epoch_checked_ns;
	volatile uint32_t         generation;
	char                      name[32];
};

uint64_t
wsmfs_now_ns(void)
{
	uint64_t t = mach_absolute_time();
	if (g_tb.denom == 0 || (g_tb.numer == 1 && g_tb.denom == 1)) {
		return t;
	}
	return t * g_tb.numer / g_tb.denom;
}

static inline uint32_t
hdr_state(struct wsmfs_slot *s)
{
	return __atomic_load_n(&s->hdr->state, __ATOMIC_ACQUIRE);
}

static inline void
hdr_set_state(struct wsmfs_slot *s, uint32_t st)
{
	__asm__ __volatile__("sfence" ::: "memory");   /* drain write-combining buffers if BAR1 is WC-mapped */
	__atomic_store_n(&s->hdr->state, st, __ATOMIC_RELEASE);
}

static inline void
cpu_pause(void)
{
	__asm__ __volatile__("pause" ::: "memory");
}

static void
ts_from_ms(struct timespec *ts, int ms)
{
	ts->tv_sec = ms / 1000;
	ts->tv_nsec = (long)(ms % 1000) * 1000000L;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* channel lifetime                                                                                                   */

int
wsmfs_chan_create(uint32_t nslots, uint8_t *const *slot_base, const struct wsmfs_chan_ops *ops, void *ctx,
    const char *name, struct wsmfs_chan **out)
{
	struct wsmfs_chan *ch;
	uint32_t i;

	*out = NULL;
	if (nslots == 0 || nslots > WSMFS_NSLOTS || ops == NULL || ops->kick == NULL) {
		return EINVAL;
	}
	ch = (struct wsmfs_chan *)wsmfs_zalloc(sizeof(*ch));
	if (ch == NULL) {
		return ENOMEM;
	}
	ch->mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	if (ch->mtx == NULL) {
		wsmfs_free(ch, sizeof(*ch));
		return ENOMEM;
	}
	ch->refs = 1;
	ch->nslots = nslots;
	ch->ops = *ops;
	ch->ctx = ctx;
	(void)strlcpy(ch->name, name ? name : "?", sizeof(ch->name));
	for (i = nslots; i-- > 0;) {
		struct wsmfs_slot *s = &ch->slots[i];
		s->ch = ch;
		s->idx = i;
		s->gstate = GS_FREE;
		s->hdr = (struct wsmfs_slot_hdr volatile *)slot_base[i];
		s->req = slot_base[i] + WSMFS_REQ_OFF;
		s->rsp = slot_base[i] + WSMFS_RSP_OFF;
		s->hdr->req_len = 0;
		s->hdr->rsp_cap = 0;
		s->hdr->rsp_len = 0;
		s->hdr->tag = 0;
		s->hdr->flags = 0;
		hdr_set_state(s, WSMFS_SLOT_FREE);
		s->next_free = ch->free_list;
		ch->free_list = s;
		ch->nfree++;
	}
	ch->epoch = ops->read_epoch ? ops->read_epoch(ctx) : 0;
	ch->epoch_checked_ns = wsmfs_now_ns();
	*out = ch;
	return 0;
}

void
wsmfs_chan_ref(struct wsmfs_chan *ch)
{
	(void)__atomic_add_fetch(&ch->refs, 1, __ATOMIC_ACQ_REL);
}

void
wsmfs_chan_unref(struct wsmfs_chan *ch)
{
	if (ch == NULL) {
		return;
	}
	if (__atomic_sub_fetch(&ch->refs, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	/* Last reference: nobody can be inside a slot call (every caller holds a reference). */
	if (ch->ops.destroy != NULL) {
		ch->ops.destroy(ch->ctx);
	}
	lck_mtx_free(ch->mtx, wsmfs_lck_grp);
	wsmfs_free(ch, sizeof(*ch));
}

void
wsmfs_chan_publish(struct wsmfs_chan *ch)
{
	struct wsmfs_chan *old;

	wsmfs_chan_ref(ch);
	lck_mtx_lock(g_chan_mtx);
	old = g_default_chan;
	g_default_chan = ch;
	lck_mtx_unlock(g_chan_mtx);
	if (old != NULL) {
		WSMFS_LOG("a second wsm-fs-pci device replaces %s as the default", old->name);
		wsmfs_chan_unref(old);
	}
}

void
wsmfs_chan_kill(struct wsmfs_chan *ch)
{
	int was_default = 0;
	uint32_t i;

	lck_mtx_lock(g_chan_mtx);
	if (g_default_chan == ch) {
		g_default_chan = NULL;
		was_default = 1;
	}
	lck_mtx_unlock(g_chan_mtx);

	lck_mtx_lock(ch->mtx);
	ch->dead = 1;
	for (i = 0; i < ch->nslots; i++) {
		wakeup(&ch->slots[i]);
	}
	wakeup(&ch->free_list);
	lck_mtx_unlock(ch->mtx);

	if (was_default) {
		wsmfs_chan_unref(ch);
	}
}

int
wsmfs_chan_get_default(struct wsmfs_chan **out)
{
	lck_mtx_lock(g_chan_mtx);
	*out = g_default_chan;
	if (*out != NULL) {
		wsmfs_chan_ref(*out);
	}
	lck_mtx_unlock(g_chan_mtx);
	return *out ? 0 : ENODEV;
}

uint32_t
wsmfs_chan_generation(struct wsmfs_chan *ch)
{
	return __atomic_load_n(&ch->generation, __ATOMIC_ACQUIRE);
}

int
wsmfs_chan_is_dead(struct wsmfs_chan *ch)
{
	return __atomic_load_n(&ch->dead, __ATOMIC_ACQUIRE);
}

/* Read EPOCH (one MMIO exit) at most once per second unless forced. */
static void
chan_check_epoch(struct wsmfs_chan *ch, int force)
{
	uint64_t now = wsmfs_now_ns(), e;

	if (ch->ops.read_epoch == NULL) {
		return;
	}
	if (!force && now - ch->epoch_checked_ns < 1000000000ULL) {
		return;
	}
	ch->epoch_checked_ns = now;
	e = ch->ops.read_epoch(ch->ctx);
	lck_mtx_lock(ch->mtx);
	if (e != ch->epoch) {
		WSMFS_LOG("%s: host EPOCH changed %llu -> %llu: host backend restarted; mounts become stale",
		    ch->name, (unsigned long long)ch->epoch, (unsigned long long)e);
		ch->epoch = e;
		__atomic_add_fetch(&ch->generation, 1, __ATOMIC_ACQ_REL);
		wsmfs_stats.epoch_changes++;
	}
	lck_mtx_unlock(ch->mtx);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* slot allocator                                                                                                     */

static void
slot_free_locked(struct wsmfs_chan *ch, struct wsmfs_slot *s)
{
	hdr_set_state(s, WSMFS_SLOT_FREE);
	s->gstate = GS_FREE;
	s->failed = 0;
	s->next_free = ch->free_list;
	ch->free_list = s;
	ch->nfree++;
	if (ch->free_waiters) {
		wakeup(&ch->free_list);
	}
}

/* Orphans the host has finished with go back to the free list. Returns how many were reaped. */
static uint32_t
chan_reap_locked(struct wsmfs_chan *ch)
{
	uint32_t i, n = 0;

	if (ch->norphans == 0) {
		return 0;
	}
	for (i = 0; i < ch->nslots; i++) {
		struct wsmfs_slot *s = &ch->slots[i];
		if (s->gstate == GS_ORPHAN && hdr_state(s) == WSMFS_SLOT_DONE) {
			ch->norphans--;
			slot_free_locked(ch, s);
			wsmfs_stats.reaped++;
			n++;
		}
	}
	return n;
}

int
wsmfs_slot_get(struct wsmfs_chan *ch, int flags, struct wsmfs_slot **out)
{
	uint64_t deadline = wsmfs_now_ns() + (uint64_t)wsmfs_timeout_s * 1000000000ULL;
	struct timespec ts;
	int err = 0;

	*out = NULL;
	lck_mtx_lock(ch->mtx);
	for (;;) {
		if (ch->dead) {
			err = ENXIO;
			break;
		}
		(void)chan_reap_locked(ch);
		if (ch->free_list != NULL) {
			struct wsmfs_slot *s = ch->free_list;
			ch->free_list = s->next_free;
			ch->nfree--;
			s->next_free = NULL;
			s->gstate = GS_OWNED;
			s->failed = 0;
			*out = s;
			break;
		}
		if (flags & WSMFS_SLOT_NOWAIT) {
			err = EAGAIN;
			break;
		}
		if (wsmfs_now_ns() >= deadline) {
			WSMFS_LOG("%s: no free slot for %d s (%u orphaned): giving up", ch->name, wsmfs_timeout_s, ch->norphans);
			err = EIO;
			break;
		}
		wsmfs_stats.slot_waits++;
		ch->free_waiters++;
		ts_from_ms(&ts, 10);   /* re-check orphans even if no wakeup comes */
		(void)msleep(&ch->free_list, ch->mtx, PRIBIO, "wsmfs_slot", &ts);
		ch->free_waiters--;
	}
	lck_mtx_unlock(ch->mtx);
	return err;
}

void *
wsmfs_slot_req(struct wsmfs_slot *s, size_t *cap)
{
	if (cap != NULL) {
		*cap = WSMFS_REQ_MAX;
	}
	return s->req;
}

int
wsmfs_slot_submit(struct wsmfs_slot *s, size_t req_len, size_t rsp_cap, uint64_t tag)
{
	struct wsmfs_chan *ch = s->ch;

	if (s->gstate != GS_OWNED || req_len == 0 || req_len > WSMFS_REQ_MAX || rsp_cap > WSMFS_RSP_MAX) {
		return EINVAL;
	}
	s->hdr->req_len = (uint32_t)req_len;
	s->hdr->rsp_cap = (uint32_t)rsp_cap;
	s->hdr->rsp_len = 0;
	s->hdr->tag = tag;
	s->hdr->flags = 0;
	s->rsp_cap = (uint32_t)rsp_cap;

	lck_mtx_lock(ch->mtx);
	if (ch->dead) {
		lck_mtx_unlock(ch->mtx);
		return ENXIO;
	}
	s->gstate = GS_INFLIGHT;
	s->submit_ns = wsmfs_now_ns();
	wsmfs_stats.submits++;
	lck_mtx_unlock(ch->mtx);

	hdr_set_state(s, WSMFS_SLOT_SUBMITTED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);  /* state visible before the doorbell exit */
	ch->ops.kick(ch->ctx);
	chan_check_epoch(ch, 0);
	return 0;
}

int
wsmfs_slot_done(struct wsmfs_slot *s)
{
	return s->gstate == GS_DONE || hdr_state(s) == WSMFS_SLOT_DONE || wsmfs_chan_is_dead(s->ch);
}

int
wsmfs_slot_wait(struct wsmfs_slot *s, const uint8_t **rsp, size_t *rsp_len)
{
	struct wsmfs_chan *ch = s->ch;
	uint64_t spin_ns, t0, deadline;
	struct timespec ts;
	uint32_t len;
	int err = 0;

	*rsp = NULL;
	*rsp_len = 0;
	if (s->gstate == GS_DONE) {
		goto have_reply;
	}
	if (s->gstate != GS_INFLIGHT) {
		return s->failed ? s->failed : EINVAL;
	}

	/* (a) short spin: catches fast replies without an interrupt round trip */
	spin_ns = (uint64_t)(wsmfs_spin_us > 0 ? wsmfs_spin_us : 0) * 1000ULL;
	t0 = wsmfs_now_ns();
	while (hdr_state(s) != WSMFS_SLOT_DONE && wsmfs_now_ns() - t0 < spin_ns) {
		cpu_pause();
	}

	/* (b) sleep, woken by wsmfs_chan_complete() (interrupt) or the 10 ms re-check.
	 * IRQ_IF_WANTED handshake (wsm_fs_proto.h): announce that we may sleep, full barrier, then re-check below under the lock. */
	if (hdr_state(s) != WSMFS_SLOT_DONE) {
		s->hdr->flags |= WSMFS_SLOT_F_WANT_IRQ;
		__sync_synchronize();
	}
	deadline = s->submit_ns + (uint64_t)wsmfs_timeout_s * 1000000000ULL;
	lck_mtx_lock(ch->mtx);
	if (hdr_state(s) == WSMFS_SLOT_DONE) {
		wsmfs_stats.spin_hits++;
	} else {
		wsmfs_stats.sleeps++;
	}
	while (hdr_state(s) != WSMFS_SLOT_DONE) {
		if (ch->dead) {
			err = ENXIO;
			break;
		}
		if (wsmfs_now_ns() >= deadline) {
			err = EIO;
			break;
		}
		s->waiting = 1;
		ts_from_ms(&ts, 10);
		(void)msleep(s, ch->mtx, PRIBIO, "wsmfs_req", &ts);
		s->waiting = 0;
	}
	if (err == 0) {
		s->gstate = GS_DONE;
	} else {
		s->failed = err;
		if (err == EIO) {
			wsmfs_stats.timeouts++;
		}
	}
	lck_mtx_unlock(ch->mtx);

	if (err == EIO) {
		WSMFS_LOG("%s: slot %u request (tag %llu) timed out after %d s -> EIO", ch->name, s->idx,
		    (unsigned long long)s->hdr->tag, wsmfs_timeout_s);
		chan_check_epoch(ch, 1);
	}
	if (err != 0) {
		return err;
	}

have_reply:
	len = s->hdr->rsp_len;
	if (len > s->rsp_cap || len > WSMFS_RSP_MAX) {
		WSMFS_LOG("%s: slot %u: host rsp_len %u > cap %u: protocol error", ch->name, s->idx, len, s->rsp_cap);
		return EIO;
	}
	*rsp = s->rsp;
	*rsp_len = len;
	return 0;
}

void
wsmfs_slot_put(struct wsmfs_slot *s)
{
	struct wsmfs_chan *ch;

	if (s == NULL) {
		return;
	}
	ch = s->ch;
	lck_mtx_lock(ch->mtx);
	switch (s->gstate) {
	case GS_OWNED:
	case GS_DONE:
		slot_free_locked(ch, s);
		break;
	case GS_INFLIGHT:
		if (hdr_state(s) == WSMFS_SLOT_DONE) {
			slot_free_locked(ch, s);
		} else {
			s->gstate = GS_ORPHAN;
			ch->norphans++;
			wsmfs_stats.orphans++;
		}
		break;
	default:
		WSMFS_LOG("%s: slot %u put in state %d (bug)", ch->name, s->idx, s->gstate);
		break;
	}
	lck_mtx_unlock(ch->mtx);
}

void
wsmfs_chan_complete(struct wsmfs_chan *ch)
{
	uint32_t i;

	lck_mtx_lock(ch->mtx);
	wsmfs_stats.irqs++;
	for (i = 0; i < ch->nslots; i++) {
		struct wsmfs_slot *s = &ch->slots[i];
		if (s->gstate == GS_INFLIGHT && s->waiting && hdr_state(s) == WSMFS_SLOT_DONE) {
			wsmfs_stats.wakeups++;
			wakeup(s);
		}
	}
	(void)chan_reap_locked(ch);
	lck_mtx_unlock(ch->mtx);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* convenience calls                                                                                                  */

static int
gather(struct wsmfs_slot *s, const struct wsmfs_iov *iov, int niov, size_t *total)
{
	size_t cap, off = 0;
	uint8_t *dst = (uint8_t *)wsmfs_slot_req(s, &cap);
	int i;

	for (i = 0; i < niov; i++) {
		if (iov[i].len > cap - off) {
			return EINVAL;
		}
		if (iov[i].len) {
			memcpy(dst + off, iov[i].base, iov[i].len);
		}
		off += iov[i].len;
	}
	*total = off;
	return off ? 0 : EINVAL;
}

int
wsmfs_call(struct wsmfs_chan *ch, const struct wsmfs_iov *iov, int niov, void *rsp, size_t rsp_cap, size_t *rsp_len)
{
	struct wsmfs_slot *s;
	const uint8_t *r = NULL;
	size_t len = 0, rl = 0;
	int err;

	*rsp_len = 0;
	err = wsmfs_slot_get(ch, 0, &s);
	if (err) {
		return err;
	}
	err = gather(s, iov, niov, &len);
	if (err == 0) {
		/* Offer the whole response area; reject (below) anything larger than the caller can take. */
		err = wsmfs_slot_submit(s, len, WSMFS_RSP_MAX, 0);
	}
	if (err == 0) {
		err = wsmfs_slot_wait(s, &r, &rl);
	}
	if (err == 0) {
		if (rl > rsp_cap) {
			WSMFS_LOG("reply of %lu bytes exceeds the expected %lu", (unsigned long)rl, (unsigned long)rsp_cap);
			err = EIO;
		} else {
			if (rl) {
				memcpy(rsp, r, rl);
			}
			*rsp_len = rl;
		}
	}
	wsmfs_slot_put(s);
	return err;
}

int
wsmfs_call_nowait(struct wsmfs_chan *ch, const struct wsmfs_iov *iov, int niov, int slot_flags)
{
	struct wsmfs_slot *s;
	size_t len;
	int err;

	err = wsmfs_slot_get(ch, slot_flags, &s);
	if (err) {
		return err;
	}
	err = gather(s, iov, niov, &len);
	if (err == 0) {
		err = wsmfs_slot_submit(s, len, WSMFS_RSP_MAX, 0);
	}
	wsmfs_slot_put(s);   /* in flight -> orphan, reaped when DONE */
	return err;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* sysctl vfs.wsmfs.*                                                                                                 */

SYSCTL_NODE(_vfs, OID_AUTO, wsmfs, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "wsmfs client");

static int
sysctl_host_poll SYSCTL_HANDLER_ARGS
{
	struct wsmfs_chan *ch;
	int v = wsmfs_host_poll, err;

	(void)oidp; (void)arg1; (void)arg2;
	err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	wsmfs_host_poll = v ? 1 : 0;
	if (wsmfs_chan_get_default(&ch) == 0) {
		if (ch->ops.set_host_poll) {
			ch->ops.set_host_poll(ch->ctx, wsmfs_host_poll);
		}
		wsmfs_chan_unref(ch);
	}
	return 0;
}

SYSCTL_INT(_vfs_wsmfs, OID_AUTO, spin_us, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_spin_us, 0, "spin before sleeping (us)");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, timeout_s, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_timeout_s, 0, "request timeout (s)");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, debug, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_debug, 0, "verbose log");
SYSCTL_PROC(_vfs_wsmfs, OID_AUTO, host_poll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_host_poll,
    "I", "CTRL.HOST_POLL (no doorbell)");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_submits, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.submits, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_spin_hits, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.spin_hits, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_sleeps, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.sleeps, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_wakeups, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.wakeups, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_irqs, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.irqs, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.timeouts, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_orphans, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.orphans, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_reaped, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.reaped, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_epoch_changes, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.epoch_changes, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, st_slot_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_stats.slot_waits, "");

static struct sysctl_oid *const g_chan_oids[] = {
	&sysctl__vfs_wsmfs, &sysctl__vfs_wsmfs_spin_us, &sysctl__vfs_wsmfs_timeout_s, &sysctl__vfs_wsmfs_debug,
	&sysctl__vfs_wsmfs_host_poll, &sysctl__vfs_wsmfs_st_submits, &sysctl__vfs_wsmfs_st_spin_hits,
	&sysctl__vfs_wsmfs_st_sleeps, &sysctl__vfs_wsmfs_st_wakeups, &sysctl__vfs_wsmfs_st_irqs,
	&sysctl__vfs_wsmfs_st_timeouts, &sysctl__vfs_wsmfs_st_orphans, &sysctl__vfs_wsmfs_st_reaped,
	&sysctl__vfs_wsmfs_st_epoch_changes, &sysctl__vfs_wsmfs_st_slot_waits,
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* globals                                                                                                            */

int
wsmfs_chan_globals_init(void)
{
	size_t i;

	clock_timebase_info(&g_tb);
	wsmfs_tag = OSMalloc_Tagalloc("com.wsm.kext.WsmFsClient", OSMT_DEFAULT);
	if (wsmfs_tag == NULL) {
		return ENOMEM;
	}
	wsmfs_lck_grp = lck_grp_alloc_init("com.wsm.kext.WsmFsClient", LCK_GRP_ATTR_NULL);
	if (wsmfs_lck_grp == NULL) {
		wsmfs_chan_globals_fini();
		return ENOMEM;
	}
	g_chan_mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	if (g_chan_mtx == NULL) {
		wsmfs_chan_globals_fini();
		return ENOMEM;
	}
	for (i = 0; i < sizeof(g_chan_oids) / sizeof(g_chan_oids[0]); i++) {
		sysctl_register_oid(g_chan_oids[i]);
	}
	return 0;
}

void
wsmfs_chan_globals_fini(void)
{
	size_t i;

	if (g_chan_mtx != NULL) {
		for (i = sizeof(g_chan_oids) / sizeof(g_chan_oids[0]); i-- > 0;) {
			sysctl_unregister_oid(g_chan_oids[i]);
		}
		lck_mtx_free(g_chan_mtx, wsmfs_lck_grp);
		g_chan_mtx = NULL;
	}
	if (wsmfs_lck_grp != NULL) {
		lck_grp_free(wsmfs_lck_grp);
		wsmfs_lck_grp = NULL;
	}
	if (wsmfs_tag != NULL) {
		OSMalloc_Tagfree(wsmfs_tag);
		wsmfs_tag = NULL;
	}
}
