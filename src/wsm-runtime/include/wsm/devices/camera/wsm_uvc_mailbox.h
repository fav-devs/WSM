/*
 * wsm_uvc_mailbox.h - the frame mailbox between wsmd (writer: Media Foundation capture on Windows) and QEMU's wsm-uvc
 * USB camera device (reader). A named Windows section "Local\WSM.Uvc.<name>.shm" made by wsmd before the VM starts.
 * Plain C, header-only; used by packaging/qemu/wsm-uvc/wsm-uvc.c (add-to-tree.sh copies it next to it), the Linux tests,
 * and (struct layout only) by the host feeder uvc_feed.hpp, which writes with std::atomic_ref so MSVC can build it.
 *
 *   [header 4 KiB][slot 0][slot 1][slot 2]      each slot: struct wsmuvc_slot (64 B) + slot_bytes of image
 * The writer fills the slot after `latest`, then publishes `latest`. Every slot has a sequence number that is odd while
 * the writer is in it: the reader copies the latest slot and keeps the copy only if the sequence was even and unchanged
 * (a seqlock), so a slow reader never shows a torn image - it shows the previous one.
 * The reader tells the writer what it needs: `want_format` (index into formats[], 0 = stop) is set when the Mac starts
 * streaming and cleared when it stops, so the Windows camera (and its light) is on only while a Mac app uses it.
 */
#ifndef WSM_UVC_MAILBOX_H
#define WSM_UVC_MAILBOX_H
#include <stdint.h>
#include <string.h>

#define WSMUVC_MAGIC 0x43565557u   /* 'WUVC' */
#define WSMUVC_VERSION 1u
#define WSMUVC_HDR 4096u
#define WSMUVC_SLOTS 3u
#define WSMUVC_MAX_FORMATS 16u
#define WSMUVC_FMT_MJPG 0x47504A4Du   /* 'MJPG' (same values as WSMBUS_FMT_*) */
#define WSMUVC_FMT_YUY2 0x32595559u   /* 'YUY2' */

struct wsmuvc_format {
    uint32_t fourcc;          /* MJPG or YUY2 (the formats macOS's UVC driver handles) */
    uint16_t width, height;
    uint32_t interval_100ns;  /* frame interval, UVC units: 333333 = 30 fps */
    uint32_t max_bytes;       /* largest image of this format */
};

struct wsmuvc_hdr {
    uint32_t magic, version;
    uint32_t slot_bytes;      /* image capacity of each slot */
    uint32_t nformats;
    struct wsmuvc_format formats[WSMUVC_MAX_FORMATS];   /* 1-based on the USB side: formats[i] is UVC frame i+1 */
    char     model[64];       /* shown as the USB product string */
    /* writer -> reader */
    uint32_t latest;          /* slot index of the newest complete image, or 0xFFFFFFFF none */
    uint32_t writer_state;    /* 0 idle, 1 streaming, 2 Windows refused (consent / in use / gone) */
    /* reader -> writer */
    uint32_t want_format;     /* 0 = not streaming, else 1-based index into formats[] */
    uint32_t reader_alive;    /* QEMU bumps this every second while the device exists */
};

struct wsmuvc_slot {
    uint32_t seq;             /* odd while being written */
    uint32_t format;          /* 1-based index the image is in */
    uint32_t bytes;
    uint32_t pad;
    uint64_t capture_ns;      /* Windows QPC time */
    uint8_t  reserved[40];
};

static inline uint64_t wsmuvc_total_bytes(uint32_t slot_bytes)
{
    return WSMUVC_HDR + (uint64_t)WSMUVC_SLOTS * (sizeof(struct wsmuvc_slot) + slot_bytes);
}
static inline struct wsmuvc_slot *wsmuvc_slot_at(void *base, uint32_t slot_bytes, uint32_t i)
{
    return (struct wsmuvc_slot *)((uint8_t *)base + WSMUVC_HDR + (uint64_t)i * (sizeof(struct wsmuvc_slot) + slot_bytes));
}

