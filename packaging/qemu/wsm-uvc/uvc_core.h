/*
 * uvc_core.h - the USB Video Class 1.1 logic of QEMU's wsm-uvc camera, kept free of QEMU so it is unit-tested on Linux
 * (tests/bus/wsm_uvc_guest_tests.cpp): descriptors, VS probe/commit negotiation, and cutting images into UVC payloads.
 * The Mac uses its built-in UVC driver: no extension, no signing, works with SIP on.
 */
#ifndef WSM_UVC_CORE_H
#define WSM_UVC_CORE_H
#include <stddef.h>
#include <stdint.h>
#include "wsm_uvc_mailbox.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UVC_IF_CONTROL 0
#define UVC_IF_STREAMING 1
#define UVC_EP_VIDEO 0x81
#define UVC_PROBE_LEN 34      /* UVC 1.1 probe/commit structure */
#define UVC_ISO_PACKET 3072   /* high-speed, 3 x 1024 per microframe */
#define UVC_BULK_PAYLOAD (512u * 1024u)

enum uvc_transfer { UVC_ISO = 0, UVC_BULK = 1 };

struct uvc_config {
    enum uvc_transfer transfer;
    uint32_t nformats;                         /* frames; grouped below into one MJPEG and one YUY2 format */
    struct wsmuvc_format formats[WSMUVC_MAX_FORMATS];
};

/* USB-side numbering: format 1 = MJPEG (if any), format 2 (or 1) = uncompressed YUY2; frames numbered within each. */
struct uvc_map {
    uint8_t fmt_index, frame_index;            /* USB indices of mailbox format i */
};

struct uvc_state {
    struct uvc_config cfg;
    struct uvc_map map[WSMUVC_MAX_FORMATS];
    uint8_t n_usb_formats, mjpeg_index, yuy2_index;
    uint8_t probe[UVC_PROBE_LEN];
    uint8_t commit[UVC_PROBE_LEN];
    int committed;                              /* 1-based mailbox format being streamed, 0 none */
};

/* Fills `s` from a config. Returns 0, or -1 if no format is usable. */
int uvc_init(struct uvc_state *s, const struct uvc_config *cfg);
/* Writes the configuration descriptor set (everything after the 9-byte config header is included, wTotalLength set).
   Returns its length, or 0 if `cap` is too small. */
size_t uvc_config_descriptor(const struct uvc_state *s, uint8_t *out, size_t cap);
/* Class request on the VideoStreaming interface (wIndex low byte = 1). Returns the number of bytes written to `data` for
   GET requests, 0 for an accepted SET, -1 to STALL. */
int uvc_vs_request(struct uvc_state *s, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint8_t *data, uint16_t len);
/* Class request on the VideoControl interface (no controls: everything stalls except GET_INFO/GET_CUR of the error code). */
int uvc_vc_request(struct uvc_state *s, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint8_t *data, uint16_t len);
/* Mailbox format (1-based) the given USB format/frame pair stands for, 0 if none. */
int uvc_lookup(const struct uvc_state *s, uint8_t usb_format, uint8_t usb_frame);

/* ---- payloads ---- */
struct uvc_packetizer {
    const uint8_t *img;
    uint32_t len, off;
    uint8_t fid;                                /* toggles per image */
    int active;
};
void uvc_pk_start(struct uvc_packetizer *p, const uint8_t *img, uint32_t len);
/* Next payload (2-byte header + data, at most `max` bytes) into `out`. Returns its length; 0 when the image is done.
   The last payload of an image carries EOF. */
uint32_t uvc_pk_next(struct uvc_packetizer *p, uint8_t *out, uint32_t max);

#ifdef __cplusplus
}
#endif
#endif
