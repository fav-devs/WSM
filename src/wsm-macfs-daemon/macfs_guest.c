/*
 * macfs_guest.c - see macfs_guest.h. Threads: one dispatcher (session, heartbeat, ring intake, sleep/wake) and N workers.
 *
 * Safety argument (why a restart can never write stale bytes into a Mac file): a worker reads the request area (e.g. the
 * data of a WRITE) and fills the reply area only while it is counted in `busy`. The dispatcher acknowledges a new host
 * epoch (which allows the host to reset and reuse every slot) only after it stopped handing out work AND busy == 0.
 * Replies are posted under cq_mu and only if the item's epoch is still the acknowledged one.
 */
#include "macfs_guest.h"
#include "wsm_rev_ring.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__) || defined(__i386__)
#define GPAUSE() __builtin_ia32_pause()
#else
#define GPAUSE() ((void)0)
#endif

#define MAX_WORKERS 32
#define QCAP (WSMFS_REV_NSLOTS * 2)

struct work { uint32_t slot, seq, epoch, req_len, rsp_cap; };

struct macfs_guest {
    uint8_t *base;
    size_t size;
    struct macfs_server *srv;
    struct macfs_guest_ops ops;
    struct macfs_guest_opts o;

    pthread_t disp, wk[MAX_WORKERS];
    int nwk;
    int quit;                    /* atomic */

    pthread_mutex_t mu;          /* queue, busy, accepting, epoch */
    pthread_cond_t  work_cv, idle_cv;
    struct work q[QCAP];
    unsigned qh, qt, qn;
    int busy;
    int accepting;
    uint32_t epoch;              /* host_epoch we serve (== guest_ack) */
    int worker_fail;
    int resync;                  /* the dispatcher must re-evaluate the session from scratch (accepting was cleared) */
    struct macfs_server *repl_new, *repl_old;   /* replace_server hand-over to the dispatcher */
    int repl_pending;
    int disp_joined;
    pthread_cond_t repl_cv;

    pthread_mutex_t cq_mu;       /* CQ producer */
    pthread_mutex_t ev_mu;       /* event ring producer */
    pthread_mutex_t st_mu;
    struct macfs_guest_stats st;
};

static int quitting(struct macfs_guest *g) { return __atomic_load_n(&g->quit, __ATOMIC_ACQUIRE); }

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void stat_add(struct macfs_guest *g, uint64_t *field, uint64_t n)
{
    pthread_mutex_lock(&g->st_mu);
    *field += n;
    pthread_mutex_unlock(&g->st_mu);
}

/* ---- workers ------------------------------------------------------------------------------------------------------ */
static void *worker_main(void *arg)
{
    struct macfs_guest *g = arg;
    if (g->ops.worker_init && g->ops.worker_init(g->ops.ctx) != 0) {
        pthread_mutex_lock(&g->mu);
        g->worker_fail = 1;
        pthread_mutex_unlock(&g->mu);
        return NULL;
    }
    pthread_mutex_lock(&g->mu);
    for (;;) {
        struct work w;
        size_t rl;
        while (!quitting(g) && g->qn == 0) pthread_cond_wait(&g->work_cv, &g->mu);
        if (quitting(g)) break;
        w = g->q[g->qh];
        g->qh = (g->qh + 1) % QCAP;
        g->qn--;
        if (w.epoch != g->epoch || !g->accepting) continue;   /* from an epoch we no longer serve: drop */
        g->busy++;
        pthread_mutex_unlock(&g->mu);

        rl = macfs_server_handle(g->srv, wsmr_slot_req(g->base, w.slot), w.req_len, wsmr_slot_rsp(g->base, w.slot), w.rsp_cap);

        pthread_mutex_lock(&g->cq_mu);
        {
            int wake = 0, posted = 0;
            /* g->epoch can only change after busy dropped to 0, so it is stable while we are busy */
            if (w.epoch == g->epoch && wsmr_session_valid(g->base)) {
                wake = wsmr_guest_complete(g->base, w.slot, w.seq, (uint32_t)rl);
                posted = 1;
            }
            pthread_mutex_unlock(&g->cq_mu);
            if (wake && g->ops.kick) { g->ops.kick(g->ops.ctx); stat_add(g, &g->st.kicks, 1); }
            stat_add(g, posted ? &g->st.replies : &g->st.dropped_stale, 1);
        }

        pthread_mutex_lock(&g->mu);
        if (--g->busy == 0) pthread_cond_broadcast(&g->idle_cv);
    }
    pthread_mutex_unlock(&g->mu);
    return NULL;
}

