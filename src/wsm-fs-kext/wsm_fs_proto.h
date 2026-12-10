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

/* =====================================================================================================================
 * REVERSE CHANNEL (version 1): Windows issues file-system requests, the Mac answers ("macfs", docs/mac-in-windows.md).
 *
 * Everything above is unchanged; REG_ID stays version 1 so older kexts keep working. A device built with rev=on reports
 * FEATURES bit REVERSE and keeps the tail of BAR1, [WSMFS_REV_OFF, WSMFS_REV_OFF + WSMFS_REV_SIZE), as the reverse region.
 * On Windows that region is a named file mapping (default "Local\WSM-MacFS") that QEMU maps into BAR1, so the Windows
 * client process (wsm-macfs.exe) and the Mac daemon (wsm-macfsd, through the kext's user client) share the same pages: no
 * copy through QEMU. QEMU itself only initialises the geometry, forwards doorbells and raises the interrupt.
 *
 * Roles: HOST = the Windows client (it allocates slots, produces requests, consumes replies and change events);
 *        GUEST = the Mac daemon (it consumes requests, produces replies and change events). QEMU is "the device".
 * Payloads are FUSE messages exactly as in the forward direction (fuse_in_header + args [+ write data] ->
 * fuse_out_header + payload, Linux errno values), plus the WSM opcodes in WSMFS_REV_OP_* negotiated by FUSE_INIT.
 * ===================================================================================================================== */
#define WSMFS_REG_FEATURES   0x50   /* R : WSMFS_FEAT_* (0 on devices without these registers: reads of unknown registers give 0) */
#define WSMFS_REG_RCTRL      0x58   /* RW: WSMFS_RCTRL_*; the guest's user client sets IRQ while a daemon is attached */
#define WSMFS_REG_RDOORBELL  0x60   /* W : guest -> host: "I posted replies or events and you said you were sleeping" */
#define WSMFS_REG_ROFF       0x68   /* R : offset of the reverse region inside BAR1 (WSMFS_REV_OFF), 0 if absent */
#define WSMFS_REG_RSIZE      0x70   /* R : size of the reverse region (WSMFS_REV_SIZE), 0 if absent */

#define WSMFS_FEAT_REVERSE   (1u << 0)
#define WSMFS_RCTRL_IRQ      (1u << 0)   /* raise the interrupt (IRQ_STATUS bit REV) when the host wakes the guest */
/* IRQ_STATUS bits. Writing IRQ_STATUS clears the bits that are 1 in the written value (write-1-to-clear), so the old
 * "write 1" acknowledge clears exactly the forward bit. The REV bit is only ever raised while RCTRL.IRQ is set. */
#define WSMFS_IRQ_FWD        (1u << 0)
#define WSMFS_IRQ_REV        (1u << 1)

#define WSMFS_REV_OFF        (72u * 1024u * 1024u)    /* after the forward slots, which end at ~68.3 MiB */
#define WSMFS_REV_SIZE       (56u * 1024u * 1024u)    /* to the end of BAR1 */
#define WSMFS_REV_MAGIC      0x53565257u              /* 'WRVS' */
#define WSMFS_REV_VERSION    1u

/* Layout inside the reverse region (offsets from its start). */
#define WSMFS_REV_HDR_OFF       0u        /* struct wsmfs_rev_hdr, 4 KiB */
#define WSMFS_REV_SQ_OFF        4096u     /* struct wsmfs_rev_ring: requests, host -> guest */
#define WSMFS_REV_CQ_OFF        8192u     /* struct wsmfs_rev_ring: replies,  guest -> host */
#define WSMFS_REV_EVH_OFF       12288u    /* struct wsmfs_rev_evring: change events, guest -> host */
#define WSMFS_REV_EV_OFF        16384u    /* WSMFS_REV_EV_ENTRIES x struct wsmfs_rev_event */
#define WSMFS_REV_EV_ENTRIES    256u
#define WSMFS_REV_EV_PATH_MAX   1000u
#define WSMFS_REV_RING_ENTRIES  64u       /* power of two and >= WSMFS_REV_NSLOTS: the SQ and CQ can never be full */
#define WSMFS_REV_NSLOTS        24u
#define WSMFS_REV_SLOT_BASE     (1024u * 1024u)
#define WSMFS_REV_SLOT_SIZE     WSMFS_SLOT_SIZE    /* same geometry as a forward slot: 4 KiB header, REQ_MAX, RSP_MAX */
#define WSMFS_REV_REQ_OFF       WSMFS_REQ_OFF
#define WSMFS_REV_RSP_OFF       WSMFS_RSP_OFF
#define WSMFS_REV_REQ_MAX       WSMFS_REQ_MAX
#define WSMFS_REV_RSP_MAX       WSMFS_RSP_MAX
#define WSMFS_REV_CONFIG_MAX    2048u

