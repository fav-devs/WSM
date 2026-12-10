/* uvc_core.c - see uvc_core.h. Spec: USB Device Class Definition for Video Devices 1.1 (UVC 1.1). */
#include "uvc_core.h"

#include <string.h>

#define CS_INTERFACE 0x24
#define SET_CUR 0x01
#define GET_CUR 0x81
#define GET_MIN 0x82
#define GET_MAX 0x83
#define GET_RES 0x84
#define GET_LEN 0x85
#define GET_INFO 0x86
#define GET_DEF 0x87
#define VS_PROBE 0x01
#define VS_COMMIT 0x02
#define VC_REQUEST_ERROR_CODE 0x02
#define VS_STREAM_ERROR_CODE 0x06

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int usable(const struct wsmuvc_format *f)
{
    if (f->width == 0 || f->height == 0 || f->width > 4096 || f->height > 4096 || f->interval_100ns < 41666 /* 240 fps */)
        return 0;
    if (f->fourcc == WSMUVC_FMT_YUY2) return (f->width & 1u) == 0 && f->max_bytes >= (uint32_t)f->width * f->height * 2u;
    return f->fourcc == WSMUVC_FMT_MJPG && f->max_bytes > 0;
}

int uvc_init(struct uvc_state *s, const struct uvc_config *cfg)
{
    uint32_t i;
    uint8_t nm = 0, ny = 0;
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    if (s->cfg.nformats > WSMUVC_MAX_FORMATS) s->cfg.nformats = WSMUVC_MAX_FORMATS;
    for (i = 0; i < s->cfg.nformats; i++) {
        if (!usable(&s->cfg.formats[i])) continue;
        if (s->cfg.formats[i].fourcc == WSMUVC_FMT_MJPG) nm++;
        else ny++;
    }
    if (!nm && !ny) return -1;
    s->mjpeg_index = nm ? 1 : 0;
    s->yuy2_index = ny ? (uint8_t)(nm ? 2 : 1) : 0;
    s->n_usb_formats = (uint8_t)((nm ? 1 : 0) + (ny ? 1 : 0));
    nm = ny = 0;
    for (i = 0; i < s->cfg.nformats; i++) {
        const struct wsmuvc_format *f = &s->cfg.formats[i];
        if (!usable(f)) continue;
        if (f->fourcc == WSMUVC_FMT_MJPG) { s->map[i].fmt_index = s->mjpeg_index; s->map[i].frame_index = ++nm; }
        else { s->map[i].fmt_index = s->yuy2_index; s->map[i].frame_index = ++ny; }
    }
    /* default probe: the first usable format */
    for (i = 0; i < s->cfg.nformats; i++) {
        if (!s->map[i].fmt_index) continue;
        memset(s->probe, 0, sizeof(s->probe));
        s->probe[2] = s->map[i].fmt_index;
        s->probe[3] = s->map[i].frame_index;
        put32(s->probe + 4, s->cfg.formats[i].interval_100ns);
        break;
    }
    return 0;
}

int uvc_lookup(const struct uvc_state *s, uint8_t usb_format, uint8_t usb_frame)
{
    uint32_t i;
    for (i = 0; i < s->cfg.nformats; i++)
        if (s->map[i].fmt_index && s->map[i].fmt_index == usb_format && s->map[i].frame_index == usb_frame) return (int)i + 1;
    return 0;
}

/* --- descriptors --- */
struct buf {
    uint8_t *p;
    size_t cap, len;
    int overflow;
};
static uint8_t *take(struct buf *b, size_t n)
{
    uint8_t *r;
    if (b->len + n > b->cap) { b->overflow = 1; return NULL; }
    r = b->p + b->len;
    memset(r, 0, n);
    b->len += n;
    return r;
}

