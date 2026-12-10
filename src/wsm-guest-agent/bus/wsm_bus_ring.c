/* wsm_bus_ring.c - see wsm_bus_ring.h. */
#include "wsm_bus_ring.h"

#ifdef KERNEL
#include <string.h>
#else
#include <string.h>
#endif

#define LD_ACQ(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define LD_RLX(p)     __atomic_load_n((p), __ATOMIC_RELAXED)
#define ST_REL(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ST_RLX(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define XCHG(p, v)    __atomic_exchange_n((p), (v), __ATOMIC_ACQ_REL)
#define FULL_FENCE()  __atomic_thread_fence(__ATOMIC_SEQ_CST)

static const uint32_t kHdr = (uint32_t)sizeof(struct wsmbus_frame);

static int is_pow2(uint32_t x) { return x && !(x & (x - 1)); }

int wsmbus_ring_format(void *mem, uint32_t total_bytes, uint32_t max_payload)
{
    struct wsmbus_ring *r = (struct wsmbus_ring *)mem;
    uint32_t data;
    if (!mem || total_bytes <= WSMBUS_RING_HDR) return WSMBUS_E_INVAL;
    data = total_bytes - WSMBUS_RING_HDR;
    if (!is_pow2(data) || data < 4096) return WSMBUS_E_INVAL;
    if (max_payload == 0 || max_payload > data / 2 - kHdr) max_payload = data / 2 - kHdr;
    memset(r, 0, WSMBUS_RING_HDR);
    r->data_size = data;
    r->max_payload = max_payload;
    r->credit = data;
    ST_REL(&r->magic, WSMBUS_RING_MAGIC);
    return 0;
}

void wsmbus_ring_reset(void *mem)
{
    struct wsmbus_ring *r = (struct wsmbus_ring *)mem;
    ST_RLX(&r->head, 0);
    ST_RLX(&r->tail, 0);
    ST_RLX(&r->frames, 0);
    ST_RLX(&r->dropped, 0);
    ST_RLX(&r->prod_wait, 0);
    ST_RLX(&r->cons_wait, 0);
    ST_REL(&r->credit, (uint64_t)r->data_size);
}

int wsmbus_ring_attach(struct wsmbus_ring_view *v, void *mem, uint32_t total_bytes)
{
    struct wsmbus_ring *r = (struct wsmbus_ring *)mem;
    uint32_t data, maxp;
    memset(v, 0, sizeof(*v));
    if (!mem || total_bytes <= WSMBUS_RING_HDR) return WSMBUS_E_INVAL;
    if (LD_ACQ(&r->magic) != WSMBUS_RING_MAGIC) return WSMBUS_E_IO;
    data = LD_RLX(&r->data_size);
    maxp = LD_RLX(&r->max_payload);
    if (!is_pow2(data) || data < 4096 || data != total_bytes - WSMBUS_RING_HDR) return WSMBUS_E_IO;
    if (maxp == 0 || maxp > data / 2 - kHdr) return WSMBUS_E_IO;
    v->r = r;
    v->data = (uint8_t *)mem + WSMBUS_RING_HDR;
    v->size = data;
    v->max_payload = maxp;
    return 0;
}

/* Bytes the producer must reserve to publish a frame of `len` starting at head, including a skip to the start. */
static uint64_t need_bytes(uint64_t head, uint32_t size, uint32_t len, uint32_t *skip)
{
    uint32_t pos = (uint32_t)(head & (size - 1));
    uint32_t to_end = size - pos;
    uint32_t fb = wsmbus_frame_bytes(len);
    *skip = fb > to_end ? to_end : 0;
    return (uint64_t)*skip + fb;
}

static uint64_t room(const struct wsmbus_ring_view *v, uint64_t head)
{
    uint64_t tail = LD_ACQ(&v->r->tail);
    uint64_t credit = LD_ACQ(&v->r->credit);
    uint64_t lim = tail + v->size;
    if (credit < lim) lim = credit;
    if (head > lim || head < tail) return 0;   /* corrupt counters: behave as full */
    return lim - head;
}

uint32_t wsmbus_ring_writable(const struct wsmbus_ring_view *v)
{
    uint64_t head = LD_RLX(&v->r->head), avail = room(v, head);
    uint32_t pos = (uint32_t)(head & (v->size - 1)), to_end = v->size - pos;
    uint64_t best;
    /* Either the frame fits before the end, or it goes to the start after skipping to_end bytes. */
    best = avail < to_end ? avail : to_end;
    if (avail > to_end && avail - to_end > best) best = avail - to_end;
    if (best < kHdr) return 0;
    best = (best - kHdr) & ~(uint64_t)(WSMBUS_FRAME_ALIGN - 1);
    return best > v->max_payload ? v->max_payload : (uint32_t)best;
}

int wsmbus_ring_write2(struct wsmbus_ring_view *v, uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns,
                       const void *p1, uint32_t l1, const void *p2, uint32_t l2)
{
    struct wsmbus_ring *r = v->r;
    uint64_t head, need, frames;
    uint32_t skip, pos, len = l1 + l2;
    struct wsmbus_frame h;
    if (l2 > v->max_payload || l1 > v->max_payload || len > v->max_payload) return WSMBUS_E_TOOBIG;
    if (type == WSMBUS_FT_PAD) return WSMBUS_E_INVAL;
    head = LD_RLX(&r->head);
    need = need_bytes(head, v->size, len, &skip);
    if (room(v, head) < need) return WSMBUS_E_AGAIN;
    if (skip >= kHdr) {   /* PAD frame over the rest of the data area */
        struct wsmbus_frame pad;
        memset(&pad, 0, sizeof(pad));
        pad.len = skip - kHdr;
        pad.type = WSMBUS_FT_PAD;
        memcpy(v->data + (head & (v->size - 1)), &pad, kHdr);
    }
    head += skip;
    pos = (uint32_t)(head & (v->size - 1));
    frames = LD_RLX(&r->frames);
    h.len = len;
    h.type = type;
    h.flags = flags;
    h.seq = (uint32_t)frames;
    h.aux = aux;
    h.ts_ns = ts_ns;
    memcpy(v->data + pos, &h, kHdr);
    if (l1) memcpy(v->data + pos + kHdr, p1, l1);
    if (l2) memcpy(v->data + pos + kHdr + l1, p2, l2);
    ST_RLX(&r->frames, frames + 1);
    ST_REL(&r->head, head + wsmbus_frame_bytes(len));
    return 0;
}

