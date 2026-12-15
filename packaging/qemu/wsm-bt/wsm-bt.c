/*
 * wsm-bt.c - "WSM Bluetooth": a USB Bluetooth dongle inside the VM whose controller is emulated by wsmd
 * (docs/virtual-devices.md, "Bluetooth").
 *
 *   -device qemu-xhci -device wsm-bt,bus=xhci.0,name=<vm>[,identity=bcm20702|generic][,vid=0x....,pid=0x....]
 *
 * Windows keeps its own Bluetooth radio. macOS sees a USB HCI controller (class E0/01/01, full speed, the endpoint layout
 * of every USB dongle) and its Bluetooth stack drives it like real hardware.
 *
 * Diagnosis: every HCI command taken and every control request refused (with its setup packet) is counted in the
 * link's header; wsmd shows them in its status line. This device only carries HCI packets: every
 * command, LE scan, connection and GATT exchange is answered by wsmd's controller emulator, which talks to Windows'
 * Bluetooth through WinRT. The packets cross the link "Local\WSM.Bt.<name>.shm" (wsm_bt_link.h), which wsmd creates
 * before starting QEMU; the device refuses to start without it.
 *
 * QEMU's own usb-bt-dongle (with its built-in HCI emulation) was removed in QEMU 5.0, so this is a new device.
 * All packet logic is in btusb_core.c (unit-tested on Linux). Windows hosts only (named sections); NOT compiled in the
 * Linux CI.
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "desc.h"
#include "qom/object.h"

#include "btusb_core.h"
#include "wsm_bt_link.h"

#ifndef _WIN32
#error "wsm-bt needs a Windows host (named shared-memory sections)"
#endif
#include <windows.h>

#define TYPE_WSM_BT "wsm-bt"
OBJECT_DECLARE_SIMPLE_TYPE(WsmBtState, WSM_BT)

#define N_IFACES 7   /* interface 0 (HCI), interface 1 alternates 0..5 (SCO, unused) */

struct WsmBtState {
    USBDevice dev;
    char *name;
    char *identity;
    uint32_t vid, pid;

    HANDLE map, ev_ctrl, ev_dev;
    uint8_t *link;
    uint64_t link_size;
    bool waiting;                    /* ev_dev registered with the main loop */

    struct btusb_core core;
    USBEndpoint *ep_evt, *ep_acl_in, *ep_acl_out;
    bool out_blocked;                /* bulk OUT NAKed because the h2c ring was full */
    QEMUTimer *alive, *retry;

    /* descriptors (per instance: the identity is a property) */
    USBDescEndpoint eps0[3];
    USBDescEndpoint eps_sco[6][2];
    USBDescIface ifaces[N_IFACES];
    USBDescConfig conf;
    USBDescDevice desc_full;
    USBDesc desc;
    const char *strings[4];
    uint32_t last_config;
    char manufacturer[32], product[32], serial[16];
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER };

static void build_descriptors(WsmBtState *s)
{
    static const uint16_t sco_size[6] = { 0, 9, 17, 25, 33, 49 };   /* the alternates of every USB Bluetooth dongle */
    int i;
    s->eps0[0] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_EVT, .bmAttributes = USB_ENDPOINT_XFER_INT,
                                     .wMaxPacketSize = 16, .bInterval = 1 };
    s->eps0[1] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_ACL_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                     .wMaxPacketSize = 64 };
    s->eps0[2] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_ACL_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                     .wMaxPacketSize = 64 };
    s->ifaces[0] = (USBDescIface){ .bInterfaceNumber = 0, .bNumEndpoints = 3, .bInterfaceClass = 0xE0,
                                   .bInterfaceSubClass = 0x01, .bInterfaceProtocol = 0x01, .eps = s->eps0 };
    for (i = 0; i < 6; i++) {
        s->eps_sco[i][0] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_SCO_IN, .bmAttributes = USB_ENDPOINT_XFER_ISOC,
                                               .wMaxPacketSize = sco_size[i], .bInterval = 1 };
        s->eps_sco[i][1] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_SCO_OUT, .bmAttributes = USB_ENDPOINT_XFER_ISOC,
                                               .wMaxPacketSize = sco_size[i], .bInterval = 1 };
        s->ifaces[1 + i] = (USBDescIface){ .bInterfaceNumber = 1, .bAlternateSetting = (uint8_t)i, .bNumEndpoints = 2,
                                           .bInterfaceClass = 0xE0, .bInterfaceSubClass = 0x01,
                                           .bInterfaceProtocol = 0x01, .eps = s->eps_sco[i] };
    }
    s->conf = (USBDescConfig){ .bNumInterfaces = 2, .bConfigurationValue = 1,
                               .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER, .bMaxPower = 0,
                               .nif = N_IFACES, .ifs = s->ifaces };
    s->desc_full = (USBDescDevice){ .bcdUSB = 0x0200, .bDeviceClass = 0xE0, .bDeviceSubClass = 0x01,
                                    .bDeviceProtocol = 0x01, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
                                    .confs = &s->conf };
    s->strings[STR_MANUFACTURER] = s->manufacturer;
    s->strings[STR_PRODUCT] = s->product;
    s->strings[STR_SERIALNUMBER] = s->serial;
    s->desc = (USBDesc){
        .id = { .idVendor = (uint16_t)s->vid, .idProduct = (uint16_t)s->pid, .bcdDevice = 0x0112,
                .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIALNUMBER },
        .full = &s->desc_full,
        .str = s->strings,
    };
}