static void frame_desc(struct buf *b, uint8_t subtype, uint8_t index, const struct wsmuvc_format *f)
{
    uint8_t *d = take(b, 30);   /* one discrete interval */
    uint32_t fps_x = 10000000u / f->interval_100ns + 1, bits = f->fourcc == WSMUVC_FMT_YUY2 ? 16u : 8u;
    uint32_t rate = (uint32_t)f->width * f->height * bits * fps_x;
    if (!d) return;
    d[0] = 30; d[1] = CS_INTERFACE; d[2] = subtype; d[3] = index;
    d[4] = 0;                                   /* bmCapabilities */
    put16(d + 5, f->width); put16(d + 7, f->height);
    put32(d + 9, rate / 4); put32(d + 13, rate);   /* min/max bit rate */
    put32(d + 17, f->max_bytes);                /* dwMaxVideoFrameBufferSize */
    put32(d + 21, f->interval_100ns);           /* default interval */
    d[25] = 1;                                  /* bFrameIntervalType: 1 discrete */
    put32(d + 26, f->interval_100ns);
}

static void color_desc(struct buf *b)
{
    uint8_t *d = take(b, 6);
    if (!d) return;
    d[0] = 6; d[1] = CS_INTERFACE; d[2] = 0x0D; d[3] = 1; d[4] = 1; d[5] = 4;   /* BT.709 primaries/transfer, SMPTE 170M */
}

static void interface(struct buf *b, uint8_t num, uint8_t alt, uint8_t neps, uint8_t subclass)
{
    uint8_t *d = take(b, 9);
    if (!d) return;
    d[0] = 9; d[1] = 4; d[2] = num; d[3] = alt; d[4] = neps; d[5] = 0x0E; d[6] = subclass; d[7] = 0; d[8] = 0;
}

static void endpoint(struct buf *b, enum uvc_transfer t)
{
    uint8_t *d = take(b, 7);
    if (!d) return;
    d[0] = 7; d[1] = 5; d[2] = UVC_EP_VIDEO;
    if (t == UVC_BULK) { d[3] = 0x02; put16(d + 4, 512); d[6] = 0; }
    else { d[3] = 0x05; put16(d + 4, 1024u | (2u << 11)); d[6] = 1; }   /* iso async, 3 x 1024 per microframe */
}