/* ---- dispatcher --------------------------------------------------------------------------------------------------- */
/* Stop handing out work, drop what is queued, wait for the busy workers. Then the caller may acknowledge. */
static void quiesce(struct macfs_guest *g)
{
    pthread_mutex_lock(&g->mu);
    g->accepting = 0;
    g->qh = g->qt = g->qn = 0;
    while (g->busy > 0) pthread_cond_wait(&g->idle_cv, &g->mu);
    pthread_mutex_unlock(&g->mu);
}

/* Called on the dispatcher thread only (it is then off the rings itself). Holding ev_mu keeps event posters off the
 * event ring while the host is allowed to reset it. */
static void ack_host(struct macfs_guest *g)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(g->base);
    quiesce(g);
    pthread_mutex_lock(&g->ev_mu);
    pthread_mutex_lock(&g->mu);
    wsmr_guest_ack(g->base);
    g->epoch = wsmr_ld32(&h->guest_ack);
    pthread_mutex_unlock(&g->mu);
    pthread_mutex_unlock(&g->ev_mu);
    stat_add(g, &g->st.acks, 1);
}

/* Server swap + new guest epoch, on the dispatcher thread (or after it ended): nobody touches a ring meanwhile. The new
 * epoch declares us quiescent at once, so the host may reset the rings as soon as it sees it. */
static void do_replace(struct macfs_guest *g)
{
    quiesce(g);
    pthread_mutex_lock(&g->ev_mu);
    pthread_mutex_lock(&g->mu);
    g->repl_old = g->srv;
    g->srv = g->repl_new;
    g->repl_new = NULL;
    wsmr_guest_start(g->base, (uint32_t)(now_ns() * 2654435761ull));
    g->epoch = wsmr_ld32(&wsmr_hdr(g->base)->guest_ack);
    g->resync = 1;
    g->repl_pending = 0;
    pthread_cond_broadcast(&g->repl_cv);
    pthread_mutex_unlock(&g->mu);
    pthread_mutex_unlock(&g->ev_mu);
}

static void *dispatch_main(void *arg)
{
    struct macfs_guest *g = arg;
    struct wsmfs_rev_hdr *h = wsmr_hdr(g->base);
    uint64_t last_act = 0, last_hb = 0;
    int was_valid = 0;

    while (!quitting(g)) {
        uint64_t t = now_ns();
        int any = 0, valid, repl;
        if (t - last_hb > 250000000ull) {
            wsmr_st64(&h->guest_heartbeat, wsmr_ld64(&h->guest_heartbeat) + 1);
            last_hb = t;
        }
        pthread_mutex_lock(&g->mu);
        repl = g->repl_pending;
        pthread_mutex_unlock(&g->mu);
        if (repl) do_replace(g);
        if (wsmr_guest_must_ack(g->base)) { ack_host(g); was_valid = 0; }
        pthread_mutex_lock(&g->mu);
        if (g->resync) { g->resync = 0; was_valid = 0; }
        pthread_mutex_unlock(&g->mu);
        valid = wsmr_session_valid(g->base);
        if (valid && !was_valid) {
            pthread_mutex_lock(&g->mu);
            g->epoch = wsmr_ld32(&h->guest_ack);
            g->accepting = 1;
            pthread_mutex_unlock(&g->mu);
            stat_add(g, &g->st.sessions, 1);
        } else if (!valid && was_valid) {
            pthread_mutex_lock(&g->mu);
            g->accepting = 0;
            g->qh = g->qt = g->qn = 0;
            pthread_mutex_unlock(&g->mu);
        }
        was_valid = valid;

        if (valid) {
            uint32_t slot, seq, bad = 0;
            int r;
            while ((r = wsmr_guest_take(g->base, &slot, &seq, &bad)) == 1) {
                struct wsmfs_rev_slot_hdr *sh = wsmr_slot_hdr(g->base, slot);
                struct work w;
                w.slot = slot;
                w.seq = seq;
                w.req_len = sh->req_len;
                w.rsp_cap = sh->rsp_cap;
                if (w.req_len > WSMFS_REV_REQ_MAX) w.req_len = 0;
                if (w.rsp_cap > WSMFS_REV_RSP_MAX) w.rsp_cap = WSMFS_REV_RSP_MAX;
                pthread_mutex_lock(&g->mu);
                w.epoch = g->epoch;
                if (g->qn < QCAP && g->accepting) {
                    g->q[g->qt] = w;
                    g->qt = (g->qt + 1) % QCAP;
                    g->qn++;
                    pthread_cond_signal(&g->work_cv);
                }
                pthread_mutex_unlock(&g->mu);
                stat_add(g, &g->st.requests, 1);
                any = 1;
            }
            if (bad) stat_add(g, &g->st.bad_entries, bad);
            if (r < 0) {
                /* a corrupt request ring: stop serving it; the host notices nothing moves and resets */
                pthread_mutex_lock(&g->mu);
                g->accepting = 0;
                pthread_mutex_unlock(&g->mu);
            }
        }
        if (any) { last_act = now_ns(); continue; }
        if (valid && now_ns() - last_act < (uint64_t)g->o.spin_us * 1000ull) { GPAUSE(); continue; }
        /* sleep: announce it, re-check, then block in the kernel (interrupt) with a timeout */
        if (wsmr_prepare_sleep(&h->guest_sleeping, valid ? wsmr_sq(g->base) : NULL)) {
            stat_add(g, &g->st.sleeps, 1);
            if (!wsmr_guest_must_ack(g->base) && wsmr_session_valid(g->base) == valid)
                g->ops.wait(g->ops.ctx, valid ? 100 : 50);
            wsmr_st32(&h->guest_sleeping, 0);
        }
        last_act = now_ns();
    }
    return NULL;
}