static struct wsmbt_hdr *hdr(WsmBtState *s) { return (struct wsmbt_hdr *)s->link; }

/* Wake the IN endpoints that have something now (the guest's controller re-polls a NAKed endpoint on wakeup). */
static void kick(WsmBtState *s)
{
    unsigned r = btusb_fill(&s->core);
    if (r & 1u) usb_wakeup(s->ep_evt, 0);
    if (r & 2u) usb_wakeup(s->ep_acl_in, 0);
}

static void on_dev_event(void *opaque)   /* wsmd pushed to c2h */
{
    WsmBtState *s = opaque;
    if (s->link) kick(s);
}

static void push_h2c(WsmBtState *s, uint8_t type, const uint8_t *p, uint32_t n)
{
    if (wsmbt_push(s->link, WSMBT_H2C, type, p, n) != 0) {
        qatomic_inc(&hdr(s)->dropped_h2c);
        return;
    }
    SetEvent(s->ev_ctrl);
}

static void emit_acl(void *opaque, const uint8_t *p, uint32_t n)
{
    push_h2c(opaque, WSMBT_ACL, p, n);
}

/* A refused control request: counted, and its setup packet kept for wsmd's status line. Standard GET_DESCRIPTOR
   refusals (device qualifier, BOS, ... of a full-speed device) are normal and left out. */
static void stall(WsmBtState *s, USBPacket *p, int request, int value, int index, int length)
{
    uint32_t w[2];
    if (((request >> 8) & 0x60) == 0 && (request & 0xff) == USB_REQ_GET_DESCRIPTOR) {
        p->status = USB_RET_STALL;
        return;
    }
    btusb_setup_words((uint8_t)(request >> 8), (uint8_t)request, (uint16_t)value, (uint16_t)index, (uint16_t)length, w);
    qatomic_set(&hdr(s)->last_stall[0], w[0]);
    qatomic_set(&hdr(s)->last_stall[1], w[1]);
    qatomic_inc(&hdr(s)->usb_stalls);
    p->status = USB_RET_STALL;
}

static void wsm_bt_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length,
                                  uint8_t *data)
{
    WsmBtState *s = WSM_BT(dev);
    const uint8_t type = (uint8_t)(request >> 8);
    int ret = usb_desc_handle_control(dev, p, request, value, index, length, data);
    if (ret >= 0) {
        return;
    }
    if (btusb_is_hci_command(type, (uint16_t)index)) {
        if (btusb_cmd_check(data, (uint32_t)length) != 0) {
            stall(s, p, request, value, index, length);
            return;
        }
        qatomic_inc(&hdr(s)->usb_cmds);
        push_h2c(s, WSMBT_CMD, data, (uint32_t)length);
        p->actual_length = 0;
        return;
    }
    switch (request) {
    case DeviceRequest | USB_REQ_GET_STATUS:
    case InterfaceRequest | USB_REQ_GET_STATUS:
    case EndpointRequest | USB_REQ_GET_STATUS:
        data[0] = data[1] = 0;
        p->actual_length = 2;
        return;
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
    case DeviceOutRequest | USB_REQ_CLEAR_FEATURE:
    case DeviceOutRequest | USB_REQ_SET_FEATURE:
        p->actual_length = 0;
        return;
    }
    stall(s, p, request, value, index, length);
}

