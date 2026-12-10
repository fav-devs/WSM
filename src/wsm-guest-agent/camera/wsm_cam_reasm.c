/* wsm_cam_reasm.c - see wsm_cam_reasm.h. */
#include "wsm_cam_reasm.h"

#include <string.h>

void wsmcam_reasm_init(struct wsmcam_reasm *r, uint8_t *buf, uint32_t cap, const struct wsmbus_cam_format *fmt)
{
    memset(r, 0, sizeof(*r));
    r->buf = buf;
    r->cap = cap;
    r->fmt = *fmt;
}

uint64_t wsmcam_raw_bytes(uint32_t fourcc, uint32_t w, uint32_t h, uint32_t stride)
{
    if (w == 0 || h == 0 || w > 4096 || h > 4096 || (w & 1u) || stride > 16384) return 0;
    if (fourcc == WSMBUS_FMT_NV12) {
        if ((h & 1u) || stride < w) return 0;
        return (uint64_t)stride * h + (uint64_t)stride * (h / 2);
    }
    if (fourcc == WSMBUS_FMT_YUY2) {
        if (stride < 2 * w) return 0;
        return (uint64_t)stride * h;
    }
    return 0;
}

static void drop(struct wsmcam_reasm *r)
{
    if (r->active) r->dropped++;
    r->active = 0;
}

int wsmcam_reasm_feed(struct wsmcam_reasm *r, const struct wsmbus_frame *f, const uint8_t *payload)
{
    uint32_t len = f->len;
    if (f->type != WSMBUS_CAM_FRAME) return WSMBUS_E_INVAL;
    if (f->flags & WSMBUS_FF_FIRST) {
        struct wsmbus_cam_frame h;
        drop(r);   /* an unfinished image before this one is lost */
        if (len < sizeof(h)) { r->rejected++; return 0; }
        memcpy(&h, payload, sizeof(h));
        payload += sizeof(h);
        len -= (uint32_t)sizeof(h);
        if (h.fourcc != r->fmt.fourcc || h.width != r->fmt.width || h.height != r->fmt.height || h.bytes > r->cap ||
            h.bytes == 0 || (h.fourcc != WSMBUS_FMT_MJPG && wsmcam_raw_bytes(h.fourcc, h.width, h.height, h.stride) != h.bytes)) {
            r->rejected++;
            return 0;
        }
        r->hdr = h;
        r->frame_no = f->aux;
        r->got = 0;
        r->active = 1;
    } else if (!r->active || f->aux != r->frame_no) {
        drop(r);   /* continuation of an image we do not have (its start was dropped) */
        return 0;
    }
    if (len > r->hdr.bytes - r->got) {
        r->rejected++;
        r->active = 0;
        return 0;
    }
    memcpy(r->buf + r->got, payload, len);
    r->got += len;
    if (f->flags & WSMBUS_FF_LAST) {
        r->active = 0;
        if (r->got != r->hdr.bytes) {
            r->rejected++;
            return 0;
        }
        r->images++;
        return 1;
    }
    return 0;
}