size_t uvc_config_descriptor(const struct uvc_state *s, uint8_t *out, size_t cap)
{
    struct buf b = { out, cap, 0, 0 };
    uint8_t *cfg, *vc_hdr, *vs_hdr, *d;
    size_t vc_start, vs_start;
    uint32_t i;
    uint8_t nm = 0, ny = 0;
    for (i = 0; i < s->cfg.nformats; i++) {
        if (s->map[i].fmt_index == s->mjpeg_index && s->mjpeg_index) nm++;
        else if (s->map[i].fmt_index) ny++;
    }
    cfg = take(&b, 9);
    if (cfg) {
        cfg[0] = 9; cfg[1] = 2; cfg[4] = 2; cfg[5] = 1; cfg[6] = 0; cfg[7] = 0x80; cfg[8] = 250;   /* 500 mA, bus powered */
    }
    /* interface association: VC + VS form one video function */
    d = take(&b, 8);
    if (d) { d[0] = 8; d[1] = 0x0B; d[2] = UVC_IF_CONTROL; d[3] = 2; d[4] = 0x0E; d[5] = 0x03; d[6] = 0; d[7] = 0; }
    /* VideoControl: header, camera input terminal 1 -> streaming output terminal 2. No interrupt endpoint (optional). */
    interface(&b, UVC_IF_CONTROL, 0, 0, 0x01);
    vc_start = b.len;
    vc_hdr = take(&b, 13);
    if (vc_hdr) {
        vc_hdr[0] = 13; vc_hdr[1] = CS_INTERFACE; vc_hdr[2] = 0x01; put16(vc_hdr + 3, 0x0110);
        put32(vc_hdr + 7, 48000000); vc_hdr[11] = 1; vc_hdr[12] = UVC_IF_STREAMING;
    }
    d = take(&b, 18);
    if (d) { d[0] = 18; d[1] = CS_INTERFACE; d[2] = 0x02; d[3] = 1; put16(d + 4, 0x0201); d[14] = 3; }   /* ITT_CAMERA, no controls */
    d = take(&b, 9);
    if (d) { d[0] = 9; d[1] = CS_INTERFACE; d[2] = 0x03; d[3] = 2; put16(d + 4, 0x0101); d[7] = 1; }    /* TT_STREAMING, source 1 */
    if (vc_hdr) put16(vc_hdr + 5, (uint32_t)(b.len - vc_start));
    /* VideoStreaming alt 0: bulk endpoint here; for iso alt 0 has no bandwidth and alt 1 carries the endpoint */
    interface(&b, UVC_IF_STREAMING, 0, s->cfg.transfer == UVC_BULK ? 1 : 0, 0x02);
    vs_start = b.len;
    vs_hdr = take(&b, (size_t)13 + s->n_usb_formats);
    if (vs_hdr) {
        vs_hdr[0] = (uint8_t)(13 + s->n_usb_formats); vs_hdr[1] = CS_INTERFACE; vs_hdr[2] = 0x01;
        vs_hdr[3] = s->n_usb_formats;           /* [4..5] wTotalLength below */
        vs_hdr[6] = UVC_EP_VIDEO;               /* bEndpointAddress */
        vs_hdr[7] = 0;                          /* bmInfo */
        vs_hdr[8] = 2;                          /* bTerminalLink: output terminal 2 */
        vs_hdr[9] = 0; vs_hdr[10] = 0; vs_hdr[11] = 0;   /* no still capture, no trigger */
        vs_hdr[12] = 1;                         /* bControlSize; bmaControls all 0 */
    }
    if (s->mjpeg_index) {
        d = take(&b, 11);
        if (d) { d[0] = 11; d[1] = CS_INTERFACE; d[2] = 0x06; d[3] = s->mjpeg_index; d[4] = nm; d[5] = 1; d[6] = 1; }
        for (i = 0; i < s->cfg.nformats; i++)
            if (s->map[i].fmt_index == s->mjpeg_index) frame_desc(&b, 0x07, s->map[i].frame_index, &s->cfg.formats[i]);
        color_desc(&b);
    }
    if (s->yuy2_index) {
        static const uint8_t yuy2_guid[16] = { 'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
        d = take(&b, 27);
        if (d) {
            d[0] = 27; d[1] = CS_INTERFACE; d[2] = 0x04; d[3] = s->yuy2_index; d[4] = ny;
            memcpy(d + 5, yuy2_guid, 16);
            d[21] = 16; d[22] = 1;
        }
        for (i = 0; i < s->cfg.nformats; i++)
            if (s->map[i].fmt_index == s->yuy2_index && s->yuy2_index) frame_desc(&b, 0x05, s->map[i].frame_index, &s->cfg.formats[i]);
        color_desc(&b);
    }
    if (vs_hdr) put16(vs_hdr + 4, (uint32_t)(b.len - vs_start));
    if (s->cfg.transfer == UVC_BULK) {
        endpoint(&b, UVC_BULK);
    } else {
        interface(&b, UVC_IF_STREAMING, 1, 1, 0x02);
        endpoint(&b, UVC_ISO);
    }
    if (b.overflow) return 0;
    if (cfg) put16(cfg + 2, (uint32_t)b.len);
    return b.len;
}

/* --- probe / commit --- */
static void fill_probe(const struct uvc_state *s, uint8_t *p, int mb)
{
    const struct wsmuvc_format *f = &s->cfg.formats[mb - 1];
    uint8_t hint0 = p[0], hint1 = p[1];
    memset(p, 0, UVC_PROBE_LEN);
    p[0] = hint0; p[1] = hint1;
    p[2] = s->map[mb - 1].fmt_index;
    p[3] = s->map[mb - 1].frame_index;
    put32(p + 4, f->interval_100ns);             /* the one interval each frame offers */
    put32(p + 18, f->max_bytes);                 /* dwMaxVideoFrameSize */
    put32(p + 22, s->cfg.transfer == UVC_BULK ? UVC_BULK_PAYLOAD : UVC_ISO_PACKET);   /* dwMaxPayloadTransferSize */
    put32(p + 26, 48000000);                     /* dwClockFrequency */
    p[30] = 0x03;                                /* bmFramingInfo: FID and EOF are used */
    p[31] = 1; p[32] = 1; p[33] = 1;             /* payload format versions */
}

int uvc_vs_request(struct uvc_state *s, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint8_t *data, uint16_t len)
{
    const uint8_t cs = (uint8_t)(wValue >> 8);
    uint8_t *cur;
    int mb;
    if (cs == VS_STREAM_ERROR_CODE && bRequest == GET_CUR && len >= 1) { data[0] = 0; return 1; }
    if (cs != VS_PROBE && cs != VS_COMMIT) return -1;
    cur = cs == VS_PROBE ? s->probe : s->commit;
    if (bmRequestType == 0x21 && bRequest == SET_CUR) {
        uint8_t req[UVC_PROBE_LEN];
        if (len < 26) return -1;                 /* UVC 1.0 hosts send 26 bytes */
        memset(req, 0, sizeof(req));
        memcpy(req, data, len < UVC_PROBE_LEN ? len : UVC_PROBE_LEN);
        mb = uvc_lookup(s, req[2], req[3]);
        if (!mb) {
            if (cs == VS_COMMIT) return -1;
            mb = uvc_lookup(s, s->probe[2], s->probe[3]);   /* unknown pair in a probe: answer with the current choice */
            if (!mb) return -1;
        }
        memcpy(cur, req, 2);                     /* keep bmHint */
        fill_probe(s, cur, mb);
        if (cs == VS_COMMIT) s->committed = mb;
        return 0;
    }
    if (bmRequestType != 0xA1) return -1;
    switch (bRequest) {
    case GET_INFO: if (len < 1) return -1; data[0] = 0x03; return 1;   /* GET and SET supported */
    case GET_LEN: if (len < 2) return -1; put16(data, UVC_PROBE_LEN); return 2;
    case GET_CUR: case GET_MIN: case GET_MAX: case GET_DEF: case GET_RES: {
        uint8_t tmp[UVC_PROBE_LEN];
        uint16_t n = len < UVC_PROBE_LEN ? len : UVC_PROBE_LEN;
        if (bRequest == GET_CUR) {
            memcpy(tmp, cur, sizeof(tmp));
            mb = uvc_lookup(s, tmp[2], tmp[3]);
            if (mb && get32(tmp + 18) == 0) fill_probe(s, tmp, mb);
        } else if (bRequest == GET_RES) {
            memset(tmp, 0, sizeof(tmp));
        } else {
            memset(tmp, 0, sizeof(tmp));
            mb = uvc_lookup(s, s->probe[2], s->probe[3]);
            if (bRequest == GET_DEF || !mb) {
                uint32_t i;
                for (i = 0; i < s->cfg.nformats && !s->map[i].fmt_index; i++) {}
                mb = i < s->cfg.nformats ? (int)i + 1 : 0;
            }
            if (!mb) return -1;
            fill_probe(s, tmp, mb);
        }
        memcpy(data, tmp, n);
        return n;
    }
    default: return -1;
    }
}

int uvc_vc_request(struct uvc_state *s, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint8_t *data, uint16_t len)
{
    (void)s;
    if (bmRequestType == 0xA1 && (wValue >> 8) == VC_REQUEST_ERROR_CODE && (bRequest == GET_CUR || bRequest == GET_INFO) && len >= 1) {
        data[0] = bRequest == GET_INFO ? 0x01 : 0x00;
        return 1;
    }
    return -1;
}

/* --- payloads: 2-byte header {bHeaderLength = 2, bmHeaderInfo = EOH | EOF? | FID} --- */
void uvc_pk_start(struct uvc_packetizer *p, const uint8_t *img, uint32_t len)
{
    p->img = img;
    p->len = len;
    p->off = 0;
    p->fid ^= 1u;
    p->active = len > 0;
}

uint32_t uvc_pk_next(struct uvc_packetizer *p, uint8_t *out, uint32_t max)
{
    uint32_t n;
    if (!p->active || max <= 2) return 0;
    n = p->len - p->off;
    if (n > max - 2) n = max - 2;
    out[0] = 2;
    out[1] = (uint8_t)(0x80u | (p->fid & 1u) | (p->off + n == p->len ? 0x02u : 0u));
    memcpy(out + 2, p->img + p->off, n);
    p->off += n;
    if (p->off == p->len) p->active = 0;
    return n + 2;
}