/* Session header. Each field has exactly one writer, named in the comment; the other side only reads it. */
struct wsmfs_rev_hdr {
    /* +0: geometry, written by the device when it creates the region (and at every device reset); constant otherwise */
    uint32_t magic;                 /* WSMFS_REV_MAGIC; anything else: no reverse channel */
    uint32_t version;               /* WSMFS_REV_VERSION */
    uint32_t region_size;           /* WSMFS_REV_SIZE */
    uint32_t nslots;                /* WSMFS_REV_NSLOTS */
    uint32_t slot_size;             /* WSMFS_REV_SLOT_SIZE */
    uint32_t slot_base;             /* WSMFS_REV_SLOT_BASE */
    uint32_t ring_entries;          /* WSMFS_REV_RING_ENTRIES */
    uint32_t ev_entries;            /* WSMFS_REV_EV_ENTRIES */
    volatile uint32_t dev_epoch;    /* device: +1 at every device reset (the guest rebooted: whatever answered before is gone) */
    volatile uint32_t qemu_pid;     /* device: Windows process id of QEMU (the host watches it to notice a stopped VM) */
    uint32_t pad0[6];
    /* +64: host fields */
    volatile uint32_t host_epoch;   /* host: +1 whenever the host (re)attaches; never 0 while attached */
    volatile uint32_t host_ack;     /* host: the guest_epoch the rings were last reset for */
    volatile uint32_t ready;        /* host: 1 = rings and slots were reset for (host_epoch, host_ack); 0 while resetting */
    volatile uint32_t host_sleeping;/* host: 1 = blocked on its event; a guest that posts must then write RDOORBELL */
    volatile uint64_t host_heartbeat; /* host: +1 at least every 500 ms while attached */
    volatile uint32_t config_gen;   /* host: +1 after config[] was rewritten */
    uint32_t host_flags;            /* host: reserved, 0 */
    uint32_t pad1[8];
    /* +128: guest fields */
    volatile uint32_t guest_epoch;  /* guest: a new random non-zero value at every daemon start; the device zeroes it at reset */
    volatile uint32_t guest_ack;    /* guest: the host_epoch it is quiescent for: it touches no slot and no ring after storing
                                     * this until the session is valid again (see the session rule below) */
    volatile uint32_t guest_sleeping; /* guest: 1 = blocked in the kernel; a host that posts must then wake it (interrupt) */
    volatile uint32_t guest_status; /* guest: WSMFS_REV_GS_* */
    volatile uint64_t guest_heartbeat; /* guest: +1 at least every 500 ms while the daemon runs */
    volatile uint32_t guest_config_gen; /* guest: the config_gen it applied last */
    uint32_t guest_pid;             /* guest: daemon pid (informational) */
    uint32_t pad2[8];
    /* +192 */
    uint8_t  pad3[64];
    /* +256: guest_info, NUL-terminated UTF-8 written by the guest: "wsm-macfsd <version>" plus a short summary */
    char     guest_info[256];
    /* +512: guest_msg, NUL-terminated UTF-8 written by the guest: a problem the owner must act on ("" = none) */
    char     guest_msg[512];
    /* +1024 */
    uint8_t  pad4[1024];
    /* +2048: config, NUL-terminated UTF-8 written by the host (key=value lines, docs/mac-in-windows.md) */
    char     config[WSMFS_REV_CONFIG_MAX];
};

