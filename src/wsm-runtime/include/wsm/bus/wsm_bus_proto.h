/*
 * wsm_bus_proto.h - wire contract of the WSM bus (docs/wsm-bus.md). Shared, byte for byte, by:
 *   - the QEMU device "wsm-bus-pci"            packaging/qemu/wsm-bus/wsm-bus-pci.c
 *   - the host service library (C++)           src/wsm-runtime/include/wsm/bus/ (*.hpp)
 *   - the guest kext + C core + user library   src/wsm-guest-agent/bus/
 * Plain C99, no dependency beyond <stdint.h>. Little endian on both sides (x86-64 host, x86-64 guest).
 *
 * The bus is a sibling of wsm-fs-pci (src/wsm-fs-kext/wsm_fs_proto.h): same idea (a 4 KiB MMIO register BAR plus a big
 * host-RAM BAR that both sides read and write without VM exits), different payload: instead of 32 request/response slots it
 * carries up to 64 CHANNELS, each a pair of single-producer/single-consumer byte rings of framed messages, with credits.
 * wsm-fs-pci is not changed by any of this.
 *
 * PCI function: vendor 0x1234, device 0x5748, class "other" (wsm-fs-pci is 0x5747, the probe device 0x5746).
 *
 *  BAR0: 4 KiB MMIO registers (64-bit, 8-byte aligned). Every access is a VM exit (~15 us measured): only the doorbell and
 *        interrupt acknowledge are touched at run time, and the doorbell only when the host side said it is asleep.
 *  BAR1: shared memory (default 64 MiB, a power of two). On the host it is a named Windows section that QEMU creates and that
 *        the host service (wsmd's device host) maps too, so the rings are served OUTSIDE QEMU (see docs/wsm-bus.md, "Why a
 *        named section"). Layout below; the host service formats it, the guest only reads the layout.
 */
#ifndef WSM_BUS_PROTO_H
#define WSM_BUS_PROTO_H
#include <stdint.h>

#define WSMBUS_PCI_VENDOR        0x1234u
#define WSMBUS_PCI_DEVICE        0x5748u
#define WSMBUS_PCI_PRIMARY_MATCH 0x57481234u   /* IOPCIPrimaryMatch: (device << 16) | vendor */

#define WSMBUS_PROTO_MAJOR 1u   /* incompatible changes bump this; peers with different majors refuse each other */
#define WSMBUS_PROTO_MINOR 0u   /* additive changes (new message types, new feature bits) bump this */

/* ---- BAR0 registers --------------------------------------------------------------------------------------------- */
#define WSMBUS_REG_ID         0x00  /* R : 'WBUS' (0x53554257) | (device version << 32); version 1 */
#define WSMBUS_REG_CTRL       0x08  /* RW: bit0 ENABLE (guest driver is up), bit1 IRQ_ENABLE */
#define WSMBUS_REG_DOORBELL   0x10  /* W : guest -> host kick; value = channel index, or WSMBUS_DOORBELL_ALL */
#define WSMBUS_REG_IRQ_STATUS 0x18  /* R : bit0 = interrupt pending;  W: write 1 to acknowledge (INTx deassert) */
#define WSMBUS_REG_SHM_SIZE   0x20  /* R : bytes in BAR1 */
#define WSMBUS_REG_HOST_LINK  0x28  /* R : 1 while shm_hdr.host_state == READY (convenience for debugging with ioreg) */
#define WSMBUS_REG_STAT_DOORB 0x30  /* R : doorbells rung since reset */
#define WSMBUS_REG_STAT_IRQS  0x38  /* R : interrupts raised since reset */

#define WSMBUS_ID_MAGIC       0x53554257u
#define WSMBUS_ID_VERSION     1u
#define WSMBUS_CTRL_ENABLE    (1u << 0)
#define WSMBUS_CTRL_IRQ_ENABLE (1u << 1)
#define WSMBUS_DOORBELL_ALL   0xFFFFFFFFu

/* ---- BAR1 layout ------------------------------------------------------------------------------------------------
 *   [0, 4096)                 struct wsmbus_shm_hdr
 *   [4096, 4096 + 64*128)     channel table: struct wsmbus_chan_desc[WSMBUS_MAX_CHANNELS]
 *   [WSMBUS_HEAP_OFF, size)   channel regions, each page aligned: [h2g ring][g2h ring] (ring = header + data)
 * Channel 0 is the CONTROL channel; it always exists once the host has formatted the section.
 */
