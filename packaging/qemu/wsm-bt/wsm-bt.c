/*
 * wsm-bt.c - "WSM Bluetooth": a USB Bluetooth dongle inside the VM whose controller is emulated by wsmd
 * (docs/virtual-devices.md, "Bluetooth").
 *
 *   -device qemu-xhci -device wsm-bt,bus=xhci.0,name=<vm>[,identity=bcm20702|apple|intel|generic]
 *           [,layout=bluetooth|broadcom|composite][,vid=0x....,pid=0x....][,product=NAME]
 *
 * Windows keeps its own Bluetooth radio. macOS sees a USB HCI controller (full speed, the endpoint layout of every USB
 * dongle) and its Bluetooth stack drives it like real hardware.
 *
 * layout (the identity picks a default):
 *   bluetooth  class E0/01/01 on the device and the HCI interfaces (the Bluetooth spec; Intel, Realtek, CSR dongles)
 *   broadcom   vendor class FF/01/01 on the device and the HCI interfaces, plus a vendor interface (FF/FF/FF, two
 *              bulk endpoints) and a DFU runtime interface (FE/01/01): the shape of a real BCM20702A0 dongle and of
 *              Apple's own USB Bluetooth modules
 *   composite  class 0 on the device (the class only on the interfaces), so a composite driver configures it
 *              (an experiment: bluetoothd on macOS 12+ skips a device whose class is not E0, EF or FF, so it never
 *              takes this one)
 *
 * product: the USB product string, which macOS uses as the device's IORegistry name. On macOS 12+ bluetoothd (bm3_usb)
 * finds a USB controller it treats as built in by that name, "Bluetooth USB Host Controller" (what Apple's own modules
 * and IntelBluetoothFirmware's renamed devices are called), so the Bluetooth identities carry it by default; product=
 * overrides it (e.g. BCM20702A0, the chip's own name).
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

#define N_IFACES 9   /* interface 0 (HCI), interface 1 alternates 0..5 (SCO, unused), [2 vendor, 3 DFU] */

enum { LAYOUT_BLUETOOTH, LAYOUT_BROADCOM, LAYOUT_COMPOSITE };

struct WsmBtState {
    USBDevice dev;
    char *name;
    char *identity;
    char *layout_name;
    char *product_name;              /* product= (overrides the identity's) */
    uint32_t vid, pid;
    int layout;
    uint16_t bcd_device;

    HANDLE map, ev_ctrl, ev_dev;
    uint8_t *link;
    uint64_t link_size;
    bool waiting;                    /* ev_dev registered with the main loop */

    struct btusb_core core;
    USBEndpoint *ep_evt, *ep_acl_in, *ep_acl_out;
    bool out_blocked;                /* bulk OUT NAKed because the h2c ring was full */
    QEMUTimer *alive, *retry;
    QEMUTimer *connect;              /* no link at realize: look for it once a second, plugged in when it appears */

    /* descriptors (per instance: the identity is a property) */
    USBDescEndpoint eps0[3];
    USBDescEndpoint eps_sco[6][2];
    USBDescEndpoint eps_vnd[2];
    USBDescOther dfu_func;
    USBDescIface ifaces[N_IFACES];
    USBDescConfig conf;
    USBDescDevice desc_full;
    USBDesc desc;
    const char *strings[4];
    uint32_t last_config;
    char manufacturer[32], product[32], serial[16];
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER };

/* DFU functional descriptor (DFU 1.1): no download, no upload, will not detach by itself */
static const uint8_t dfu_functional[9] = { 9, 0x21, 0x00, 0x88, 0x13, 0x40, 0x00, 0x10, 0x01 };

