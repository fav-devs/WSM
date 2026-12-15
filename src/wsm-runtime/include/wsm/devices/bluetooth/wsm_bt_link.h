/*
 * wsm_bt_link.h - the HCI link between QEMU's wsm-bt USB Bluetooth dongle and wsmd's controller emulator
 * (docs/virtual-devices.md, "Bluetooth"). A named Windows section "Local\WSM.Bt.<name>.shm" made by wsmd before the VM
 * starts, plus two auto-reset events used as doorbells:
 *   "Local\WSM.Bt.<name>.ctrl"   QEMU sets it after pushing to h2c (wsmd's thread wakes up)
 *   "Local\WSM.Bt.<name>.dev"    wsmd sets it after pushing to c2h (QEMU's main loop wakes up)
 *
 *   [header 4 KiB][h2c ring: ring_bytes][c2h ring: ring_bytes]
 *
 * h2c carries what macOS sends to its controller (HCI commands from the control endpoint, ACL from bulk OUT); c2h what
 * the controller sends back (events for the interrupt endpoint, ACL for bulk IN). Each ring is single producer / single
 * consumer and holds whole H4 packets as records:
 *     uint32 word = len | type << 16      then len bytes, padded to 4
 * type is the H4 indicator (1 command, 2 ACL, 3 SCO, 4 event); type 0 is padding: the rest of the ring up to its end is
 * skipped, so a record is never split. head and tail are free-running byte counters (unsigned wrap).
 *
 * Plain C, header-only: used by packaging/qemu/wsm-bt (add-to-tree.sh copies it next to wsm-bt.c) and the Linux tests.
 * The functions use GCC/Clang atomics; MSVC code (wsmd) uses bt_link.hpp, which does the same with std::atomic_ref.
 * Everything in the section is untrusted by both sides: every length is checked before use.
 */
#ifndef WSM_BT_LINK_H
#define WSM_BT_LINK_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define WSMBT_MAGIC 0x4C54424Du      /* 'MBTL' */
#define WSMBT_VERSION 1u
#define WSMBT_HDR 4096u
#define WSMBT_RING_BYTES 65536u      /* per direction; a power of two */
#define WSMBT_MAX_PACKET 1280u       /* largest H4 payload carried (ACL 1021 + 4, command 3 + 255, event 2 + 255) */

#define WSMBT_PAD 0u
#define WSMBT_CMD 1u
#define WSMBT_ACL 2u
#define WSMBT_SCO 3u
#define WSMBT_EVT 4u

#define WSMBT_H2C 0                  /* ring indices */
#define WSMBT_C2H 1

struct wsmbt_ring_idx {
    uint32_t head;                   /* producer: bytes written (free running) */
    uint32_t pad0[15];
    uint32_t tail;                   /* consumer: bytes read */
    uint32_t pad1[15];
};

struct wsmbt_hdr {
    uint32_t magic, version;
    uint32_t ring_bytes;             /* WSMBT_RING_BYTES */
    uint32_t flags;                  /* reserved, 0 */
    uint8_t  bd_addr[6];             /* the controller's address (little endian, as in HCI); QEMU shows it as the serial */
    uint16_t reserved0;
    uint32_t ctrl_alive;             /* wsmd bumps it every second while its controller runs */
    uint32_t dev_alive;              /* QEMU bumps it every second while the device exists */
    uint32_t dev_resets;             /* QEMU: USB resets of the dongle (wsmd drops packets queued for the old session) */
    uint32_t dropped_h2c;            /* QEMU: packets it could not queue (ring full) */
    uint32_t dropped_c2h;            /* wsmd: packets it could not queue */
    /* QEMU, for diagnosis (what macOS's USB side did; 0 in devices that predate them): */
    uint32_t usb_cmds;               /* HCI commands taken from the control endpoint */
    uint32_t usb_stalls;             /* control requests the device refused (STALL) */
    uint32_t last_stall[2];          /* the last refused request's setup packet: bmRequestType, bRequest, wValue (lo);
                                        wIndex, wLength (hi), little endian */
    uint32_t usb_config;             /* the configuration macOS selected (0 = never configured) */
    uint32_t reserved[16];
    struct wsmbt_ring_idx ring[2];   /* WSMBT_H2C, WSMBT_C2H */
};

static inline uint64_t wsmbt_total_bytes(uint32_t ring_bytes) { return WSMBT_HDR + 2ull * ring_bytes; }
static inline uint8_t *wsmbt_ring_data(void *base, uint32_t ring_bytes, int dir)
{
    return (uint8_t *)base + WSMBT_HDR + (uint64_t)(dir ? 1 : 0) * ring_bytes;
}
static inline uint32_t wsmbt_record_bytes(uint32_t len) { return 4u + ((len + 3u) & ~3u); }

#if defined(__GNUC__) || defined(__clang__)
#define WSMBT_LD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define WSMBT_ST(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

/* The ring size of a mapped section, or 0 if the header is not valid for `size` bytes. */
static inline uint32_t wsmbt_check(const void *base, uint64_t size)
{
    const struct wsmbt_hdr *h = (const struct wsmbt_hdr *)base;
    uint32_t rb;
    if (size < WSMBT_HDR || WSMBT_LD(&h->magic) != WSMBT_MAGIC || h->version != WSMBT_VERSION) return 0;
    rb = h->ring_bytes;
    if (rb < 4096u || (rb & (rb - 1u)) || wsmbt_total_bytes(rb) > size) return 0;
    return rb;
}