static void wsm_bt_handle_data(USBDevice *dev, USBPacket *p)
{
    WsmBtState *s = WSM_BT(dev);
    uint8_t buf[WSMBT_MAX_PACKET];
    uint32_t n;

    switch (p->pid == USB_TOKEN_IN ? 0x80 | p->ep->nr : p->ep->nr) {
    case BTUSB_EP_EVT:
    case BTUSB_EP_ACL_IN:
        btusb_fill(&s->core);
        n = btusb_take(p->ep->nr == (BTUSB_EP_EVT & 0x0f) ? &s->core.evt : &s->core.acl, buf,
                       (uint32_t)MIN(p->iov.size, sizeof(buf)));
        if (!n) {
            p->status = USB_RET_NAK;   /* re-polled after usb_wakeup() */
            return;
        }
        usb_packet_copy(p, buf, n);
        return;
    case BTUSB_EP_ACL_OUT:
        if (p->iov.size > sizeof(buf)) {
            p->status = USB_RET_STALL;
            return;
        }
        if (wsmbt_free(s->link, WSMBT_H2C) < 2u * wsmbt_record_bytes(WSMBT_MAX_PACKET)) {
            s->out_blocked = true;     /* wsmd is behind: retried from the timer below */
            timer_mod(s->retry, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 2);
            p->status = USB_RET_NAK;
            return;
        }
        n = (uint32_t)p->iov.size;
        usb_packet_copy(p, buf, n);
        btusb_acl_feed(&s->core.rx, buf, n, emit_acl, s);
        return;
    case BTUSB_EP_SCO_IN:
        return;                        /* no SCO: an empty iso packet */
    case BTUSB_EP_SCO_OUT:
        p->actual_length = (int)p->iov.size;   /* dropped */
        return;
    }
    p->status = USB_RET_STALL;
}

static void wsm_bt_retry(void *opaque)
{
    WsmBtState *s = opaque;
    if (s->out_blocked) {
        if (wsmbt_free(s->link, WSMBT_H2C) >= 2u * wsmbt_record_bytes(WSMBT_MAX_PACKET)) {
            s->out_blocked = false;
            usb_wakeup(s->ep_acl_out, 0);
        } else {
            timer_mod(s->retry, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 2);
        }
    }
}

static void wsm_bt_alive(void *opaque)
{
    WsmBtState *s = opaque;
    qatomic_inc(&hdr(s)->dev_alive);
    if ((uint32_t)s->dev.configuration != s->last_config) {   /* 0 until macOS picks the configuration */
        s->last_config = (uint32_t)s->dev.configuration;
        qatomic_set(&hdr(s)->usb_config, s->last_config);
    }
    kick(s);                           /* a lost doorbell costs at most a second */
    timer_mod(s->alive, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
}

static void wsm_bt_handle_reset(USBDevice *dev)
{
    WsmBtState *s = WSM_BT(dev);
    if (s->link) {
        btusb_reset(&s->core);
        qatomic_inc(&hdr(s)->dev_resets);
        SetEvent(s->ev_ctrl);
    }
}

static bool parse_identity(WsmBtState *s, Error **errp)
{
    const char *id = s->identity && *s->identity ? s->identity : "bcm20702";
    if (!strcmp(id, "bcm20702")) {
        /* the Broadcom BCM20702A0 USB dongle: the chip family Apple shipped in Macs, driven by macOS without firmware */
        if (!s->vid) s->vid = 0x0A5C;
        if (!s->pid) s->pid = 0x21E8;
        pstrcpy(s->manufacturer, sizeof(s->manufacturer), "Broadcom Corp");
        pstrcpy(s->product, sizeof(s->product), "BCM20702A0");
    } else if (!strcmp(id, "generic")) {
        if (!s->vid) s->vid = 0x1234;  /* QEMU's test vendor id, 'WB' */
        if (!s->pid) s->pid = 0x5742;
        pstrcpy(s->manufacturer, sizeof(s->manufacturer), "WSM");
        pstrcpy(s->product, sizeof(s->product), "WSM Bluetooth");
    } else {
        error_setg(errp, "wsm-bt: identity must be bcm20702 or generic");
        return false;
    }
    if (s->vid > 0xFFFF || s->pid > 0xFFFF) {
        error_setg(errp, "wsm-bt: vid and pid are 16-bit");
        return false;
    }
    return true;
}

static void wsm_bt_realize(USBDevice *dev, Error **errp)
{
    WsmBtState *s = WSM_BT(dev);
    char section[160];
    MEMORY_BASIC_INFORMATION mi;
    const uint8_t *a;
    size_t k;

    if (!s->name || !*s->name || strlen(s->name) > 64) {
        error_setg(errp, "wsm-bt: name= is required (the VM name wsmd used for the Bluetooth link)");
        return;
    }
    for (k = 0; s->name[k]; k++) {
        if (!g_ascii_isalnum(s->name[k]) && s->name[k] != '-' && s->name[k] != '_') {
            error_setg(errp, "wsm-bt: name may only contain letters, digits, '-' and '_'");
            return;
        }
    }
    if (!parse_identity(s, errp)) {
        return;
    }
    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.shm", s->name);
    s->map = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, section);
    if (!s->map) {
        error_setg(errp, "wsm-bt: no Bluetooth link %s (wsmd creates it when Bluetooth is enabled for this VM)", section);
        return;
    }
    s->link = MapViewOfFile(s->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!s->link || !VirtualQuery(s->link, &mi, sizeof(mi))) {
        error_setg(errp, "wsm-bt: cannot map %s", section);
        return;
    }
    s->link_size = mi.RegionSize;
    if (!wsmbt_check(s->link, s->link_size)) {
        error_setg(errp, "wsm-bt: Bluetooth link %s is not valid", section);
        return;
    }
    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.ctrl", s->name);
    s->ev_ctrl = OpenEventA(EVENT_MODIFY_STATE, FALSE, section);
    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.dev", s->name);
    s->ev_dev = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, section);
    if (!s->ev_ctrl || !s->ev_dev) {
        error_setg(errp, "wsm-bt: the Bluetooth link's events are missing");
        return;
    }
    /* serial = the controller's address, as on real Broadcom dongles */
    a = hdr(s)->bd_addr;
    snprintf(s->serial, sizeof(s->serial), "%02X%02X%02X%02X%02X%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
    build_descriptors(s);
    btusb_init(&s->core, s->link);
    dev->usb_desc = &s->desc;
    usb_desc_init(dev);
    s->ep_evt = usb_ep_get(dev, USB_TOKEN_IN, BTUSB_EP_EVT & 0x0f);
    s->ep_acl_in = usb_ep_get(dev, USB_TOKEN_IN, BTUSB_EP_ACL_IN & 0x0f);
    s->ep_acl_out = usb_ep_get(dev, USB_TOKEN_OUT, BTUSB_EP_ACL_OUT & 0x0f);
    if (qemu_add_wait_object(s->ev_dev, on_dev_event, s) == 0) {
        s->waiting = true;
    } else {
        warn_report("wsm-bt: no main-loop wait slot left; polling the Bluetooth link once a second");
    }
    s->retry = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_bt_retry, s);
    s->alive = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_bt_alive, s);
    wsm_bt_alive(s);
}

