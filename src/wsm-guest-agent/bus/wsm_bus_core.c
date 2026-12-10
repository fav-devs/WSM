/* wsm_bus_core.c - see wsm_bus_core.h. Everything read from the shared memory is validated before use. */
#include "wsm_bus_core.h"
#include <string.h>

#define LD_ACQ(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ST_REL(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define XCHG(p, v)    __atomic_exchange_n((p), (v), __ATOMIC_ACQ_REL)
#define OR(p, v)      __atomic_fetch_or((p), (v), __ATOMIC_ACQ_REL)
#define FULL_FENCE()  __atomic_thread_fence(__ATOMIC_SEQ_CST)

static const char kAgent[] = "wsm-bus guest core 1.0";

static void emit(struct wsmbus_guest *g, int kind, uint32_t chan, int32_t status)
{
    if (g->ops && g->ops->event) g->ops->event(g->ctx, g, kind, chan, status);
}

static uint64_t now_ns(struct wsmbus_guest *g) { return g->ops && g->ops->now_ns ? g->ops->now_ns(g->ctx) : 0; }

static struct wsmbus_chan_desc *table(struct wsmbus_guest *g, uint32_t chan)
{
    return (struct wsmbus_chan_desc *)(g->shm + WSMBUS_TABLE_OFF) + chan;
}

/* Region of a channel, checked against the shared memory bounds and the layout rules. */
static int region_of(struct wsmbus_guest *g, uint32_t chan, uint64_t *off, uint32_t *size, uint32_t *h2g, uint32_t *g2h)
{
    const struct wsmbus_chan_desc *d;
    uint64_t o;
    uint32_t sz, a, b;
    if (chan >= WSMBUS_MAX_CHANNELS) return WSMBUS_E_NOENT;
    d = table(g, chan);
    o = d->region_off;
    sz = d->region_size;
    a = d->h2g_size;
    b = d->g2h_size;
    if (o % WSMBUS_PAGE || sz % WSMBUS_PAGE || o < WSMBUS_HEAP_OFF || o > g->size || sz > g->size - o) return WSMBUS_E_IO;
    if (a <= WSMBUS_RING_HDR || b <= WSMBUS_RING_HDR || (uint64_t)a + b > sz) return WSMBUS_E_IO;
    *off = o;
    *size = sz;
    if (h2g) *h2g = a;
    if (g2h) *g2h = b;
    return 0;
}

static int attach_rings(struct wsmbus_guest *g, uint32_t chan, struct wsmbus_ring_view *rx, struct wsmbus_ring_view *tx)
{
    uint64_t off;
    uint32_t size, a, b;
    int rc = region_of(g, chan, &off, &size, &a, &b);
    if (rc) return rc;
    rc = wsmbus_ring_attach(rx, g->shm + off, a);
    if (!rc) rc = wsmbus_ring_attach(tx, g->shm + off + a, b);
    return rc;
}

static int ctl_send(struct wsmbus_guest *g, uint16_t type, const void *p1, uint32_t l1, const void *p2, uint32_t l2)
{
    int rc;
    if (!g->host_epoch) return WSMBUS_E_AGAIN;
    rc = wsmbus_ring_write2(&g->ctl_tx, type, 0, 0, now_ns(g), p1, l1, p2, l2);
    if (rc) {
        g->proto_errors++;
        return rc;
    }
    wsmbus_guest_notify(g, WSMBUS_CONTROL_CHAN);
    return 0;
}

static void drop_all(struct wsmbus_guest *g)
{
    uint32_t c;
    for (c = 1; c < WSMBUS_MAX_CHANNELS; c++) {
        struct wsmbus_guest_dev *d = &g->dev[c];
        d->ack_pending = 0;   /* belonged to the old host session */
        if (d->open_state != WSMBUS_OS_CLOSED) {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
            emit(g, WSMBUS_EV_CLOSED, c, WSMBUS_CLOSE_DEVICE_GONE);
        }
        if (d->present) {
            d->present = 0;
            emit(g, WSMBUS_EV_DEV_REMOVED, c, 0);
        }
    }
    if (g->session == 2) emit(g, WSMBUS_EV_SESSION_DOWN, 0, 0);
    g->session = 0;
    g->host_epoch = 0;
    g->clock_rtt_ns = 0;
    g->clock_samples = 0;
}