#define WSMFS_REV_GS_SERVING     (1u << 0)   /* the daemon answers requests */
#define WSMFS_REV_GS_NEED_FDA    (1u << 1)   /* macOS privacy control: the daemon lacks Full Disk Access (protected folders fail) */
#define WSMFS_REV_GS_NO_USER     (1u << 2)   /* nobody is logged in to the Mac and no user is configured: only "/" is served read-only */
#define WSMFS_REV_GS_CONFIG_BAD  (1u << 3)   /* config[] has errors (guest_msg says which) */

/* Single-producer / single-consumer ring of slot references. entry = ((uint64_t)seq << 32) | slot. */
struct wsmfs_rev_ring {
    volatile uint32_t head;         /* producer: next index to write (free-running u32) */
    uint32_t pad0[15];
    volatile uint32_t tail;         /* consumer: next index to read (free-running u32) */
    uint32_t pad1[15];
    volatile uint64_t entries[WSMFS_REV_RING_ENTRIES];   /* entry i lives at entries[i % WSMFS_REV_RING_ENTRIES] */
};

enum wsmfs_rev_slot_state {         /* wsmfs_rev_slot_hdr.state: informational and for validation; ownership follows the rings */
    WSMFS_REV_FREE      = 0,        /* host owns it */
    WSMFS_REV_SUBMITTED = 1,        /* host -> guest: request complete; its {slot, seq} is (or was) in the SQ */
    WSMFS_REV_BUSY      = 2,        /* guest works on it */
    WSMFS_REV_DONE      = 3,        /* guest -> host: reply complete; its {slot, seq} is (or was) in the CQ */
};

struct wsmfs_rev_slot_hdr {         /* at slot + 0 (the rest of the 4 KiB header is reserved) */
    volatile uint32_t state;
    uint32_t seq;                   /* host: changes at every use of the slot; the guest echoes it in the CQ entry */
    uint32_t req_len;               /* host: bytes in the request area */
    uint32_t rsp_cap;               /* host: bytes the reply may use (<= WSMFS_REV_RSP_MAX) */
    uint32_t rsp_len;               /* guest: bytes written to the reply area (0 = no reply, e.g. FORGET) */
    uint32_t flags;                 /* reserved, 0 */
    uint64_t tag;                   /* host cookie, never interpreted by the guest */
};

/* Change events (guest -> host): "something under this path changed on the Mac, not through this channel". */
enum wsmfs_rev_ev_kind {
    WSMFS_REV_EV_CHANGED = 1,       /* the object at path changed (data, attributes, or it was created/removed/renamed):
                                     * drop its cached attributes/data and the listing of its parent directory */
    WSMFS_REV_EV_SUBTREE = 2,       /* anything under path may have changed: drop path and everything below it */
    WSMFS_REV_EV_ALL     = 3,       /* drop every cache */
};
struct wsmfs_rev_event {            /* 1024 bytes */
    uint32_t kind;
    uint32_t path_len;              /* UTF-8 bytes in path (no NUL); path is relative to the FUSE root ("Home/Documents/a.txt") */
    uint32_t fse_flags;             /* FSEvents flags (diagnostics only) */
    uint32_t pad;
    uint8_t  path[WSMFS_REV_EV_PATH_MAX];
    uint8_t  pad2[8];
};
struct wsmfs_rev_evring {           /* at WSMFS_REV_EVH_OFF; entries at WSMFS_REV_EV_OFF */
    volatile uint32_t head;         /* guest */
    uint32_t pad0[15];
    volatile uint32_t tail;         /* host */
    uint32_t pad1[15];
    volatile uint32_t overflow;     /* guest sets 1 when it dropped events (ring full); host: drop all caches, then store 0 */
    uint32_t pad2[15];
};