#define WSMBUS_SHM_MAGIC      0x48534257u   /* 'WBSH' */
#define WSMBUS_LAYOUT_VERSION 1u
#define WSMBUS_MAX_CHANNELS   64u
#define WSMBUS_TABLE_OFF      4096u
#define WSMBUS_HEAP_OFF       16384u
#define WSMBUS_PAGE           4096u
#define WSMBUS_CONTROL_CHAN   0u
#define WSMBUS_CONTROL_RING   (64u * 1024u)  /* data bytes per direction of the control channel */

enum wsmbus_peer_state {
    WSMBUS_PEER_ABSENT = 0,
    WSMBUS_PEER_READY  = 1,   /* attached, rings valid, will answer HELLO */
    WSMBUS_PEER_GONE   = 2,   /* detached cleanly; the other side treats every channel as closed */
};

struct wsmbus_shm_hdr {
    uint32_t magic;                    /* WSMBUS_SHM_MAGIC, written LAST by the host when formatting (store-release) */
    uint16_t layout_version;           /* WSMBUS_LAYOUT_VERSION */
    uint16_t hdr_size;                 /* sizeof(struct wsmbus_shm_hdr) */
    uint64_t shm_size;
    volatile uint32_t host_epoch;      /* +1 on every host-service attach (a new format); the guest restarts its side when it changes */
    volatile uint32_t host_state;      /* enum wsmbus_peer_state */
    volatile uint32_t guest_epoch;     /* +1 every time the guest driver starts */
    volatile uint32_t guest_state;     /* enum wsmbus_peer_state */
    uint32_t nchannels;                /* entries in the table (WSMBUS_MAX_CHANNELS) */
    uint32_t table_off;                /* WSMBUS_TABLE_OFF */
    uint64_t heap_off;                 /* WSMBUS_HEAP_OFF */
    uint64_t heap_size;
    /* Pending bits: bit c = "look at channel c" (data, credit or state changed). Set by the producer side with an atomic OR,
       taken by the consumer side with an atomic exchange(0). Saves scanning 64 channels on every wake-up. */
    volatile uint64_t h2g_pending;     /* host -> guest */
    volatile uint64_t g2h_pending;     /* guest -> host */
    /* Wake-up handshake (same rule as wsm-fs IRQ_IF_WANTED): a side that is about to sleep stores 1, issues a full barrier,
       re-checks its pending word, and only then sleeps. The other side sets pending, full barrier, and signals only if the
       flag is 1 (and clears it). guest_want_irq: host must raise the interrupt. host_want_doorbell: guest must write DOORBELL. */
    volatile uint32_t guest_want_irq;
    volatile uint32_t host_want_doorbell;
    uint64_t host_clock_ns_at_format;  /* informational */
    uint8_t  reserved[4096 - 88];
};

enum wsmbus_chan_state {
    WSMBUS_CH_FREE      = 0,   /* unused table entry */
    WSMBUS_CH_ANNOUNCED = 1,   /* host offers a device on this channel; rings allocated, not in use */
    WSMBUS_CH_OPEN      = 2,   /* guest opened it (OPEN / OPEN_ACK exchanged); both rings live */
    WSMBUS_CH_CLOSING   = 3,   /* a CLOSE is in flight; producers stop, consumers drain and drop */
};

enum wsmbus_dev_class {        /* wsmbus_chan_desc.dev_class; payload protocols in wsm_bus_devices.h */
    WSMBUS_CLASS_CONTROL   = 0,
    WSMBUS_CLASS_AUDIO_OUT = 1,   /* Mac speakers  -> Windows render endpoint */
    WSMBUS_CLASS_AUDIO_IN  = 2,   /* Windows microphone -> Mac input device */
    WSMBUS_CLASS_CAMERA    = 3,   /* Windows webcam -> Mac virtual camera */
    WSMBUS_CLASS_HID       = 4,   /* Windows keyboard/mouse/gamepad -> Mac virtual HID device */
    WSMBUS_CLASS_STATUS    = 5,   /* host status for the Companion (Wi-Fi SSID/signal, battery...) */
    WSMBUS_CLASS_BLE       = 6,   /* reserved: BLE GATT bridge (study only, docs/virtual-devices.md) */
    WSMBUS_CLASS_TEST      = 15,  /* loopback / echo used by tests and `wsm bus selftest` */
};

#define WSMBUS_CHF_GUEST_ROOT_ONLY (1u << 0)  /* only a root process in the guest may open it (HID: keystrokes) */
#define WSMBUS_CHF_EXCLUSIVE       (1u << 1)  /* one guest opener at a time (all current classes set it) */

