/*
 * btusb_core.h - the USB side of QEMU's wsm-bt Bluetooth dongle, kept free of QEMU so it is unit-tested on Linux
 * (tests/bus/wsm_bt_guest_tests.cpp). It only moves HCI packets: the controller itself (every HCI command, LE scan,
 * connections, GATT) runs in wsmd (src/wsm-runtime/include/wsm/devices/bluetooth/hci_controller.hpp).
 *
 * USB transport of HCI (Bluetooth Core, Vol 4 Part B):
 *   control endpoint, class OUT request          one HCI command per transfer       macOS -> controller
 *     (to the device or to interface 0, any bRequest: the spec says 0, macOS 12+ sends 0xE0)
 *   bulk OUT 0x02                                 ACL data, split at any byte          macOS -> controller
 *   interrupt IN 0x81                             HCI events                           controller -> macOS
 *   bulk IN 0x82                                  ACL data                             controller -> macOS
 *   isochronous 0x83/0x03 (interface 1)           SCO voice: never used (no Classic audio), always empty
 */
#ifndef WSM_BTUSB_CORE_H
#define WSM_BTUSB_CORE_H
#include <stdint.h>
#include "wsm_bt_link.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_EP_EVT 0x81
#define BTUSB_EP_ACL_IN 0x82
#define BTUSB_EP_ACL_OUT 0x02
#define BTUSB_EP_SCO_IN 0x83
#define BTUSB_EP_SCO_OUT 0x03
#define BTUSB_EP_VND_IN 0x84         /* layout "broadcom": the vendor interface's endpoints, never used */
#define BTUSB_EP_VND_OUT 0x04
#define BTUSB_DFU_IFACE 3            /* layout "broadcom": the DFU (runtime) interface */
#define BTUSB_ACL_MAX (4u + 1021u)   /* the ACL size the controller announces (Read Buffer Size), plus the header */

/* bulk OUT reassembly: ACL packets may arrive split across transfers, or several in one */
struct btusb_acl_rx {
    uint8_t buf[WSMBT_MAX_PACKET];
    uint32_t have;
    uint32_t dropped;                /* malformed packets thrown away */
};

/* one packet being handed to macOS over an IN endpoint, possibly in pieces */
struct btusb_slot {
    uint8_t buf[WSMBT_MAX_PACKET];
    uint32_t len, off;               /* len 0 = empty */
};

struct btusb_core {
    void *link;                      /* the mapped section (wsm_bt_link.h) */
    struct btusb_acl_rx rx;
    struct btusb_slot evt, acl;
    uint32_t dropped_sco;            /* SCO from the controller: never expected */
};

typedef void (*btusb_emit_fn)(void *opaque, const uint8_t *packet, uint32_t n);

/* Is this control request an HCI command (class request 0 to the device or to interface 0)? */
int btusb_is_hci_command(uint8_t bmRequestType, uint16_t wIndex);
/* A class request to the DFU runtime interface (layout "broadcom"): fills `data` (at most `max` bytes) and returns its
   length, 0 for an accepted OUT request, -1 to STALL. The device stays in appIDLE: firmware is never downloaded. */
int btusb_dfu_request(uint8_t bmRequestType, uint8_t bRequest, uint8_t *data, uint32_t max);
/* The 8-byte setup packet of a control request as the two words of wsmbt_hdr.last_stall. */
void btusb_setup_words(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                       uint32_t out[2]);
/* A whole HCI command from the control endpoint: 0 if well formed (opcode, length byte matches), else -1. */
int btusb_cmd_check(const uint8_t *d, uint32_t n);
/* Feed bulk OUT bytes; emit() is called once per complete ACL packet (header included). */
void btusb_acl_feed(struct btusb_acl_rx *r, const uint8_t *d, uint32_t n, btusb_emit_fn emit, void *opaque);

void btusb_init(struct btusb_core *c, void *link);
/* Forget partial packets (USB reset of the device). */
void btusb_reset(struct btusb_core *c);
/* Move packets from the link's c2h ring into the event and ACL slots while the matching slot is free.
   Returns bit 0 if an event is pending, bit 1 if ACL is pending. */
unsigned btusb_fill(struct btusb_core *c);
/* The next piece (at most max bytes) of a slot's packet; 0 = nothing pending (the endpoint NAKs). */
uint32_t btusb_take(struct btusb_slot *s, uint8_t *out, uint32_t max);

#ifdef __cplusplus
}
#endif
#endif