/* ---- public ------------------------------------------------------------------------------------------------------- */
int macfs_guest_start(void *base, size_t size, struct macfs_server *srv, const struct macfs_guest_ops *ops,
                      const struct macfs_guest_opts *opts, struct macfs_guest **out)
{
    struct macfs_guest *g;
    uint32_t seed;
    int i;
    *out = NULL;
    if (!base || !srv || !ops || !ops->wait || wsmr_check_geometry(base, size)) return EINVAL;
    g = calloc(1, sizeof(*g));
    if (!g) return ENOMEM;
    g->base = base;
    g->size = size;
    g->srv = srv;
    g->ops = *ops;
    if (opts) g->o = *opts;
    if (g->o.workers <= 0) g->o.workers = 8;
    if (g->o.workers > MAX_WORKERS) g->o.workers = MAX_WORKERS;
    if (g->o.spin_us == 0) g->o.spin_us = 200;
    pthread_mutex_init(&g->mu, NULL);
    pthread_mutex_init(&g->cq_mu, NULL);
    pthread_mutex_init(&g->ev_mu, NULL);
    pthread_mutex_init(&g->st_mu, NULL);
    pthread_cond_init(&g->work_cv, NULL);
    pthread_cond_init(&g->idle_cv, NULL);
    pthread_cond_init(&g->repl_cv, NULL);

    seed = g->o.epoch_seed ? g->o.epoch_seed : (uint32_t)(now_ns() ^ ((uint64_t)getpid() << 16));
    wsmr_guest_start(base, seed);
    g->epoch = wsmr_ld32(&wsmr_hdr(base)->guest_ack);
    wsmr_hdr(base)->guest_pid = (uint32_t)getpid();

    for (i = 0; i < g->o.workers; i++) {
        if (pthread_create(&g->wk[i], NULL, worker_main, g) != 0) break;
        g->nwk++;
    }
    if (g->nwk == 0 || pthread_create(&g->disp, NULL, dispatch_main, g) != 0) {
        __atomic_store_n(&g->quit, 1, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g->mu);
        pthread_cond_broadcast(&g->work_cv);
        pthread_mutex_unlock(&g->mu);
        for (i = 0; i < g->nwk; i++) pthread_join(g->wk[i], NULL);
        free(g);
        return EAGAIN;
    }
    *out = g;
    return 0;
}