int wsmbus_guest_start(struct wsmbus_guest *g, void *shm, uint64_t size, const struct wsmbus_guest_ops *ops, void *ctx,
                       uint32_t guest_epoch)
{
    uint32_t i;
    if (!g || !shm || size < WSMBUS_HEAP_OFF + 2 * WSMBUS_PAGE) return WSMBUS_E_INVAL;
    memset(g, 0, sizeof(*g));
    g->shm = (uint8_t *)shm;
    g->size = size;
    g->hdr = (struct wsmbus_shm_hdr *)shm;
    g->ops = ops;
    g->ctx = ctx;
    g->guest_epoch = guest_epoch ? guest_epoch : 1;
    for (i = 0; i < WSMBUS_MAX_CHANNELS; i++) g->dev[i].open_state = WSMBUS_OS_CLOSED;
    ST_REL(&g->hdr->guest_epoch, g->guest_epoch);
    ST_REL(&g->hdr->guest_state, (uint32_t)WSMBUS_PEER_READY);
    return 0;
}

void wsmbus_guest_stop(struct wsmbus_guest *g)
{
    if (!g || !g->hdr) return;
    ST_REL(&g->hdr->guest_state, (uint32_t)WSMBUS_PEER_GONE);
    ST_REL(&g->hdr->guest_want_irq, 0u);
    OR(&g->hdr->g2h_pending, 1ull);
    if (g->ops && g->ops->doorbell) g->ops->doorbell(g->ctx, WSMBUS_DOORBELL_ALL);
    drop_all(g);
}

static int try_attach(struct wsmbus_guest *g)
{
    struct wsmbus_ctl_hello h;
    uint32_t epoch;
    if (LD_ACQ(&g->hdr->magic) != WSMBUS_SHM_MAGIC || g->hdr->layout_version != WSMBUS_LAYOUT_VERSION ||
        g->hdr->nchannels != WSMBUS_MAX_CHANNELS || g->hdr->table_off != WSMBUS_TABLE_OFF || g->hdr->shm_size > g->size)
        return WSMBUS_E_AGAIN;
    if (LD_ACQ(&g->hdr->host_state) != WSMBUS_PEER_READY) return WSMBUS_E_AGAIN;
    epoch = LD_ACQ(&g->hdr->host_epoch);
    if (!epoch) return WSMBUS_E_AGAIN;
    if (attach_rings(g, WSMBUS_CONTROL_CHAN, &g->ctl_rx, &g->ctl_tx)) {
        g->proto_errors++;
        return WSMBUS_E_IO;
    }
    g->host_epoch = epoch;
    g->session = 1;
    memset(&h, 0, sizeof(h));
    h.major = WSMBUS_PROTO_MAJOR;
    h.minor = WSMBUS_PROTO_MINOR;
    h.role = WSMBUS_ROLE_GUEST;
    h.features = WSMBUS_FEAT_CLOCK_SYNC | WSMBUS_FEAT_CREDITS | WSMBUS_FEAT_FRAGMENTS;
    h.epoch = g->guest_epoch;
    memcpy(h.agent, kAgent, sizeof(kAgent));
    return ctl_send(g, WSMBUS_CTL_HELLO, &h, sizeof(h), NULL, 0);
}

