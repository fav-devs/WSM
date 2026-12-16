/*
 * wsm-uvc.c - "WSM Camera" as a USB Video Class webcam inside the VM (docs/virtual-devices.md, "Camera").
 *
 *   -device qemu-xhci -device wsm-uvc,name=<vm>[,transfer=iso|bulk]
 *
 * macOS drives it with its built-in UVC driver: no camera extension, no signing, works with SIP on. Images come from
 * wsmd (Media Foundation capture of the Windows webcam chosen in the Manager) through the frame mailbox
 * "Local\WSM.Uvc.<name>.shm" (wsm_uvc_mailbox.h), which wsmd creates before starting QEMU; the device refuses to start
 * without it. The formats offered to the Mac are the ones wsmd wrote into the mailbox (MJPEG passed through from the
 * camera, or YUY2). When the Mac starts streaming the device sets want_format, and wsmd opens the Windows camera; when it
 * stops, want_format goes back to 0 and the Windows camera (and its light) goes off.
 *
 * All UVC logic is in uvc_core.c (unit-tested on Linux). This file is the QEMU glue: descriptors from the generated
 * blob, control requests, and the video endpoint (isochronous by default: the transfer type every UVC driver supports;
 * bulk as an option, faster for uncompressed formats if the guest's driver accepts it).
 *
 * Built into QEMU by add-to-tree.sh (hw/usb). Windows hosts only (named sections); NOT compiled in the Linux CI.
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "desc.h"
#include "qom/object.h"

#include "uvc_core.h"
#include "wsm_uvc_mailbox.h"

#ifndef _WIN32
#error "wsm-uvc needs a Windows host (named shared-memory sections)"
#endif
#include <windows.h>

#define TYPE_WSM_UVC "wsm-uvc"
OBJECT_DECLARE_SIMPLE_TYPE(WsmUvcState, WSM_UVC)

#define MAX_IFACES 3
#define MAX_OTHER 64

struct WsmUvcState {
    USBDevice dev;
    char *name;
    char *transfer;

    HANDLE map;
    uint8_t *mb;
    uint64_t mb_size;

    struct uvc_state uvc;
    uint8_t raw[USB_DESC_MAX_LEN];   /* generated configuration descriptor; USBDescOther entries point into it */
    USBDescOther others[MAX_OTHER];
    USBDescIface ifaces[MAX_IFACES];
    USBDescEndpoint ep;
    USBDescIfaceAssoc iad;
    USBDescConfig conf;
    USBDescDevice desc_high;
    USBDesc desc;
    const char *strings[8];
    char product[64];

    QEMUTimer *alive;                /* bumps reader_alive every second so wsmd sees QEMU is there */
    bool streaming;
    uint8_t *frame;                  /* image being sent */
    uint32_t frame_cap;
    uint64_t last_seq;
    struct uvc_packetizer pk;
    uint8_t pkt[UVC_BULK_PAYLOAD];
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER, STR_FUNCTION };

/* Turn the uvc_core blob into QEMU's descriptor structures: interfaces with their class-specific descriptors as
   "other" descriptors, one endpoint. usb_desc_* then serves GET_DESCRIPTOR and SET_INTERFACE like for any device. */