struct wsmbus_chan_desc {      /* 128 bytes; written by the host, read by the guest */
    volatile uint32_t state;   /* enum wsmbus_chan_state */
    volatile uint32_t gen;     /* +1 on every announce: messages naming another gen are stale */
    uint32_t dev_class;        /* enum wsmbus_dev_class */
    uint32_t dev_id;           /* stable id of the Windows device (hash of its instance path), 0 if none */
    uint64_t region_off;       /* BAR1 offset of the channel region, WSMBUS_PAGE aligned */
    uint32_t region_size;      /* h2g_size + g2h_size rounded up to WSMBUS_PAGE */
    uint32_t h2g_size;         /* bytes of the host->guest ring (header + data); g2h ring at region_off + h2g_size */
    uint32_t g2h_size;
    uint32_t flags;            /* WSMBUS_CHF_* */
    char     name[64];         /* UTF-8, NUL terminated: "WSM Audio (Realtek Speakers)" */
    uint8_t  reserved[24];
};

/* ---- rings --------------------------------------------------------------------------------------------------------
 * One producer, one consumer. head/tail are free-running byte counters (never wrap in practice: 2^64 bytes); the data
 * index is counter & (data_size - 1). Frames are 8-byte aligned and never straddle the end of the data area: when a frame
 * does not fit before the end, the producer writes a PAD frame over the rest (or, if fewer than sizeof(frame header) bytes
 * remain, simply skips them: the consumer applies the same rule) and starts at index 0.
 *
 * CREDITS / backpressure: `credit` is an absolute byte position written by the CONSUMER. The producer may only publish a
 * frame if head_after <= credit and head_after - tail <= data_size. A consumer that wants low latency (audio: ~20 ms queued)
 * keeps credit = tail + window; a bulk consumer keeps credit = tail + data_size. When it cannot write, the producer either
 * drops the frame (lossy streams: audio, video; counted in `dropped`) or sets prod_wait and waits for a notification.
 *
 * Ordering: producer writes frame bytes, then store-release head. Consumer load-acquire head, reads frames, then
 * store-release tail (and credit). Wake-ups use the same handshake as the header's want flags (cons_wait / prod_wait).
 */
#define WSMBUS_RING_MAGIC     0x47524257u   /* 'WBRG' */
#define WSMBUS_RING_HDR       256u
#define WSMBUS_FRAME_ALIGN    8u

struct wsmbus_ring {           /* 256 bytes, followed by data_size bytes of frames */
    /* line 0: fixed after format (host) */
    uint32_t magic;
    uint32_t data_size;        /* power of two, >= 4096 */
    uint32_t max_payload;      /* largest frame payload allowed on this ring (<= data_size / 2 - header) */
    uint32_t reserved0[13];
    /* line 1: producer-owned */
    volatile uint64_t head;
    volatile uint64_t frames;  /* frames published */
    volatile uint64_t dropped; /* frames the producer dropped for lack of space/credit */
    volatile uint32_t prod_wait;
    uint32_t reserved1[9];
    /* line 2: consumer-owned */
    volatile uint64_t tail;
    volatile uint64_t credit;
    volatile uint32_t cons_wait;
    uint32_t reserved2[11];
    /* line 3 */
    uint8_t reserved3[64];
};

struct wsmbus_frame {          /* 24 bytes, then `len` payload bytes, then padding to WSMBUS_FRAME_ALIGN */
    uint32_t len;              /* payload bytes */
    uint16_t type;             /* channel-class message type; WSMBUS_FT_PAD = skip */
    uint16_t flags;            /* WSMBUS_FF_* */
    uint32_t seq;              /* per-ring sequence number (gaps = drops) */
    uint32_t aux;              /* type-specific small value (e.g. audio frame count) */
    uint64_t ts_ns;            /* sender's monotonic clock in ns (host: QPC, guest: mach_absolute_time), see PING/PONG */
};
#define WSMBUS_FT_PAD         0xFFFFu
#define WSMBUS_FF_FIRST       (1u << 0)   /* first fragment of a message that spans several frames (camera frames) */
#define WSMBUS_FF_LAST        (1u << 1)   /* last fragment */
#define WSMBUS_FF_KEY         (1u << 2)   /* key frame / discontinuity: the consumer may resynchronise here */

/* ---- control channel (channel 0) messages: wsmbus_frame.type ---------------------------------------------------- */
enum wsmbus_ctl_type {
    WSMBUS_CTL_HELLO        = 1,   /* both: first message after attach; carries version + features */
    WSMBUS_CTL_HELLO_ACK    = 2,
    WSMBUS_CTL_DEV_ANNOUNCE = 3,   /* h->g: a device exists on channel `chan` (table entry already ANNOUNCED) */
    WSMBUS_CTL_DEV_REMOVE   = 4,   /* h->g: the device is gone (table entry FREE before this is sent) */
    WSMBUS_CTL_OPEN         = 5,   /* g->h: start using channel `chan` with these class parameters */
    WSMBUS_CTL_OPEN_ACK     = 6,   /* h->g: status 0 = rings reset and live, else negative error */
    WSMBUS_CTL_CLOSE        = 7,   /* either side */
    WSMBUS_CTL_CLOSE_ACK    = 8,
    WSMBUS_CTL_PING         = 9,   /* either side; clock sync and liveness */
    WSMBUS_CTL_PONG         = 10,
    WSMBUS_CTL_ERROR        = 11,  /* informational, never required for correctness */
};