static void on_hello_ack(struct wsmbus_guest *g, const uint8_t *p, uint32_t n)
{
    struct wsmbus_ctl_hello h;
    if (n < sizeof(h)) { g->proto_errors++; return; }
    memcpy(&h, p, sizeof(h));
    if (h.role != WSMBUS_ROLE_HOST || h.status != 0 || h.major != WSMBUS_PROTO_MAJOR) {
        g->proto_errors++;
        g->session = 0;   /* stay detached until the host epoch changes */
        return;
    }
    g->peer_major = h.major;
    g->peer_minor = h.minor;
    g->features = h.features & (WSMBUS_FEAT_CLOCK_SYNC | WSMBUS_FEAT_CREDITS | WSMBUS_FEAT_FRAGMENTS);
    if (g->session != 2) {
        g->session = 2;
        emit(g, WSMBUS_EV_SESSION_UP, 0, 0);
    }
}

static void on_announce(struct wsmbus_guest *g, const uint8_t *p, uint32_t n)
{
    struct wsmbus_ctl_announce a;
    struct wsmbus_guest_dev *d;
    uint64_t off;
    uint32_t size;
    if (n < sizeof(a)) { g->proto_errors++; return; }
    memcpy(&a, p, sizeof(a));
    if (a.chan == 0 || a.chan >= WSMBUS_MAX_CHANNELS || a.desc_len > WSMBUS_DESC_MAX || a.desc_len > n - sizeof(a) ||
        region_of(g, a.chan, &off, &size, NULL, NULL)) {
        g->proto_errors++;
        return;
    }
    d = &g->dev[a.chan];
    if (d->present && d->gen != a.gen) {   /* replaced without a REMOVE: treat the old one as gone */
        d->ack_pending = 0;
        if (d->open_state != WSMBUS_OS_CLOSED) {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
            emit(g, WSMBUS_EV_CLOSED, a.chan, WSMBUS_CLOSE_DEVICE_GONE);
        }
        d->present = 0;
        emit(g, WSMBUS_EV_DEV_REMOVED, a.chan, 0);
    }
    d->gen = a.gen;
    d->dev_class = a.dev_class;
    d->dev_id = a.dev_id;
    d->flags = a.flags;
    memcpy(d->name, a.name, sizeof(d->name));
    d->name[sizeof(d->name) - 1] = 0;
    d->desc_len = a.desc_len;
    memcpy(d->desc, p + sizeof(a), a.desc_len);
    if (!d->present) {
        d->present = 1;
        d->open_state = WSMBUS_OS_CLOSED;
        emit(g, WSMBUS_EV_DEV_ADDED, a.chan, 0);
    }
}

static int chan_msg(struct wsmbus_guest *g, const uint8_t *p, uint32_t n, struct wsmbus_ctl_chan *m)
{
    if (n < sizeof(*m)) { g->proto_errors++; return 0; }
    memcpy(m, p, sizeof(*m));
    if (m->chan == 0 || m->chan >= WSMBUS_MAX_CHANNELS || !g->dev[m->chan].present || g->dev[m->chan].gen != m->gen) {
        g->proto_errors++;   /* stale: a message for a device that changed meanwhile */
        return 0;
    }
    return 1;
}