static bool build_descriptors(WsmUvcState *s, Error **errp)
{
    size_t n = uvc_config_descriptor(&s->uvc, s->raw, sizeof(s->raw)), i = 9;
    int nif = -1, nother = 0;
    if (!n) {
        error_setg(errp, "wsm-uvc: descriptors do not fit");
        return false;
    }
    memset(s->ifaces, 0, sizeof(s->ifaces));
    while (i + 2 <= n) {
        uint8_t len = s->raw[i], type = s->raw[i + 1];
        if (len < 2 || i + len > n) break;
        if (type == USB_DT_INTERFACE && nif + 1 < MAX_IFACES) {
            USBDescIface *f = &s->ifaces[++nif];
            f->bInterfaceNumber = s->raw[i + 2];
            f->bAlternateSetting = s->raw[i + 3];
            f->bNumEndpoints = s->raw[i + 4];
            f->bInterfaceClass = s->raw[i + 5];
            f->bInterfaceSubClass = s->raw[i + 6];
            f->descs = &s->others[nother];
        } else if (type == USB_DT_ENDPOINT && nif >= 0) {
            s->ep.bEndpointAddress = s->raw[i + 2];
            s->ep.bmAttributes = s->raw[i + 3];
            s->ep.wMaxPacketSize = (uint16_t)(s->raw[i + 4] | s->raw[i + 5] << 8);   /* incl. high-bandwidth bits */
            s->ep.bInterval = s->raw[i + 6];
            s->ifaces[nif].eps = &s->ep;
        } else if (type == 0x24 && nif >= 0 && nother < MAX_OTHER) {   /* class-specific: VC/VS headers, formats, frames */
            s->others[nother].length = len;
            s->others[nother].data = &s->raw[i];
            nother++;
            s->ifaces[nif].ndesc++;
        }   /* the IAD and the config header are rebuilt by usb_desc from the structures below */
        i += len;
    }
    if (nif + 1 != (s->uvc.cfg.transfer == UVC_BULK ? 2 : 3)) {
        error_setg(errp, "wsm-uvc: unexpected descriptor layout");
        return false;
    }
    s->iad = (USBDescIfaceAssoc){
        .bFirstInterface = UVC_IF_CONTROL, .bInterfaceCount = 2,
        .bFunctionClass = 0x0E, .bFunctionSubClass = 0x03, .iFunction = STR_FUNCTION,
        .nif = (uint8_t)(nif + 1), .ifs = s->ifaces,
    };
    s->conf = (USBDescConfig){
        .bNumInterfaces = 2, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 250,
        .nif_groups = 1, .if_groups = &s->iad,
    };
    s->desc_high = (USBDescDevice){
        .bcdUSB = 0x0200, .bDeviceClass = 0xEF, .bDeviceSubClass = 0x02, .bDeviceProtocol = 0x01,
        .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = &s->conf,
    };
    s->strings[STR_MANUFACTURER] = "WSM";
    s->strings[STR_PRODUCT] = s->product;
    s->strings[STR_SERIALNUMBER] = "1";
    s->strings[STR_FUNCTION] = "WSM Camera";
    s->desc = (USBDesc){
        .id = { .idVendor = 0x1234, .idProduct = 0x5755, .bcdDevice = 0x0100,   /* QEMU's test vendor id, 'WU' */
                .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIALNUMBER },
        .high = &s->desc_high,
        .str = s->strings,
    };
    return true;
}

static struct wsmuvc_hdr *hdr(WsmUvcState *s) { return (struct wsmuvc_hdr *)s->mb; }

static void set_streaming(WsmUvcState *s, bool on)
{
    s->streaming = on;
    s->pk.active = 0;
    /* ask wsmd for this format, or for nothing (Windows closes the camera) */
    qatomic_set(&hdr(s)->want_format, on ? (uint32_t)s->uvc.committed : 0u);
}

static void wsm_uvc_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length,
                                   uint8_t *data)
{
    WsmUvcState *s = WSM_UVC(dev);
    uint8_t type = (uint8_t)(request >> 8), req = (uint8_t)request;
    int ret;

    ret = usb_desc_handle_control(dev, p, request, value, index, length, data);
    if (ret >= 0) {
        return;
    }
    if (request == (EndpointOutRequest | USB_REQ_CLEAR_FEATURE)) {
        if ((index & 0xff) == UVC_EP_VIDEO && s->uvc.cfg.transfer == UVC_BULK) {
            set_streaming(s, false);   /* CLEAR_FEATURE(ENDPOINT_HALT): how a host stops a bulk UVC stream */
        }
        p->actual_length = 0;
        return;
    }
    if ((type & 0x60) != 0x20 || (type & 0x1f) != 0x01) {   /* only class requests to an interface */
        p->status = USB_RET_STALL;
        return;
    }
    if ((index & 0xff) == UVC_IF_STREAMING) {
        ret = uvc_vs_request(&s->uvc, type, req, (uint16_t)value, data, (uint16_t)length);
        if (ret >= 0 && type == 0x21 && (value >> 8) == 0x02 && s->uvc.cfg.transfer == UVC_BULK) {
            set_streaming(s, true);   /* bulk: COMMIT starts the stream (there is no alternate setting) */
        }
    } else {
        ret = uvc_vc_request(&s->uvc, type, req, (uint16_t)value, data, (uint16_t)length);
    }
    if (ret < 0) {
        p->status = USB_RET_STALL;
        return;
    }
    p->actual_length = (type & 0x80) ? ret : 0;
}