#define WSMBUS_ROLE_HOST  1u
#define WSMBUS_ROLE_GUEST 2u

#define WSMBUS_FEAT_CLOCK_SYNC  (1ull << 0)
#define WSMBUS_FEAT_CREDITS     (1ull << 1)
#define WSMBUS_FEAT_FRAGMENTS   (1ull << 2)

struct wsmbus_ctl_hello {      /* HELLO, HELLO_ACK */
    uint16_t major, minor;
    uint32_t role;             /* WSMBUS_ROLE_* */
    uint64_t features;         /* WSMBUS_FEAT_* this side supports; the session uses the AND of both */
    uint32_t epoch;            /* sender's epoch (host_epoch / guest_epoch) */
    int32_t  status;           /* HELLO_ACK: 0 or WSMBUS_E_VERSION */
    char     agent[32];        /* "wsmd 1.4.0", "WsmBus.kext 1.0" (informational) */
};

struct wsmbus_ctl_announce {   /* DEV_ANNOUNCE; followed by desc_len bytes of class descriptor (wsm_bus_devices.h) */
    uint32_t chan, gen;
    uint32_t dev_class, dev_id;
    uint32_t flags;
    uint32_t desc_len;
    char     name[64];
};

struct wsmbus_ctl_chan {       /* DEV_REMOVE, OPEN, OPEN_ACK, CLOSE, CLOSE_ACK; OPEN may be followed by params_len bytes */
    uint32_t chan, gen;
    int32_t  status;           /* OPEN_ACK: 0 / WSMBUS_E_*; CLOSE: reason (WSMBUS_CLOSE_*) */
    uint32_t params_len;
};

struct wsmbus_ctl_ping {       /* PING: t1 only; PONG: all three */
    uint32_t id, pad;
    uint64_t t1;               /* PING sender's clock when sent */
    uint64_t t2;               /* PONG sender's clock when the PING was read */
    uint64_t t3;               /* PONG sender's clock when the PONG was written */
};

struct wsmbus_ctl_error {
    int32_t  code;
    uint32_t chan;
    char     text[120];
};

enum wsmbus_close_reason {
    WSMBUS_CLOSE_NORMAL  = 0,
    WSMBUS_CLOSE_CLIENT_DIED = 1,  /* guest process holding it exited */
    WSMBUS_CLOSE_DEVICE_GONE = 2,  /* Windows device unplugged / disabled in the Manager */
    WSMBUS_CLOSE_PROTOCOL    = 3,  /* malformed traffic */
};

/* errors (negative in status fields) */
#define WSMBUS_OK          0
#define WSMBUS_E_AGAIN    (-11)   /* ring full / no credit / nothing to read */
#define WSMBUS_E_INVAL    (-22)
#define WSMBUS_E_NOENT    (-2)    /* no such channel / device */
#define WSMBUS_E_BUSY     (-16)   /* channel already open */
#define WSMBUS_E_PERM     (-1)    /* host policy refused (device disabled in the Manager, consent denied) */
#define WSMBUS_E_STALE    (-116)  /* generation mismatch */
#define WSMBUS_E_VERSION  (-71)   /* incompatible protocol major */
#define WSMBUS_E_TOOBIG   (-27)   /* frame larger than max_payload */
#define WSMBUS_E_IO       (-5)

#ifdef __cplusplus
static_assert(sizeof(struct wsmbus_shm_hdr) == 4096, "shm hdr");
static_assert(sizeof(struct wsmbus_chan_desc) == 128, "chan desc");
static_assert(sizeof(struct wsmbus_ring) == WSMBUS_RING_HDR, "ring hdr");
static_assert(sizeof(struct wsmbus_frame) == 24, "frame hdr");
#else
typedef char wsmbus_check_hdr[(sizeof(struct wsmbus_shm_hdr) == 4096) ? 1 : -1];
typedef char wsmbus_check_desc[(sizeof(struct wsmbus_chan_desc) == 128) ? 1 : -1];
typedef char wsmbus_check_ring[(sizeof(struct wsmbus_ring) == WSMBUS_RING_HDR) ? 1 : -1];
typedef char wsmbus_check_frame[(sizeof(struct wsmbus_frame) == 24) ? 1 : -1];
#endif

#endif /* WSM_BUS_PROTO_H */