static void build_descriptors(WsmBtState *s)
{
    static const uint16_t sco_size[6] = { 0, 9, 17, 25, 33, 49 };   /* the alternates of every USB Bluetooth dongle */
    const bool brcm = s->layout == LAYOUT_BROADCOM;
    const uint8_t cls = brcm ? 0xFF : 0xE0;                           /* the HCI interfaces' class */
    int i, n = 0;
    s->eps0[0] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_EVT, .bmAttributes = USB_ENDPOINT_XFER_INT,
                                     .wMaxPacketSize = 16, .bInterval = 1 };
    s->eps0[1] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_ACL_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                     .wMaxPacketSize = 64 };
    s->eps0[2] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_ACL_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                     .wMaxPacketSize = 64 };
    s->ifaces[n++] = (USBDescIface){ .bInterfaceNumber = 0, .bNumEndpoints = 3, .bInterfaceClass = cls,
                                     .bInterfaceSubClass = 0x01, .bInterfaceProtocol = 0x01, .eps = s->eps0 };
    for (i = 0; i < 6; i++) {
        s->eps_sco[i][0] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_SCO_IN, .bmAttributes = USB_ENDPOINT_XFER_ISOC,
                                               .wMaxPacketSize = sco_size[i], .bInterval = 1 };
        s->eps_sco[i][1] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_SCO_OUT, .bmAttributes = USB_ENDPOINT_XFER_ISOC,
                                               .wMaxPacketSize = sco_size[i], .bInterval = 1 };
        s->ifaces[n++] = (USBDescIface){ .bInterfaceNumber = 1, .bAlternateSetting = (uint8_t)i, .bNumEndpoints = 2,
                                         .bInterfaceClass = cls, .bInterfaceSubClass = 0x01,
                                         .bInterfaceProtocol = 0x01, .eps = s->eps_sco[i] };
    }
    if (brcm) {
        s->eps_vnd[0] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_VND_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                            .wMaxPacketSize = 32 };
        s->eps_vnd[1] = (USBDescEndpoint){ .bEndpointAddress = BTUSB_EP_VND_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK,
                                            .wMaxPacketSize = 32 };
        s->ifaces[n++] = (USBDescIface){ .bInterfaceNumber = 2, .bNumEndpoints = 2, .bInterfaceClass = 0xFF,
                                         .bInterfaceSubClass = 0xFF, .bInterfaceProtocol = 0xFF, .eps = s->eps_vnd };
        s->dfu_func = (USBDescOther){ .length = sizeof(dfu_functional), .data = dfu_functional };
        s->ifaces[n++] = (USBDescIface){ .bInterfaceNumber = BTUSB_DFU_IFACE, .bInterfaceClass = 0xFE,
                                         .bInterfaceSubClass = 0x01, .bInterfaceProtocol = 0x01, .ndesc = 1,
                                         .descs = &s->dfu_func };
    }
    s->conf = (USBDescConfig){ .bNumInterfaces = brcm ? 4 : 2, .bConfigurationValue = 1,
                               .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER, .bMaxPower = 0,
                               .nif = (uint8_t)n, .ifs = s->ifaces };
    s->desc_full = (USBDescDevice){ .bcdUSB = 0x0200, .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = &s->conf };
    if (s->layout != LAYOUT_COMPOSITE) {
        s->desc_full.bDeviceClass = cls;
        s->desc_full.bDeviceSubClass = 0x01;
        s->desc_full.bDeviceProtocol = 0x01;
    }
    s->strings[STR_MANUFACTURER] = s->manufacturer;
    s->strings[STR_PRODUCT] = s->product;
    s->strings[STR_SERIALNUMBER] = s->serial;
    s->desc = (USBDesc){
        .id = { .idVendor = (uint16_t)s->vid, .idProduct = (uint16_t)s->pid, .bcdDevice = s->bcd_device,
                .iManufacturer = s->manufacturer[0] ? STR_MANUFACTURER : 0,
                .iProduct = s->product[0] ? STR_PRODUCT : 0, .iSerialNumber = STR_SERIALNUMBER },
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
    if (s->layout == LAYOUT_BROADCOM && (type & 0x7f) == 0x21 && (index & 0xff) == BTUSB_DFU_IFACE) {
        ret = btusb_dfu_request(type, (uint8_t)request, data, (uint32_t)length);
        if (ret < 0) {
            stall(s, p, request, value, index, length);
        } else {
            p->actual_length = ret;
        }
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
    case BTUSB_EP_VND_OUT:
        p->actual_length = (int)p->iov.size;   /* dropped */
        return;
    case BTUSB_EP_VND_IN:
        p->status = USB_RET_NAK;               /* the vendor interface never has anything to say */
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

/* The USB identities (wsmd's bt_config.hpp reports the matching controller in Read Local Version). */
static const struct {
    const char *name;
    uint16_t vid, pid, bcd;
    const char *manufacturer, *product;
    int layout;
} identities[] = {
    /* a Broadcom BCM20702A0 USB dongle (Bluetooth 4.0), the chip family of Apple's 2011-2015 Macs, named as bluetoothd
     * wants a built-in controller (see product= above; the chip's own string was BCM20702A0) */
    { "bcm20702", 0x0A5C, 0x21E8, 0x0112, "Broadcom Corp", "Bluetooth USB Host Controller", LAYOUT_BLUETOOTH },
    /* Apple's own USB Bluetooth module of that era (Mac mini 2011, BCM20702): Apple's vendor id */
    { "apple", 0x05AC, 0x8281, 0x0150, "Apple Inc.", "Bluetooth USB Host Controller", LAYOUT_BROADCOM },
    /* an Intel AX200 (8087:0029): the third-party controller macOS 12+ users run most, through BlueToolFixup */
    { "intel", 0x8087, 0x0029, 0x0001, "", "Bluetooth USB Host Controller", LAYOUT_BLUETOOTH },
    /* QEMU's test vendor id, 'WB' */
    { "generic", 0x1234, 0x5742, 0x0112, "WSM", "WSM Bluetooth", LAYOUT_BLUETOOTH },
};

static bool parse_identity(WsmBtState *s, Error **errp)
{
    const char *id = s->identity && *s->identity ? s->identity : "bcm20702";
    size_t i;
    for (i = 0; i < ARRAY_SIZE(identities); i++) {
        if (!strcmp(id, identities[i].name)) {
            break;
        }
    }
    if (i == ARRAY_SIZE(identities)) {
        error_setg(errp, "wsm-bt: identity must be bcm20702, apple, intel or generic");
        return false;
    }
    if (!s->vid) s->vid = identities[i].vid;
    if (!s->pid) s->pid = identities[i].pid;
    s->bcd_device = identities[i].bcd;
    pstrcpy(s->manufacturer, sizeof(s->manufacturer), identities[i].manufacturer);
    pstrcpy(s->product, sizeof(s->product), identities[i].product);
    if (s->product_name && *s->product_name) {
        if (strlen(s->product_name) >= sizeof(s->product)) {
            error_setg(errp, "wsm-bt: product is at most %zu characters", sizeof(s->product) - 1);
            return false;
        }
        pstrcpy(s->product, sizeof(s->product), s->product_name);
    }
    s->layout = identities[i].layout;
    if (s->layout_name && *s->layout_name) {
        if (!strcmp(s->layout_name, "bluetooth")) {
            s->layout = LAYOUT_BLUETOOTH;
        } else if (!strcmp(s->layout_name, "broadcom")) {
            s->layout = LAYOUT_BROADCOM;
        } else if (!strcmp(s->layout_name, "composite")) {
            s->layout = LAYOUT_COMPOSITE;
        } else {
            error_setg(errp, "wsm-bt: layout must be bluetooth, broadcom or composite");
            return false;
        }
    }
    if (s->vid > 0xFFFF || s->pid > 0xFFFF) {
        error_setg(errp, "wsm-bt: vid and pid are 16-bit");
        return false;
    }
    return true;
}

/* Close what wsm_bt_open_link() opened (a link that was half there). */
static void wsm_bt_close_link(WsmBtState *s)
{
    if (s->link) {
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

/* Open wsmd's link: the section and its two events. NULL on success, else why not (all of it closed again). */
static const char *wsm_bt_open_link(WsmBtState *s)
{
    char section[160];
    MEMORY_BASIC_INFORMATION mi;

    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.shm", s->name);
    s->map = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, section);
    if (!s->map) {
        return "no Bluetooth link (wsmd creates it when Bluetooth is enabled for this VM)";
    }
    s->link = MapViewOfFile(s->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!s->link || !VirtualQuery(s->link, &mi, sizeof(mi))) {
        wsm_bt_close_link(s);
        return "the Bluetooth link cannot be mapped";
    }
    s->link_size = mi.RegionSize;
    if (!wsmbt_check(s->link, s->link_size)) {
        wsm_bt_close_link(s);
        return "the Bluetooth link is not valid (another layout?)";
    }
    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.ctrl", s->name);
    s->ev_ctrl = OpenEventA(EVENT_MODIFY_STATE, FALSE, section);
    snprintf(section, sizeof(section), "Local\\WSM.Bt.%s.dev", s->name);
    s->ev_dev = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, section);
    if (!s->ev_ctrl || !s->ev_dev) {
        wsm_bt_close_link(s);
        return "the Bluetooth link's events are missing";
    }
    return NULL;
}

/* The link is open: start moving HCI packets. */
static void wsm_bt_go(WsmBtState *s)
{
    /* serial = the controller's address, as on real Broadcom dongles (the descriptors point at s->serial) */
    const uint8_t *a = hdr(s)->bd_addr;
    snprintf(s->serial, sizeof(s->serial), "%02X%02X%02X%02X%02X%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
    btusb_init(&s->core, s->link);
    if (qemu_add_wait_object(s->ev_dev, on_dev_event, s) == 0) {
        s->waiting = true;
    } else {
        warn_report("wsm-bt: no main-loop wait slot left; polling the Bluetooth link once a second");
    }
    s->retry = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_bt_retry, s);
    s->alive = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_bt_alive, s);
    wsm_bt_alive(s);
}

/* Started without the link: the dongle stays unplugged, and is plugged in as soon as wsmd makes the link. */
static void wsm_bt_connect(void *opaque)
{
    WsmBtState *s = opaque;
    Error *err = NULL;

    if (wsm_bt_open_link(s)) {
        timer_mod(s->connect, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
        return;
    }
    wsm_bt_go(s);
    usb_device_attach(&s->dev, &err);
    if (err) {
        error_prepend(&err, "wsm-bt: the Bluetooth link appeared but the dongle cannot be plugged in: ");
        warn_report_err(err);
        return;
    }
    info_report("wsm-bt: Bluetooth link Local\\WSM.Bt.%s.shm found: the dongle is plugged in", s->name);
}

static void wsm_bt_realize(USBDevice *dev, Error **errp)
{
    WsmBtState *s = WSM_BT(dev);
    const char *why;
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
    pstrcpy(s->serial, sizeof(s->serial), "000000000000");   /* until the link gives the address */
    build_descriptors(s);
    dev->usb_desc = &s->desc;
    usb_desc_init(dev);
    s->ep_evt = usb_ep_get(dev, USB_TOKEN_IN, BTUSB_EP_EVT & 0x0f);
    s->ep_acl_in = usb_ep_get(dev, USB_TOKEN_IN, BTUSB_EP_ACL_IN & 0x0f);
    s->ep_acl_out = usb_ep_get(dev, USB_TOKEN_OUT, BTUSB_EP_ACL_OUT & 0x0f);
    why = wsm_bt_open_link(s);
    if (why) {
        /* Never keep macOS from starting over Bluetooth: start without the dongle and plug it in later. */
        warn_report("wsm-bt: %s: Local\\WSM.Bt.%s.shm; macOS starts without the dongle, which is plugged in when "
                    "the link appears", why, s->name);
        dev->auto_attach = 0;
        s->connect = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_bt_connect, s);
        timer_mod(s->connect, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
        return;
    }
    wsm_bt_go(s);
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
    if (s->connect) {
        timer_free(s->connect);
        s->connect = NULL;
    }
    if (s->link) {
        qatomic_set(&hdr(s)->dev_alive, 0);
    }
    wsm_bt_close_link(s);
}

static const Property wsm_bt_properties[] = {
    DEFINE_PROP_STRING("name", WsmBtState, name),
    DEFINE_PROP_STRING("identity", WsmBtState, identity),
    DEFINE_PROP_STRING("layout", WsmBtState, layout_name),
    DEFINE_PROP_STRING("product", WsmBtState, product_name),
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