static void wsm_uvc_set_interface(USBDevice *dev, int iface, int alt_old, int alt_new)
{
    WsmUvcState *s = WSM_UVC(dev);
    if (iface == UVC_IF_STREAMING && s->uvc.cfg.transfer == UVC_ISO) {
        set_streaming(s, alt_new == 1 && s->uvc.committed);
    } else if (iface == UVC_IF_STREAMING && alt_new == 0 && s->uvc.cfg.transfer == UVC_BULK) {
        set_streaming(s, false);
    }
}

/* Start the next image if wsmd published a newer one in the committed format. */
static bool next_image(WsmUvcState *s)
{
    uint32_t fmt = 0, n;
    uint64_t ts = 0;
    n = wsmuvc_read_latest(s->mb, s->mb_size, s->frame, s->frame_cap, &fmt, &ts, &s->last_seq);
    if (!n || (int)fmt != s->uvc.committed) {
        return false;
    }
    if (s->uvc.cfg.formats[fmt - 1].fourcc == WSMUVC_FMT_YUY2 &&
        n != (uint32_t)s->uvc.cfg.formats[fmt - 1].width * s->uvc.cfg.formats[fmt - 1].height * 2u) {
        return false;   /* wrong size for the negotiated frame: never send a broken raw image */
    }
    uvc_pk_start(&s->pk, s->frame, n);
    return true;
}

static void wsm_uvc_handle_data(USBDevice *dev, USBPacket *p)
{
    WsmUvcState *s = WSM_UVC(dev);
    uint32_t max, n;
    if (p->pid != USB_TOKEN_IN || p->ep->nr != (UVC_EP_VIDEO & 0x0f)) {
        p->status = USB_RET_STALL;
        return;
    }
    if (!s->streaming || (!s->pk.active && !next_image(s))) {
        if (s->uvc.cfg.transfer == UVC_BULK) {
            p->status = USB_RET_NAK;   /* bulk: the host retries */
        }
        return;                        /* iso: an empty packet this microframe */
    }
    max = (uint32_t)MIN(p->iov.size, s->uvc.cfg.transfer == UVC_BULK ? (size_t)UVC_BULK_PAYLOAD : (size_t)UVC_ISO_PACKET);
    n = uvc_pk_next(&s->pk, s->pkt, max);
    usb_packet_copy(p, s->pkt, n);
}