/* The functions below use GCC/Clang atomics (QEMU and the Linux tests); MSVC code uses uvc_feed.hpp instead. */
#if defined(__GNUC__) || defined(__clang__)
#define WSMUVC_LD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define WSMUVC_ST(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

/* Reader: copy the newest image into `out` (cap bytes). Returns its byte count, 0 if there is none or it was being
   overwritten during the copy (try again next frame), and fills *format and *capture_ns. `last_seq` avoids copying
   the same image twice: pass the value from the previous call (0 at first). Everything in the section is untrusted. */
static inline uint32_t wsmuvc_read_latest(void *base, uint64_t size, uint8_t *out, uint32_t cap, uint32_t *format,
                                          uint64_t *capture_ns, uint64_t *last_seq)
{
    const struct wsmuvc_hdr *h = (const struct wsmuvc_hdr *)base;
    uint32_t sb, i, s1, s2, n, fmt;
    struct wsmuvc_slot *s;
    uint64_t ts, key;
    if (size < WSMUVC_HDR || h->magic != WSMUVC_MAGIC || h->version != WSMUVC_VERSION) return 0;
    sb = h->slot_bytes;
    if (wsmuvc_total_bytes(sb) > size) return 0;
    i = WSMUVC_LD(&h->latest);
    if (i >= WSMUVC_SLOTS) return 0;
    s = wsmuvc_slot_at(base, sb, i);
    s1 = WSMUVC_LD(&s->seq);
    if (s1 & 1u) return 0;
    key = ((uint64_t)i << 32) | s1;
    if (key == *last_seq) return 0;
    n = s->bytes;
    fmt = s->format;
    ts = s->capture_ns;
    if (n == 0 || n > sb || n > cap) return 0;
    memcpy(out, (const uint8_t *)(s + 1), n);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    s2 = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    if (s1 != s2) return 0;
    *last_seq = key;
    *format = fmt;
    *capture_ns = ts;
    return n;
}

/* Writer: publish one image (single writer). Returns 0, or -1 if it does not fit. */
static inline int wsmuvc_write(void *base, uint32_t format, const uint8_t *img, uint32_t n, uint64_t capture_ns)
{
    struct wsmuvc_hdr *h = (struct wsmuvc_hdr *)base;
    uint32_t sb = h->slot_bytes, cur = WSMUVC_LD(&h->latest), next = cur >= WSMUVC_SLOTS ? 0 : (cur + 1) % WSMUVC_SLOTS;
    struct wsmuvc_slot *s = wsmuvc_slot_at(base, sb, next);
    if (n > sb) return -1;
    WSMUVC_ST(&s->seq, s->seq + 1);               /* odd: being written */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    s->format = format;
    s->bytes = n;
    s->capture_ns = capture_ns;
    memcpy((uint8_t *)(s + 1), img, n);
    WSMUVC_ST(&s->seq, s->seq + 1);               /* even again */
    WSMUVC_ST(&h->latest, next);
    return 0;
}

/* Writer: lay out a fresh mailbox (before QEMU starts). */
static inline void wsmuvc_init(void *base, uint32_t slot_bytes, const struct wsmuvc_format *fmts, uint32_t n, const char *model)
{
    struct wsmuvc_hdr *h = (struct wsmuvc_hdr *)base;
    memset(base, 0, (size_t)wsmuvc_total_bytes(slot_bytes));
    h->version = WSMUVC_VERSION;
    h->slot_bytes = slot_bytes;
    h->nformats = n > WSMUVC_MAX_FORMATS ? WSMUVC_MAX_FORMATS : n;
    memcpy(h->formats, fmts, h->nformats * sizeof(*fmts));
    strncpy(h->model, model ? model : "WSM Camera", sizeof(h->model) - 1);
    h->latest = 0xFFFFFFFFu;
    WSMUVC_ST(&h->magic, WSMUVC_MAGIC);
}
#endif /* __GNUC__ || __clang__ */

#ifdef __cplusplus
static_assert(sizeof(struct wsmuvc_slot) == 64, "slot header");
static_assert(sizeof(struct wsmuvc_hdr) <= WSMUVC_HDR, "header");
#endif
#endif