static void handle(struct wsmbus_guest *g, const struct wsmbus_frame *f, const uint8_t *p)
{
    struct wsmbus_ctl_chan m;
    struct wsmbus_guest_dev *d;
    switch (f->type) {
    case WSMBUS_CTL_HELLO_ACK:
        on_hello_ack(g, p, f->len);
        break;
    case WSMBUS_CTL_HELLO: {   /* the host never initiates in protocol 1.0; answer anyway (symmetry for tests) */
        struct wsmbus_ctl_hello h;
        if (f->len < sizeof(h)) { g->proto_errors++; break; }
        memcpy(&h, p, sizeof(h));
        h.status = h.major == WSMBUS_PROTO_MAJOR ? 0 : WSMBUS_E_VERSION;
        h.major = WSMBUS_PROTO_MAJOR;
        h.minor = WSMBUS_PROTO_MINOR;
        h.role = WSMBUS_ROLE_GUEST;
        h.epoch = g->guest_epoch;
        memset(h.agent, 0, sizeof(h.agent));
        memcpy(h.agent, kAgent, sizeof(kAgent));
        ctl_send(g, WSMBUS_CTL_HELLO_ACK, &h, sizeof(h), NULL, 0);
        break;
    }
    case WSMBUS_CTL_DEV_ANNOUNCE:
        on_announce(g, p, f->len);
        break;
    case WSMBUS_CTL_DEV_REMOVE:
        if (!chan_msg(g, p, f->len, &m)) break;
        d = &g->dev[m.chan];
        if (d->open_state != WSMBUS_OS_CLOSED) {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
            emit(g, WSMBUS_EV_CLOSED, m.chan, WSMBUS_CLOSE_DEVICE_GONE);
        }
        d->present = 0;
        emit(g, WSMBUS_EV_DEV_REMOVED, m.chan, 0);
        break;
    case WSMBUS_CTL_OPEN_ACK: {
        struct wsmbus_ring_view rx, tx;
        if (!chan_msg(g, p, f->len, &m)) break;
        d = &g->dev[m.chan];
        if (d->open_state != WSMBUS_OS_OPENING) { g->proto_errors++; break; }
        if (m.status == 0 && attach_rings(g, m.chan, &rx, &tx)) m.status = WSMBUS_E_IO;
        d->last_status = m.status;
        if (m.status == 0) {
            d->open_state = WSMBUS_OS_OPEN;
        } else {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
        }
        emit(g, WSMBUS_EV_OPENED, m.chan, m.status);
        break;
    }
    case WSMBUS_CTL_CLOSE:
        if (!chan_msg(g, p, f->len, &m)) break;
        d = &g->dev[m.chan];
        /* Report first: by the time the host reads CLOSE_ACK nobody in the guest may touch the rings any more (the host
           may then reuse the region). The event handler either stops all use inside the event, or sets defer_ack and
           calls wsmbus_guest_ack_close() once the user of the channel has let go. */
        g->defer_ack = 0;
        if (d->open_state != WSMBUS_OS_CLOSED) {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
            d->last_status = m.status;
            g->in_host_close = 1;
            emit(g, WSMBUS_EV_CLOSED, m.chan, m.status);
            g->in_host_close = 0;
        }
        if (g->defer_ack) {
            g->defer_ack = 0;
            d->ack_pending = 1;
            d->ack_gen = m.gen;
            break;
        }
        m.params_len = 0;
        ctl_send(g, WSMBUS_CTL_CLOSE_ACK, &m, sizeof(m), NULL, 0);
        break;
    case WSMBUS_CTL_CLOSE_ACK:
        if (!chan_msg(g, p, f->len, &m)) break;
        d = &g->dev[m.chan];
        if (d->open_state == WSMBUS_OS_CLOSING) {
            d->open_state = WSMBUS_OS_CLOSED;
            d->owner = 0;
            emit(g, WSMBUS_EV_CLOSED, m.chan, d->last_status);
        }
        break;
    case WSMBUS_CTL_PING: {
        struct wsmbus_ctl_ping q;
        if (f->len < sizeof(q)) { g->proto_errors++; break; }
        memcpy(&q, p, sizeof(q));
        q.t2 = now_ns(g);
        q.t3 = now_ns(g);
        ctl_send(g, WSMBUS_CTL_PONG, &q, sizeof(q), NULL, 0);
        break;
    }
    case WSMBUS_CTL_PONG: {
        struct wsmbus_ctl_ping q;
        uint64_t t4 = now_ns(g), rtt;
        int64_t off;
        if (f->len < sizeof(q)) { g->proto_errors++; break; }
        memcpy(&q, p, sizeof(q));
        if (q.id != g->ping_id || t4 < q.t1 || q.t3 < q.t2) break;
        rtt = (q.t3 - q.t2) < (t4 - q.t1) ? (t4 - q.t1) - (q.t3 - q.t2) : 0;
        off = (((int64_t)(q.t2 - q.t1)) + ((int64_t)(q.t3 - t4))) / 2;
        g->clock_samples++;
        /* keep the sample with the smallest round trip; let the best age by 1/8 per sample so drift is followed */
        if (!g->clock_rtt_ns || rtt <= g->clock_rtt_ns) {
            g->clock_rtt_ns = rtt ? rtt : 1;
            g->clock_offset_ns = off;
        } else {
            g->clock_rtt_ns += g->clock_rtt_ns / 8 + 1;
        }
        break;
    }
    case WSMBUS_CTL_ERROR:
        break;
    default:
        g->proto_errors++;   /* unknown type from a newer minor: ignore */
        break;
    }
}