static void wsm_bt_unrealize(USBDevice *dev)
{
    WsmBtState *s = WSM_BT(dev);
    if (s->waiting) {
        qemu_del_wait_object(s->ev_dev, on_dev_event, s);
        s->waiting = false;
    }
    if (s->alive) {
        timer_free(s->alive);
        s->alive = NULL;
    }
    if (s->retry) {
        timer_free(s->retry);
        s->retry = NULL;
    }
    if (s->link) {
        qatomic_set(&hdr(s)->dev_alive, 0);
        UnmapViewOfFile(s->link);
        s->link = NULL;
    }
    if (s->ev_ctrl) {
        CloseHandle(s->ev_ctrl);
        s->ev_ctrl = NULL;
    }
    if (s->ev_dev) {
        CloseHandle(s->ev_dev);
        s->ev_dev = NULL;
    }
    if (s->map) {
        CloseHandle(s->map);
        s->map = NULL;
    }
}

static const Property wsm_bt_properties[] = {
    DEFINE_PROP_STRING("name", WsmBtState, name),
    DEFINE_PROP_STRING("identity", WsmBtState, identity),
    DEFINE_PROP_UINT32("vid", WsmBtState, vid, 0),
    DEFINE_PROP_UINT32("pid", WsmBtState, pid, 0),
};

static const VMStateDescription vmstate_wsm_bt = {
    .name = "wsm-bt",
    .unmigratable = 1,   /* the link is a host object */
};

static void wsm_bt_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *k = USB_DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_wsm_bt;
    device_class_set_props(dc, wsm_bt_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    dc->desc = "WSM Bluetooth (USB HCI dongle, controller emulated by the Windows host)";
    k->product_desc = "WSM Bluetooth";
    k->realize = wsm_bt_realize;
    k->unrealize = wsm_bt_unrealize;
    k->handle_reset = wsm_bt_handle_reset;
    k->handle_control = wsm_bt_handle_control;
    k->handle_data = wsm_bt_handle_data;
}

static const TypeInfo wsm_bt_info = {
    .name = TYPE_WSM_BT,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(WsmBtState),
    .class_init = wsm_bt_class_init,
};

static void wsm_bt_register_types(void)
{
    type_register_static(&wsm_bt_info);
}

type_init(wsm_bt_register_types)