void macfs_guest_stop(struct macfs_guest *g)
{
    int i;
    if (!g) return;
    __atomic_store_n(&g->quit, 1, __ATOMIC_RELEASE);
    /* the dispatcher's wait has a timeout of <= 100 ms */
    if (!g->disp_joined) pthread_join(g->disp, NULL);
    quiesce(g);
    pthread_mutex_lock(&g->mu);
    pthread_cond_broadcast(&g->work_cv);
    pthread_mutex_unlock(&g->mu);
    for (i = 0; i < g->nwk; i++) pthread_join(g->wk[i], NULL);
    wsmr_st32(&wsmr_hdr(g->base)->guest_status, 0);
    pthread_mutex_destroy(&g->mu);
    pthread_mutex_destroy(&g->cq_mu);
    pthread_mutex_destroy(&g->ev_mu);
    pthread_mutex_destroy(&g->st_mu);
    pthread_cond_destroy(&g->work_cv);
    pthread_cond_destroy(&g->idle_cv);
    pthread_cond_destroy(&g->repl_cv);
    free(g);
}

struct macfs_server *macfs_guest_replace_server(struct macfs_guest *g, struct macfs_server *srv)
{
    struct macfs_server *old;
    pthread_mutex_lock(&g->mu);
    g->repl_new = srv;
    g->repl_pending = 1;
    pthread_mutex_unlock(&g->mu);
    pthread_mutex_lock(&g->mu);
    while (g->repl_pending && !quitting(g)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g->repl_cv, &g->mu, &ts);
    }
    if (g->repl_pending) {   /* the dispatcher is stopping (no concurrent macfs_guest_stop allowed): do it here */
        pthread_mutex_unlock(&g->mu);
        pthread_join(g->disp, NULL);
        g->disp_joined = 1;
        do_replace(g);
        pthread_mutex_lock(&g->mu);
    }
    old = g->repl_old;
    g->repl_old = NULL;
    pthread_mutex_unlock(&g->mu);
    return old;
}

int macfs_guest_post_event(struct macfs_guest *g, uint32_t kind, const char *path, size_t len, uint32_t fse_flags)
{
    int r, wake = 0;
    pthread_mutex_lock(&g->ev_mu);
    if (!wsmr_session_valid(g->base)) {   /* nobody listens (or the host may be resetting): the next session starts empty */
        pthread_mutex_unlock(&g->ev_mu);
        return -1;
    }
    r = wsmr_ev_push(g->base, kind, path, len, fse_flags);
    if (r == 0) {
        wsmr_fence();
        wake = wsmr_ld32(&wsmr_hdr(g->base)->host_sleeping) != 0;
    }
    pthread_mutex_unlock(&g->ev_mu);
    stat_add(g, r == 0 ? &g->st.events : &g->st.event_drops, 1);
    if (wake && g->ops.kick) g->ops.kick(g->ops.ctx);
    return r;
}

void macfs_guest_set_status(struct macfs_guest *g, uint32_t status, const char *msg, const char *info)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(g->base);
    if (msg) { strncpy(h->guest_msg, msg, sizeof(h->guest_msg) - 1); h->guest_msg[sizeof(h->guest_msg) - 1] = 0; }
    if (info) { strncpy(h->guest_info, info, sizeof(h->guest_info) - 1); h->guest_info[sizeof(h->guest_info) - 1] = 0; }
    wsmr_fence();
    wsmr_st32(&h->guest_status, status);
}

int macfs_guest_take_config(struct macfs_guest *g, uint32_t *gen, char *buf, size_t cap)
{
    struct wsmfs_rev_hdr *h = wsmr_hdr(g->base);
    uint32_t cg = wsmr_ld32(&h->config_gen), again;
    size_t n;
    if (cg == *gen || cap == 0) return 0;
    do {
        cg = wsmr_ld32(&h->config_gen);
        n = 0;
        while (n + 1 < cap && n < WSMFS_REV_CONFIG_MAX && h->config[n]) { buf[n] = h->config[n]; n++; }
        buf[n] = 0;
        wsmr_fence();
        again = wsmr_ld32(&h->config_gen);
    } while (again != cg);   /* the host rewrote it while we copied: copy again */
    *gen = cg;
    return 1;
}

void macfs_guest_ack_config(struct macfs_guest *g, uint32_t gen)
{
    wsmr_st32(&wsmr_hdr(g->base)->guest_config_gen, gen);
}

int macfs_guest_session_valid(struct macfs_guest *g) { return wsmr_session_valid(g->base); }

void macfs_guest_stats(struct macfs_guest *g, struct macfs_guest_stats *out)
{
    pthread_mutex_lock(&g->st_mu);
    *out = g->st;
    pthread_mutex_unlock(&g->st_mu);
}