/*
 * Rules of the reverse channel (x86-64 is TSO; still use real acquire/release stores and full fences as written):
 *
 * Submit (host): pick a FREE slot; write request bytes, req_len, rsp_cap, tag; seq = new value; store-release state =
 *   SUBMITTED; SQ.entries[SQ.head % N] = seq<<32 | slot; store-release SQ.head + 1; FULL FENCE; if guest_sleeping: wake the
 *   guest (Windows event -> QEMU -> interrupt with IRQ_STATUS.REV; the user client wakes the daemon).
 * Serve (guest): load-acquire SQ.head; read entries up to it; store-release SQ.tail. Ignore an entry whose slot >= nslots,
 *   whose slot seq differs, or whose state is not SUBMITTED. Store state = BUSY; run the request (it may read the request
 *   area until it replies); write reply bytes and rsp_len; store-release state = DONE; CQ.entries[CQ.head % N] = seq<<32 |
 *   slot; store-release CQ.head + 1; FULL FENCE; if host_sleeping: write RDOORBELL. Replies may be posted in any order.
 * Reap (host): load-acquire CQ.head; read entries; store-release CQ.tail; a {slot, seq} that is not in flight with that
 *   seq is ignored (stale). Read the reply, then the slot is FREE again. A request the host gave up on (timeout) stays
 *   owned by the guest until its reply arrives or the session is reset ("orphan").
 * Sleep (either side): store own *_sleeping = 1; FULL FENCE; re-check the ring; block only if still empty; clear on wake-up.
 *   Blocking always has a timeout (<= 100 ms) as a safety net, so a lost wake-up costs latency, never a hang.
 * Change events (guest): if EV.head - EV.tail == EV_ENTRIES: store-release overflow = 1 and drop the event; otherwise write
 *   the entry and store-release EV.head + 1, then the host_sleeping check as above. Host: if overflow: store 0, drop all
 *   caches; then consume entries up to load-acquire EV.head and store-release EV.tail.
 *
 * Session (who may touch the rings when). The session is VALID iff ready == 1 && host_ack == guest_epoch && guest_ack ==
 * host_epoch. Only the host resets rings and slots (all indices 0, all slot states FREE, EV.overflow 0), and only while
 * ready == 0 and either guest_ack == host_epoch (the guest is quiescent) or guest_epoch == 0 (no guest since the device
 * reset). After a reset it stores host_ack = the guest_epoch it saw, then store-release ready = 1.
 *   Host attach / re-attach: ready = 0; host_epoch + 1 (skip 0); wait for the reset condition; reset.
 *   Host sees guest_epoch != host_ack, or dev_epoch changed: ready = 0, fail everything in flight, wait for the reset condition, reset.
 *   Guest start: guest_epoch = a random value != the old one and != 0; guest_ack = host_epoch; then wait for VALID.
 *   Guest sees host_epoch != guest_ack: stop taking requests, wait until no worker still reads a request area or writes a
 *     reply (a WRITE being copied into a file must not read a slot the host already reused), then guest_ack = host_epoch.
 *   Both sides check VALID before every ring operation; a reply posted while the host was already resetting is erased by
 *   the reset, which cannot start before the guest's acknowledgement.
 * Heartbeats: a peer whose heartbeat did not move for 3 s (measured without sleep time) is treated as absent: the host fails
 *   new requests at once instead of letting Explorer wait; slots in flight stay owned until the guest answers or a reset.
 * Device reset (the Mac rebooted): the device bumps dev_epoch and zeroes guest_epoch, guest_ack, guest_sleeping,
 *   guest_status, guest_heartbeat; host fields are kept so an attached host notices and resets.
 */
#define WSMFS_REV_ENTRY(slot, seq)   (((uint64_t)(uint32_t)(seq) << 32) | (uint32_t)(slot))
#define WSMFS_REV_ENTRY_SLOT(e)      ((uint32_t)(e))
#define WSMFS_REV_ENTRY_SEQ(e)       ((uint32_t)((e) >> 32))

/* WSM opcodes in the reverse direction (FUSE opcode space above 4096 is unused by Linux). Offered by the guest in the INIT
 * reply (fuse init_out.flags2 bit WSMFS_REV_INIT_WSM, bit 63 of the 64-bit flags); a host must not send them otherwise. */