int wsmbus_ring_write_or_drop(struct wsmbus_ring_view *v, uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns,
                              const void *p, uint32_t len)
{
    int rc = wsmbus_ring_write2(v, type, flags, aux, ts_ns, p, len, NULL, 0);
    if (rc == WSMBUS_E_AGAIN) {
        ST_RLX(&v->r->dropped, LD_RLX(&v->r->dropped) + 1);
        /* The consumer sees the gap in seq: frames counts drops too. */
        ST_RLX(&v->r->frames, LD_RLX(&v->r->frames) + 1);
        return 1;
    }
    return rc;
}

int wsmbus_ring_take_consumer_wake(struct wsmbus_ring_view *v)
{
    FULL_FENCE();   /* head store before the cons_wait load (pairs with consumer_prepare_wait) */
    if (LD_RLX(&v->r->cons_wait) && XCHG(&v->r->cons_wait, 0)) return 1;
    return 0;
}

int wsmbus_ring_producer_prepare_wait(struct wsmbus_ring_view *v, uint32_t len)
{
    uint32_t skip;
    uint64_t head = LD_RLX(&v->r->head);
    ST_RLX(&v->r->prod_wait, 1);
    FULL_FENCE();
    if (room(v, head) >= need_bytes(head, v->size, len, &skip)) {
        ST_RLX(&v->r->prod_wait, 0);
        return 0;
    }
    return 1;
}

void wsmbus_ring_set_window(struct wsmbus_ring_view *v, uint32_t window)
{
    uint64_t tail = LD_RLX(&v->r->tail);
    if (window == 0 || window > v->size) window = v->size;
    v->window = window;
    ST_REL(&v->r->credit, tail + window);
}

int wsmbus_ring_peek(struct wsmbus_ring_view *v, struct wsmbus_frame *hdr, const uint8_t **payload)
{
    struct wsmbus_ring *r = v->r;
    uint64_t tail = LD_RLX(&r->tail);
    for (;;) {
        uint64_t head = LD_ACQ(&r->head);
        uint32_t pos, to_end, fb;
        if (head == tail) {
            v->peek_next = 0;
            return 0;
        }
        if (head < tail || head - tail > v->size) return WSMBUS_E_IO;
        if (tail & (WSMBUS_FRAME_ALIGN - 1)) return WSMBUS_E_IO;
        pos = (uint32_t)(tail & (v->size - 1));
        to_end = v->size - pos;
        if (to_end < kHdr) {                 /* implicit skip (producer rule) */
            tail += to_end;
            ST_REL(&r->tail, tail);
            continue;
        }
        memcpy(hdr, v->data + pos, kHdr);    /* copy: the peer cannot change it under us after validation */
        if (hdr->type == WSMBUS_FT_PAD) {
            if (hdr->len != to_end - kHdr) return WSMBUS_E_IO;
            tail += to_end;
            ST_REL(&r->tail, tail);
            continue;
        }
        if (hdr->len > v->max_payload) return WSMBUS_E_IO;
        fb = wsmbus_frame_bytes(hdr->len);
        if (fb > to_end || tail + fb > head) return WSMBUS_E_IO;
        *payload = v->data + pos + kHdr;
        v->peek_next = tail + fb;
        return 1;
    }
}

void wsmbus_ring_consume(struct wsmbus_ring_view *v)
{
    uint64_t next = v->peek_next;
    if (!next) return;
    v->peek_next = 0;
    ST_REL(&v->r->tail, next);
    ST_REL(&v->r->credit, next + (v->window ? v->window : v->size));
}

int wsmbus_ring_read(struct wsmbus_ring_view *v, struct wsmbus_frame *hdr, void *buf, uint32_t cap, int *got_frame)
{
    const uint8_t *p;
    int rc = wsmbus_ring_peek(v, hdr, &p);
    if (got_frame) *got_frame = rc == 1;
    if (rc <= 0) return rc;
    if (buf && cap) memcpy(buf, p, hdr->len < cap ? hdr->len : cap);
    wsmbus_ring_consume(v);
    return (int)hdr->len;
}

uint64_t wsmbus_ring_queued(const struct wsmbus_ring_view *v)
{
    uint64_t head = LD_ACQ(&v->r->head), tail = LD_RLX(&v->r->tail);
    return head >= tail ? head - tail : 0;
}

int wsmbus_ring_consumer_prepare_wait(struct wsmbus_ring_view *v)
{
    ST_RLX(&v->r->cons_wait, 1);
    FULL_FENCE();
    if (LD_ACQ(&v->r->head) != LD_RLX(&v->r->tail)) {
        ST_RLX(&v->r->cons_wait, 0);
        return 0;
    }
    return 1;
}

int wsmbus_ring_take_producer_wake(struct wsmbus_ring_view *v)
{
    FULL_FENCE();
    if (LD_RLX(&v->r->prod_wait) && XCHG(&v->r->prod_wait, 0)) return 1;
    return 0;
}
