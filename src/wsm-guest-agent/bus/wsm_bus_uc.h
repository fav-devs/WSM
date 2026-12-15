/*
 * wsm_bus_uc.h - contract between WsmBus.kext's user client (WsmBusUserClient) and libwsmbus (wsm_bus_client.c).
 * IOServiceOpen(<WsmBusPCI service>, mach_task_self(), WSMBUS_UC_TYPE, &conn), then IOConnectCall*Method(conn, selector, ...).
 *
 * Policy enforced by the kext:
 *  - any local user may open the user client (coreaudiod and the camera extension do not run as root);
 *  - user processes may only open AUDIO_OUT, AUDIO_IN, CAMERA, STATUS and TEST channels; HID channels are consumed
 *    by the kext itself (they become IOHIDDevices), so keystrokes never pass through a user process;
 *  - a channel flagged WSMBUS_CHF_GUEST_ROOT_ONLY needs an administrator client;
 *  - one opener per channel; everything a client holds is closed (and its mappings revoked) when it closes or dies;
 *  - BALLOON and MEM_REPORT (adaptive memory, docs/adaptive-memory.md) need an administrator client; the first one that
 *    calls BALLOON owns the balloon (others get kIOReturnBusy). When the owner closes or dies, or calls neither method for
 *    WSMBUS_BALLOON_WATCHDOG_S seconds, the kext gives macOS all of its memory back.
 */
#ifndef WSM_BUS_UC_H
#define WSM_BUS_UC_H
#include <stdint.h>

#define WSMBUS_UC_TYPE      0x57425553u   /* 'WBUS' */
#define WSMBUS_UC_VERSION   3u   /* 2: BALLOON, MEM_REPORT; 3: FREE_HINT */
#define WSMBUS_BALLOON_WATCHDOG_S 30u
#define WSMBUS_BALLOON_CHUNK  (2u * 1024u * 1024u)   /* the kext takes and gives memory in 2 MiB chunks */

enum wsmbus_uc_selector {
    WSMBUS_UC_GET_INFO = 0,      /* out scalars: [version, session(0..2), host_epoch, guest_epoch, proto_errors, present_mask] */
    WSMBUS_UC_GET_DEVICE = 1,    /* in scalar: chan;  out struct: struct wsmbus_uc_device */
    WSMBUS_UC_GET_DESC = 2,      /* in scalar: chan;  out struct: descriptor bytes (<= 4096) */
    WSMBUS_UC_OPEN = 3,          /* in scalars: chan, gen, expected class; in struct: OPEN params; out scalar: status.
                                    Blocks until the host answers (at most 3 s). */
    WSMBUS_UC_CLOSE = 4,         /* in scalar: chan */
    WSMBUS_UC_MAP = 5,           /* in scalar: chan;  out scalars: [address, region size, h2g ring bytes, g2h ring bytes]
                                    Maps the channel region (both rings) into the caller. Revoked on close. */
    WSMBUS_UC_NOTIFY = 6,        /* in scalar: chan. Call after writing to the g2h ring (sets pending, doorbell if needed). */
    WSMBUS_UC_WAIT = 7,          /* in scalars: chan mask, timeout ms; out scalar: mask of channels with news
                                    (data, or closed). Blocks. */
    WSMBUS_UC_CLOCK = 8,         /* out scalars: [offset ns (host - guest, signed), best rtt ns, samples] */
    WSMBUS_UC_BALLOON = 9,       /* in scalars: target bytes, most bytes to move in this call (0 = only report).
                                    out scalars: [balloon bytes, bytes the host released, BAL_CAPS, last error (WSMBUS_BAL_E_*
                                    or 0x100 = out of memory while inflating), largest balloon allowed].
                                    Moves toward the target in WSMBUS_BALLOON_CHUNK steps; inflating may block while macOS
                                    frees memory. Admin only. */
    WSMBUS_UC_MEM_REPORT = 10,   /* in struct: struct wsmbus_mem_guest (the kext fills magic, seq, balloon_mib, released_mib,
                                    flags RELEASES and update_ns itself); out struct: struct wsmbus_mem_host (zeroed when the
                                    host has not written one). Admin only. */
    WSMBUS_UC_FREE_HINT = 11,    /* in scalar: most bytes. out scalars: [bytes handed over now, bytes in all].
                                    Free-page hint: takes up to that much of macOS's free memory (in WSMBUS_BALLOON_CHUNK
                                    chunks), has the host RELEASE it, RECLAIMs it and frees it again at once: macOS keeps
                                    the pages, Windows drops them from QEMU's working set until they are touched again.
                                    The balloon owner only; kIOReturnUnsupported without RELEASE or in DECOMMIT mode.
                                    An older kext answers kIOReturnBadArgument (no such selector). */
    WSMBUS_UC_COUNT
};

struct wsmbus_uc_device {
    uint32_t chan, gen;
    uint32_t dev_class, dev_id, flags;
    int32_t  open_state;         /* enum wsmbus_open_state */
    uint32_t mine;               /* 1 if this client holds it */
    uint32_t desc_len;
    char     name[64];
};
#endif /* WSM_BUS_UC_H */