static void wsm_uvc_alive(void *opaque)
{
    WsmUvcState *s = opaque;
    qatomic_inc(&hdr(s)->reader_alive);
    timer_mod(s->alive, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
}

static void wsm_uvc_handle_reset(USBDevice *dev)
{
    WsmUvcState *s = WSM_UVC(dev);
    if (s->mb) {
        set_streaming(s, false);
    }
}

static void wsm_uvc_realize(USBDevice *dev, Error **errp)
{
    WsmUvcState *s = WSM_UVC(dev);
    struct uvc_config cfg;
    char section[160];
    MEMORY_BASIC_INFORMATION mi;
    const struct wsmuvc_hdr *h;
    size_t k;

    if (!s->name || !*s->name || strlen(s->name) > 64) {
        error_setg(errp, "wsm-uvc: name= is required (the VM name wsmd used for the camera mailbox)");
        return;
    }
    for (k = 0; s->name[k]; k++) {
        if (!g_ascii_isalnum(s->name[k]) && s->name[k] != '-' && s->name[k] != '_') {
            error_setg(errp, "wsm-uvc: name may only contain letters, digits, '-' and '_'");
            return;
        }
    }
    snprintf(section, sizeof(section), "Local\\WSM.Uvc.%s.shm", s->name);
    s->map = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, section);
    if (!s->map) {
        error_setg(errp, "wsm-uvc: no camera mailbox %s (wsmd creates it when a camera is enabled for this VM)", section);
        return;
    }
    s->mb = MapViewOfFile(s->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!s->mb || !VirtualQuery(s->mb, &mi, sizeof(mi))) {
        error_setg(errp, "wsm-uvc: cannot map %s", section);
        return;
    }
    s->mb_size = mi.RegionSize;
    h = hdr(s);
    if (s->mb_size < WSMUVC_HDR || h->magic != WSMUVC_MAGIC || h->version != WSMUVC_VERSION ||
        wsmuvc_total_bytes(h->slot_bytes) > s->mb_size || h->nformats == 0 || h->nformats > WSMUVC_MAX_FORMATS) {
        error_setg(errp, "wsm-uvc: camera mailbox %s is not valid", section);
        return;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.transfer = (s->transfer && !strcmp(s->transfer, "bulk")) ? UVC_BULK : UVC_ISO;
    cfg.nformats = h->nformats;
    memcpy(cfg.formats, h->formats, sizeof(cfg.formats));
    if (uvc_init(&s->uvc, &cfg) != 0) {
        error_setg(errp, "wsm-uvc: none of the camera's formats can be offered over UVC");
        return;
    }
    memcpy(s->product, h->model, sizeof(s->product) - 1);
    s->product[sizeof(s->product) - 1] = 0;
    if (!s->product[0]) {
        pstrcpy(s->product, sizeof(s->product), "WSM Camera");
    }
    if (!build_descriptors(s, errp)) {
        return;
    }
    s->frame_cap = h->slot_bytes;
    s->frame = g_malloc(s->frame_cap);
    s->alive = timer_new_ms(QEMU_CLOCK_REALTIME, wsm_uvc_alive, s);
    wsm_uvc_alive(s);
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
}

static void wsm_uvc_unrealize(USBDevice *dev)
{
    WsmUvcState *s = WSM_UVC(dev);
    if (s->alive) {
        timer_free(s->alive);
        s->alive = NULL;
    }
    if (s->mb) {
        qatomic_set(&hdr(s)->want_format, 0);
        qatomic_set(&hdr(s)->reader_alive, 0);
        UnmapViewOfFile(s->mb);
        s->mb = NULL;
    }
    if (s->map) {
        CloseHandle(s->map);
        s->map = NULL;
    }
    g_free(s->frame);
    s->frame = NULL;
}

static const Property wsm_uvc_properties[] = {
    DEFINE_PROP_STRING("name", WsmUvcState, name),
    DEFINE_PROP_STRING("transfer", WsmUvcState, transfer),
};

static const VMStateDescription vmstate_wsm_uvc = {
    .name = "wsm-uvc",
    .unmigratable = 1,   /* the mailbox is a host object */
};

static void wsm_uvc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *k = USB_DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_wsm_uvc;
    device_class_set_props(dc, wsm_uvc_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    dc->desc = "WSM Camera (USB Video Class, fed by the Windows host)";
    k->product_desc = "WSM Camera";
    k->realize = wsm_uvc_realize;
    k->unrealize = wsm_uvc_unrealize;
    k->handle_reset = wsm_uvc_handle_reset;
    k->handle_control = wsm_uvc_handle_control;
    k->handle_data = wsm_uvc_handle_data;
    k->set_interface = wsm_uvc_set_interface;
}

static const TypeInfo wsm_uvc_info = {
    .name = TYPE_WSM_UVC,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(WsmUvcState),
    .class_init = wsm_uvc_class_init,
};

static void wsm_uvc_register_types(void)
{
    type_register_static(&wsm_uvc_info);
}

type_init(wsm_uvc_register_types)