/* Producer: queue one packet. Returns 0, or -1 if it does not fit now (ring full) or is invalid. */
static inline int wsmbt_push(void *base, int dir, uint8_t type, const uint8_t *data, uint32_t len)
{
    struct wsmbt_hdr *h = (struct wsmbt_hdr *)base;
    struct wsmbt_ring_idx *r = &h->ring[dir ? 1 : 0];
    uint32_t rb = h->ring_bytes, head = r->head, tail = WSMBT_LD(&r->tail);
    uint32_t need = wsmbt_record_bytes(len), off = head & (rb - 1u), to_end = rb - off, used = head - tail;
    uint8_t *d = wsmbt_ring_data(base, rb, dir);
    uint32_t word;
    if (type == WSMBT_PAD || len == 0 || len > WSMBT_MAX_PACKET || used > rb) return -1;
    if (to_end < need) {                       /* pad to the end, then start over at 0 */
        if (rb - used < to_end + need) return -1;
        word = 0;
        memcpy(d + off, &word, 4);
        head += to_end;
        off = 0;
    } else if (rb - used < need) {
        return -1;
    }
    word = len | (uint32_t)type << 16;
    memcpy(d + off, &word, 4);
    memcpy(d + off + 4, data, len);
    WSMBT_ST(&r->head, head + need);
    return 0;
}

/* Consumer: take the next packet into out (cap bytes). Returns its length, 0 if the ring is empty, -1 if the ring is
   corrupt (the consumer then skips everything queued) or the packet is larger than cap (it is dropped). */
static inline int32_t wsmbt_pop(void *base, int dir, uint8_t *type, uint8_t *out, uint32_t cap)
{
    struct wsmbt_hdr *h = (struct wsmbt_hdr *)base;
    struct wsmbt_ring_idx *r = &h->ring[dir ? 1 : 0];
    uint32_t rb = h->ring_bytes, tail = r->tail, head = WSMBT_LD(&r->head);
    const uint8_t *d = wsmbt_ring_data(base, rb, dir);
    for (;;) {
        uint32_t avail = head - tail, off = tail & (rb - 1u), word, len, t, rec;
        if (avail == 0) return 0;
        if (avail > rb || (off & 3u) || avail < 4u) {
            WSMBT_ST(&r->tail, head);
            return -1;
        }
        memcpy(&word, d + off, 4);
        len = word & 0xFFFFu;
        t = (word >> 16) & 0xFFu;
        if (t == WSMBT_PAD) {
            if (rb - off > avail) {
                WSMBT_ST(&r->tail, head);
                return -1;
            }
            tail += rb - off;
            continue;
        }
        rec = wsmbt_record_bytes(len);
        if (len == 0 || len > WSMBT_MAX_PACKET || rec > rb - off || rec > avail) {
            WSMBT_ST(&r->tail, head);
            return -1;
        }
        if (len > cap) {
            WSMBT_ST(&r->tail, tail + rec);
            return -1;
        }
        memcpy(out, d + off + 4, len);
        *type = (uint8_t)t;
        WSMBT_ST(&r->tail, tail + rec);
        return (int32_t)len;
    }
}

/* Type of the next packet without taking it: 0 = empty, WSMBT_CORRUPT = the ring is corrupt (wsmbt_pop skips it). */
#define WSMBT_CORRUPT 0xFFu
static inline uint8_t wsmbt_peek_type(void *base, int dir)
{
    struct wsmbt_hdr *h = (struct wsmbt_hdr *)base;
    struct wsmbt_ring_idx *r = &h->ring[dir ? 1 : 0];
    uint32_t rb = h->ring_bytes, tail = r->tail, head = WSMBT_LD(&r->head);
    const uint8_t *d = wsmbt_ring_data(base, rb, dir);
    uint32_t avail = head - tail, off = tail & (rb - 1u), word, t;
    if (avail == 0) return 0;
    if (avail < 4u || avail > rb || (off & 3u)) return WSMBT_CORRUPT;
    memcpy(&word, d + off, 4);
    if (((word >> 16) & 0xFFu) == WSMBT_PAD) {
        if (rb - off > avail) return WSMBT_CORRUPT;
        if (rb - off == avail) return 0;            /* only padding so far */
        memcpy(&word, d, 4);
    }
    t = (word >> 16) & 0xFFu;
    return t == WSMBT_PAD ? WSMBT_CORRUPT : (uint8_t)t;
}

/* Free bytes for the producer of `dir` (an upper bound for one record is that minus 4 and padding). */
static inline uint32_t wsmbt_free(void *base, int dir)
{
    struct wsmbt_hdr *h = (struct wsmbt_hdr *)base;
    struct wsmbt_ring_idx *r = &h->ring[dir ? 1 : 0];
    uint32_t used = WSMBT_LD(&r->head) - WSMBT_LD(&r->tail);
    return used > h->ring_bytes ? 0 : h->ring_bytes - used;
}

/* Creator (wsmd, before QEMU starts; the Linux tests): lay out a fresh link. */
static inline void wsmbt_init(void *base, uint32_t ring_bytes, const uint8_t bd_addr[6])
{
    struct wsmbt_hdr *h = (struct wsmbt_hdr *)base;
    memset(base, 0, (size_t)wsmbt_total_bytes(ring_bytes));
    h->version = WSMBT_VERSION;
    h->ring_bytes = ring_bytes;
    memcpy(h->bd_addr, bd_addr, 6);
    WSMBT_ST(&h->magic, WSMBT_MAGIC);
}
#endif /* __GNUC__ || __clang__ */

#ifdef __cplusplus
static_assert(sizeof(struct wsmbt_ring_idx) == 128, "ring index");
static_assert(offsetof(struct wsmbt_hdr, ring) == 128, "ring indices on their own cache lines");
static_assert(sizeof(struct wsmbt_hdr) <= WSMBT_HDR, "header");
#endif
#endif /* WSM_BT_LINK_H */