int wsmbus_guest_service(struct wsmbus_guest *g)
{
    uint64_t pending;
    int handled = 0;
    uint32_t c;
    uint32_t hs = LD_ACQ(&g->hdr->host_state);
    uint32_t he = LD_ACQ(&g->hdr->host_epoch);

    if (g->host_epoch && (hs != WSMBUS_PEER_READY || he != g->host_epoch || LD_ACQ(&g->hdr->magic) != WSMBUS_SHM_MAGIC))
        drop_all(g);   /* host service went away or restarted: everything it knew is gone */
    if (!g->host_epoch && try_attach(g) != 0 && !g->host_epoch) return 0;

    pending = XCHG(&g->hdr->h2g_pending, 0ull);
    for (;;) {
        struct wsmbus_frame f;
        const uint8_t *p;
        int rc = wsmbus_ring_peek(&g->ctl_rx, &f, &p);
        if (rc == 0) break;
        if (rc < 0) {   /* corrupt control ring: detach, wait for the next host epoch */
            g->proto_errors++;
            drop_all(g);
            return WSMBUS_E_IO;
        }
        handle(g, &f, p);
        wsmbus_ring_consume(&g->ctl_rx);
        handled++;
        if (!g->host_epoch) return handled;   /* a handler detached */
    }
    if (wsmbus_ring_take_producer_wake(&g->ctl_rx)) wsmbus_guest_notify(g, WSMBUS_CONTROL_CHAN);
    for (c = 1; c < WSMBUS_MAX_CHANNELS; c++)
        if ((pending >> c) & 1 && g->dev[c].open_state == WSMBUS_OS_OPEN) emit(g, WSMBUS_EV_DATA, c, 0);
    return handled;
}

int wsmbus_guest_open(struct wsmbus_guest *g, uint32_t chan, uint64_t owner, const void *params, uint32_t params_len)
{
    struct wsmbus_ctl_chan m;
    struct wsmbus_guest_dev *d;
    int rc;
    if (g->session != 2) return WSMBUS_E_AGAIN;
    if (chan == 0 || chan >= WSMBUS_MAX_CHANNELS || !g->dev[chan].present) return WSMBUS_E_NOENT;
    d = &g->dev[chan];
    if (d->open_state != WSMBUS_OS_CLOSED || d->ack_pending) return WSMBUS_E_BUSY;
    if (params_len > 1024) return WSMBUS_E_INVAL;
    memset(&m, 0, sizeof(m));
    m.chan = chan;
    m.gen = d->gen;
    m.params_len = params_len;
    rc = ctl_send(g, WSMBUS_CTL_OPEN, &m, sizeof(m), params, params_len);
    if (rc) return rc;
    d->open_state = WSMBUS_OS_OPENING;
    d->owner = owner;
    return 0;
}

int wsmbus_guest_ack_close(struct wsmbus_guest *g, uint32_t chan)
{
    struct wsmbus_ctl_chan m;
    struct wsmbus_guest_dev *d;
    if (chan == 0 || chan >= WSMBUS_MAX_CHANNELS || !g->dev[chan].ack_pending) return WSMBUS_E_NOENT;
    d = &g->dev[chan];
    d->ack_pending = 0;
    memset(&m, 0, sizeof(m));
    m.chan = chan;
    m.gen = d->ack_gen;
    return ctl_send(g, WSMBUS_CTL_CLOSE_ACK, &m, sizeof(m), NULL, 0);
}

