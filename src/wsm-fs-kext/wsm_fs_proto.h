/*
 * wsm_fs_proto.h - wire format between the guest kext (wsmfs client) and the QEMU device "wsm-fs-pci".
 * Shared by both sides; plain C, no dependencies beyond <stdint.h>. Little endian (x86 guest, x86 host).
 *
 * The device carries FUSE protocol messages (Linux fuse.h 7.x: struct layouts in src/wsm-virtiofs/include/wsm/fuse_abi.hpp) in
 * shared memory slots. The host side is wsmfuse.dll (src/wsm-virtiofs): FuseServer over a Windows folder. A request is
 * "a FUSE request exactly as a Linux client would write it" (fuse_in_header + arguments [+ write data]); the reply is the
 * FUSE reply (fuse_out_header + payload). So the guest client is a FUSE client; what is new is the transport (shared memory,
 * up to 32 requests in flight, 1 MiB payloads, optional polling) and the client behaviour (big requests, caches, leases).
 *
 * PCI function: vendor 0x1234, device 0x5747, class "other". NOT vendor 0x1af4 (Apple's virtio driver claims those).
 *
 *  BAR0: 4 KiB MMIO registers (64-bit little endian, 8-byte aligned; each access is a VM exit).
 *  BAR1: 128 MiB host-RAM window (64-bit prefetchable), guest-visible shared memory; accesses never exit.
 */
#ifndef WSM_FS_PROTO_H
#define WSM_FS_PROTO_H
#include <stdint.h>

#define WSMFS_PCI_VENDOR     0x1234u
#define WSMFS_PCI_DEVICE     0x5747u
#define WSMFS_PCI_PRIMARY_MATCH 0x57471234u        /* IOPCIPrimaryMatch: (device << 16) | vendor */

/* ---- BAR0 registers --------------------------------------------------------------------------------------------- */
#define WSMFS_REG_ID         0x00   /* R : 'WFSD' (0x44534657) | (version << 32); version 1 */
#define WSMFS_REG_CTRL       0x08   /* RW: bit0 ENABLE (host starts serving), bit1 IRQ_ON_COMPLETE (raise the interrupt when a
                                       *     slot becomes DONE), bit2 HOST_POLL (a host thread scans slots continuously, so
                                       *     the guest need not ring the doorbell: no VM exit per request) */
#define WSMFS_REG_DOORBELL   0x10   /* W : any value: host scans all slots now (not needed with HOST_POLL) */
#define WSMFS_REG_IRQ_STATUS 0x18   /* R : bit0 = completion interrupt pending;  W: write 1 to acknowledge */
#define WSMFS_REG_NSLOTS     0x20   /* R : number of slots */
#define WSMFS_REG_SLOT_SIZE  0x28   /* R : bytes per slot (WSMFS_SLOT_SIZE) */
#define WSMFS_REG_SLOT_BASE  0x30   /* R : offset of slot 0 inside BAR1 */
#define WSMFS_REG_EPOCH      0x38   /* R : increments whenever the host backend is (re)started; a client that sees it change
                                       *     must drop every cache and re-send FUSE_INIT */
#define WSMFS_REG_STATS_REQS 0x40   /* R : requests served since boot */
#define WSMFS_REG_STATS_BUSY 0x48   /* R : nanoseconds the host spent inside the backend */

#define WSMFS_CTRL_ENABLE          (1u << 0)
#define WSMFS_CTRL_IRQ_ON_COMPLETE (1u << 1)
#define WSMFS_CTRL_HOST_POLL       (1u << 2)
#define WSMFS_CTRL_IRQ_IF_WANTED   (1u << 3)   /* with IRQ_ON_COMPLETE: raise the interrupt only for slots whose hdr.flags has
                                                  * WSMFS_SLOT_F_WANT_IRQ (the guest sets it just before it sleeps; see below) */
#define WSMFS_SLOT_F_WANT_IRQ      (1u << 0)

/* ---- BAR1 slot layout --------------------------------------------------------------------------------------------
 * BAR1 [0, 4096)            reserved (zero)
 * BAR1 [SLOT_BASE + i*SLOT_SIZE ...] slot i, i in [0, NSLOTS):
 *      +0                       struct wsmfs_slot_hdr (4096 bytes reserved)
 *      +WSMFS_REQ_OFF           request area,  WSMFS_REQ_MAX bytes  (guest writes)
 *      +WSMFS_RSP_OFF           response area, WSMFS_RSP_MAX bytes  (host writes)
 */
#define WSMFS_NSLOTS         32u
#define WSMFS_REQ_MAX        (1024u * 1024u + 64u * 1024u)    /* fuse_in_header + args + up to 1 MiB of write data */
#define WSMFS_RSP_MAX        (1024u * 1024u + 64u * 1024u)    /* fuse_out_header + up to 1 MiB of read data / dirents */
#define WSMFS_HDR_SIZE       4096u
#define WSMFS_REQ_OFF        WSMFS_HDR_SIZE
#define WSMFS_RSP_OFF        (WSMFS_REQ_OFF + WSMFS_REQ_MAX)
#define WSMFS_SLOT_SIZE      (WSMFS_RSP_OFF + WSMFS_RSP_MAX)   /* 2,236,416 bytes */
#define WSMFS_SLOT_BASE      4096u
#define WSMFS_BAR1_SIZE      (128u * 1024u * 1024u)