#define WSMFS_REV_INIT_WSM   (1u << 31)    /* in init_out.flags2 (and init_in.flags2 from the host: "I understand them") */
#define WSMFS_REV_OP_LOOKUP_PATH  4097u    /* nodeid = start dir; arg: relative path, '/' separated, NUL-terminated.
                                            * Reply: fuse_entry_out + struct wsmfs_rev_attrx for the LAST component (one
                                            * lookup reference on it, none on the intermediate directories). */
#define WSMFS_REV_OP_READDIRX     4098u    /* nodeid = dir, arg: fuse_read_in (fh from OPENDIR, offset = cookie, size).
                                            * Reply: records { fuse_entry_out (nodeid 0: NO lookup reference), wsmfs_rev_attrx,
                                            * fuse_dirent + name padded to 8 } like READDIRPLUS; "." and ".." are not sent. */
#define WSMFS_REV_OP_GETATTRX     4099u    /* like GETATTR; reply fuse_attr_out + struct wsmfs_rev_attrx */
struct wsmfs_rev_attrx {            /* 16 bytes: what FUSE's attr lacks and Windows needs */
    uint64_t crtime;                /* birth time, seconds */
    uint32_t crtimensec;
    uint32_t bsd_flags;             /* st_flags: UF_HIDDEN 0x8000, UF_IMMUTABLE 0x2, SF_IMMUTABLE 0x20000, ... */
};
/* fuse_attr.flags bits in replies of the reverse direction (Linux uses only bits 0-1 there): */
#define WSMFS_REV_AF_NOWRITE      (1u << 16)   /* the Mac user may not change this object (mode bits, immutable flag, read-only export) */
#define WSMFS_REV_AF_MOUNTPOINT   (1u << 17)   /* a directory where another Mac volume is mounted (informational) */
/* SETATTR extensions (fuse_setattr_in.valid): */
#define WSMFS_REV_FATTR_CRTIME    (1u << 28)   /* birth time in setattr_in.ctime / ctimensec */
#define WSMFS_REV_FATTR_FLAGS     (1u << 29)   /* BSD flags (only UF_HIDDEN is honoured) in setattr_in.unused4 */

#if defined(__cplusplus)
#define WSMFS_STATIC_ASSERT(c, m) static_assert(c, m)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define WSMFS_STATIC_ASSERT(c, m) _Static_assert(c, m)
#else
#define WSMFS_STATIC_ASSERT(c, m)
#endif
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_hdr) == 4096, "rev hdr is 4 KiB");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_ring) == 128 + 8 * WSMFS_REV_RING_ENTRIES, "rev ring layout");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_ring) <= 4096, "rev ring fits its page");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_event) == 1024, "rev event is 1 KiB");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_evring) == 192, "rev event ring header");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_slot_hdr) == 32, "rev slot header");
WSMFS_STATIC_ASSERT(sizeof(struct wsmfs_rev_attrx) == 16, "rev attrx");
WSMFS_STATIC_ASSERT(WSMFS_REV_EV_OFF + WSMFS_REV_EV_ENTRIES * 1024u <= WSMFS_REV_SLOT_BASE, "events before the slots");
WSMFS_STATIC_ASSERT(WSMFS_REV_SLOT_BASE + (uint64_t)WSMFS_REV_NSLOTS * WSMFS_REV_SLOT_SIZE <= WSMFS_REV_SIZE, "slots fit the region");
WSMFS_STATIC_ASSERT(WSMFS_SLOT_BASE + (uint64_t)WSMFS_NSLOTS * WSMFS_SLOT_SIZE <= WSMFS_REV_OFF, "forward slots end before the region");
WSMFS_STATIC_ASSERT((uint64_t)WSMFS_REV_OFF + WSMFS_REV_SIZE <= WSMFS_BAR1_SIZE, "region inside BAR1");
WSMFS_STATIC_ASSERT(WSMFS_REV_RING_ENTRIES >= WSMFS_REV_NSLOTS, "rings cannot fill");
#endif /* WSM_FS_PROTO_H */