int wsmbus_guest_close(struct wsmbus_guest *g, uint32_t chan, int32_t reason)
{
    struct wsmbus_ctl_chan m;
    struct wsmbus_guest_dev *d;
    if (chan == 0 || chan >= WSMBUS_MAX_CHANNELS) return WSMBUS_E_NOENT;
    d = &g->dev[chan];
    if (d->open_state == WSMBUS_OS_CLOSED || d->open_state == WSMBUS_OS_CLOSING) return 0;
    memset(&m, 0, sizeof(m));
    m.chan = chan;
    m.gen = d->gen;
    m.status = reason;
    d->last_status = reason;
    if (ctl_send(g, WSMBUS_CTL_CLOSE, &m, sizeof(m), NULL, 0) != 0) {
        d->open_state = WSMBUS_OS_CLOSED;   /* host unreachable: it resets the channel when it reattaches */
        d->owner = 0;
        emit(g, WSMBUS_EV_CLOSED, chan, reason);
        return 0;
    }
    d->open_state = WSMBUS_OS_CLOSING;
    return 0;
}

int wsmbus_guest_close_owner(struct wsmbus_guest *g, uint64_t owner)
{
    uint32_t c;
    int n = 0;
    if (!owner) return 0;
    for (c = 1; c < WSMBUS_MAX_CHANNELS; c++) {
        if (g->dev[c].owner == owner && g->dev[c].open_state != WSMBUS_OS_CLOSED) {
            wsmbus_guest_close(g, c, WSMBUS_CLOSE_CLIENT_DIED);
            n++;
        }
    }
    return n;
}

int wsmbus_guest_ping(struct wsmbus_guest *g)
{
    struct wsmbus_ctl_ping q;
    if (g->session != 2) return WSMBUS_E_AGAIN;
    memset(&q, 0, sizeof(q));
    q.id = ++g->ping_id;
    q.t1 = now_ns(g);
    return ctl_send(g, WSMBUS_CTL_PING, &q, sizeof(q), NULL, 0);
}

int wsmbus_guest_rings(struct wsmbus_guest *g, uint32_t chan, struct wsmbus_ring_view *rx, struct wsmbus_ring_view *tx)
{
    if (chan == 0 || chan >= WSMBUS_MAX_CHANNELS || g->dev[chan].open_state != WSMBUS_OS_OPEN) return WSMBUS_E_NOENT;
    return attach_rings(g, chan, rx, tx);
}

int wsmbus_guest_region(struct wsmbus_guest *g, uint32_t chan, uint64_t *off, uint32_t *size)
{
    if (chan == 0 || chan >= WSMBUS_MAX_CHANNELS || g->dev[chan].open_state != WSMBUS_OS_OPEN) return WSMBUS_E_NOENT;
    return region_of(g, chan, off, size, NULL, NULL);
}

void wsmbus_guest_notify(struct wsmbus_guest *g, uint32_t chan)
{
    OR(&g->hdr->g2h_pending, 1ull << (chan & 63));
    FULL_FENCE();
    if (__atomic_load_n(&g->hdr->host_want_doorbell, __ATOMIC_RELAXED) && XCHG(&g->hdr->host_want_doorbell, 0u)) {
        if (g->ops && g->ops->doorbell) g->ops->doorbell(g->ctx, chan);
    }
}

int wsmbus_guest_prepare_sleep(struct wsmbus_guest *g)
{
    ST_REL(&g->hdr->guest_want_irq, 1u);
    FULL_FENCE();
    if (LD_ACQ(&g->hdr->h2g_pending) != 0 || LD_ACQ(&g->hdr->host_epoch) != g->host_epoch) {
        ST_REL(&g->hdr->guest_want_irq, 0u);
        return 0;
    }
    return 1;
}

uint64_t wsmbus_guest_host_to_local(const struct wsmbus_guest *g, uint64_t host_ns)
{
    return (uint64_t)((int64_t)host_ns - g->clock_offset_ns);
}