enum wsmfs_slot_state {          /* wsmfs_slot_hdr.state */
    WSMFS_SLOT_FREE      = 0,    /* owned by the guest allocator */
    WSMFS_SLOT_SUBMITTED = 1,    /* guest -> host: request is complete in the request area */
    WSMFS_SLOT_BUSY      = 2,    /* host is working on it */
    WSMFS_SLOT_DONE      = 3,    /* host -> guest: response is complete in the response area */
};

struct wsmfs_slot_hdr {
    volatile uint32_t state;     /* the only field written by both sides; see ordering rule */
    uint32_t req_len;            /* bytes valid in the request area (guest, before SUBMITTED) */
    uint32_t rsp_cap;            /* bytes the guest can accept in the response area (<= WSMFS_RSP_MAX) */
    uint32_t rsp_len;            /* bytes the host wrote (host, before DONE); 0 = no reply (FORGET etc.) */
    uint64_t tag;                /* guest cookie, never interpreted by the host */
    uint32_t flags;              /* reserved, 0 */
    uint32_t pad;
};

/*
 * Ordering rule (x86-64 is TSO, but use real barriers / atomics anyway):
 *   guest: write request bytes, req_len, rsp_cap, tag; store-release state = SUBMITTED; then (unless HOST_POLL) write DOORBELL.
 *   host : load-acquire state == SUBMITTED; CAS to BUSY; run the backend; write response bytes, rsp_len; store-release state = DONE;
 *          then, if CTRL.IRQ_ON_COMPLETE, raise the interrupt (level, cleared by writing 1 to IRQ_STATUS).
 *   guest: sees DONE (by polling the slot state or from the interrupt), reads the response, then store-release state = FREE.
 * IRQ_IF_WANTED handshake (no lost wakeups): guest, after spinning without success: store flags |= WANT_IRQ; full barrier; re-check
 * state; only if still not DONE go to sleep. host: store-release state = DONE; full barrier; if (flags & WANT_IRQ) raise the interrupt.
 * The guest clears WANT_IRQ when it frees the slot.
 * A slot is only ever touched by the side that owns it in the current state. The guest allocates slots (any free-list scheme).
 * Requests may complete out of order. A request with no reply (FUSE_FORGET / BATCH_FORGET / INTERRUPT) still goes DONE with rsp_len 0.
 */

/* ---- invalidation ring (host -> guest) ------------------------------------------------------------------------------
 * BAR1 [WSMFS_NOTIFY_OFF, WSMFS_NOTIFY_OFF + WSMFS_NOTIFY_SIZE) is a single-producer (host) / single-consumer (guest) ring that tells the
 * guest which cached names/attributes are stale because something changed ON WINDOWS (ReadDirectoryChangesW). The guest MUST drain it before
 * it trusts any cached attribute, name or directory listing (a plain read of two 32-bit words when the ring is empty: no VM exit), so cache
 * lifetimes can be long without losing coherence. Changes made through this very channel are not announced (the guest already knows).
 *   hdr.head   : next entry index to write (host, free-running u32)   hdr.tail : next entry index to read (guest, free-running u32)
 *   hdr.epoch  : copy of REG_EPOCH at ring init;  hdr.overflow: host sets 1 when it dropped entries (ring was full): guest drops ALL caches, then writes 0.
 *   entry i lives at entries[i % WSMFS_NOTIFY_ENTRIES]; ordering: host writes the entry, store-release head; guest load-acquire head, reads entries, store-release tail.
 */
#define WSMFS_NOTIFY_OFF      2048u
#define WSMFS_NOTIFY_ENTRIES  15u            /* 15 * 128 + 64 header = 1984 bytes: fits [2048, 4096) with room */
#define WSMFS_NOTIFY_NAME_MAX 96u
enum wsmfs_notify_kind {
    WSMFS_NOTIFY_INODE = 1,   /* attributes (and cached data) of `nodeid` are stale */
    WSMFS_NOTIFY_ENTRY = 2,   /* the name `name` inside directory `nodeid` was added/removed/renamed: drop that name-cache entry and the directory's listing */
    WSMFS_NOTIFY_ALL   = 3,   /* anything may have changed: drop every cache */
};
struct wsmfs_notify {         /* 128 bytes */
    uint32_t kind;
    uint32_t name_len;        /* for ENTRY: UTF-8 bytes of name (no NUL) */
    uint64_t nodeid;
    uint8_t  name[WSMFS_NOTIFY_NAME_MAX];
    uint8_t  pad[16];
};
struct wsmfs_notify_ring {    /* at BAR1 + WSMFS_NOTIFY_OFF */
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile uint32_t overflow;
    uint32_t epoch;
    uint8_t  pad[48];
    struct wsmfs_notify entries[WSMFS_NOTIFY_ENTRIES];
};
#endif /* WSM_FS_PROTO_H */
