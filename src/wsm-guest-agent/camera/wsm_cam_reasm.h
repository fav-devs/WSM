/*
 * wsm_cam_reasm.h - put camera images back together from CAM_FRAME fragments (wsm_bus_devices.h) on the Mac side.
 * Plain C, no allocation: the caller owns the image buffer. Used by the WSM Camera extension (WsmCameraExtension.m);
 * tested on Linux against the host's FrameSender (tests/bus/wsm_camera_guest_tests.cpp).
 * Everything from the ring is untrusted: a fragment that does not continue the current image, an image header that does
 * not match the negotiated format or would overflow the buffer, drops the image (counted), never writes out of bounds.
 */
#ifndef WSM_CAM_REASM_H
#define WSM_CAM_REASM_H
#include <stdint.h>
#include "wsm_bus_devices.h"
#include "wsm_bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wsmcam_reasm {
    uint8_t *buf;
    uint32_t cap;
    struct wsmbus_cam_format fmt;    /* what OPEN asked for */
    struct wsmbus_cam_frame hdr;     /* of the image being assembled / just completed */
    uint32_t frame_no;
    uint32_t got;
    int active;
    uint64_t images, dropped, rejected;
};

void wsmcam_reasm_init(struct wsmcam_reasm *r, uint8_t *buf, uint32_t cap, const struct wsmbus_cam_format *fmt);
/* Raw image size for fourcc/w/h/stride (NV12, YUY2), 0 if invalid. */
uint64_t wsmcam_raw_bytes(uint32_t fourcc, uint32_t w, uint32_t h, uint32_t stride);
/* Feed one ring frame of type WSMBUS_CAM_FRAME. Returns 1 when an image is complete (r->buf, r->hdr), 0 if more is
   needed or the fragment was dropped, WSMBUS_E_INVAL if the frame is not a CAM_FRAME. */
int wsmcam_reasm_feed(struct wsmcam_reasm *r, const struct wsmbus_frame *f, const uint8_t *payload);

#ifdef __cplusplus
}
#endif
#endif
