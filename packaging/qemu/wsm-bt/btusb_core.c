/* btusb_core.c - see btusb_core.h. Plain C, no QEMU. */
#include "btusb_core.h"

#include <string.h>

int btusb_is_hci_command(uint8_t bmRequestType, uint16_t wIndex)
{
    /* Host-to-device, class; recipient the device (Bluetooth spec) or the HCI interface 0 (macOS: 0x21). bRequest is
       not checked: the spec says 0, but macOS 12+ sends 0xE0, and real controllers ignore it. */
    if ((bmRequestType & 0x80) != 0 || (bmRequestType & 0x60) != 0x20) return 0;
    if ((bmRequestType & 0x1f) == 0) return 1;
    return (bmRequestType & 0x1f) == 1 && (wIndex & 0xff) == 0;
}

int btusb_dfu_request(uint8_t bmRequestType, uint8_t bRequest, uint8_t *data, uint32_t max)
{
    enum { DETACH = 0, DNLOAD = 1, UPLOAD = 2, GETSTATUS = 3, CLRSTATUS = 4, GETSTATE = 5, ABORT = 6, APP_IDLE = 0 };
    if ((bmRequestType & 0x7f) != 0x21) return -1;                   /* class, interface */
    if (bmRequestType & 0x80) {
        if (bRequest == GETSTATUS && max >= 6) {
            data[0] = 0;                                              /* OK */
            data[1] = data[2] = data[3] = 0;                          /* poll timeout */
            data[4] = APP_IDLE;
            data[5] = 0;                                              /* iString */
            return 6;
        }
        if (bRequest == GETSTATE && max >= 1) {
            data[0] = APP_IDLE;
            return 1;
        }
        return -1;
    }
    return bRequest == CLRSTATUS || bRequest == ABORT ? 0 : -1;      /* no DETACH: no firmware download */
}

void btusb_setup_words(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                       uint32_t out[2])
{
    out[0] = (uint32_t)bmRequestType | (uint32_t)bRequest << 8 | (uint32_t)wValue << 16;
    out[1] = (uint32_t)wIndex | (uint32_t)wLength << 16;
}

int btusb_cmd_check(const uint8_t *d, uint32_t n)
{
    if (n < 3 || n > 3u + 255u) return -1;
    return (uint32_t)d[2] + 3u == n ? 0 : -1;
}

void btusb_acl_feed(struct btusb_acl_rx *r, const uint8_t *d, uint32_t n, btusb_emit_fn emit, void *opaque)
{
    while (n) {
        uint32_t want, take;
        if (r->have < 4) {
            want = 4;
        } else {
            want = 4u + (uint32_t)(r->buf[2] | r->buf[3] << 8);
            if (want > BTUSB_ACL_MAX) {   /* longer than the controller allows: cannot resync inside this stream */
                r->dropped++;
                r->have = 0;
                return;
            }
        }
        take = want - r->have;
        if (take > n) take = n;
        memcpy(r->buf + r->have, d, take);
        r->have += take;
        d += take;
        n -= take;
        if (r->have >= 4) {
            uint32_t total = 4u + (uint32_t)(r->buf[2] | r->buf[3] << 8);
            if (total > BTUSB_ACL_MAX) continue;   /* reported at the top of the loop (or on the next feed) */
            if (r->have == total) {
                emit(opaque, r->buf, total);
                r->have = 0;
            }
        }
    }
    if (r->have >= 4 && 4u + (uint32_t)(r->buf[2] | r->buf[3] << 8) > BTUSB_ACL_MAX) {
        r->dropped++;
        r->have = 0;
    }
}

void btusb_init(struct btusb_core *c, void *link)
{
    memset(c, 0, sizeof(*c));
    c->link = link;
}

void btusb_reset(struct btusb_core *c)
{
    c->rx.have = 0;
    c->evt.len = c->evt.off = 0;
    c->acl.len = c->acl.off = 0;
}

unsigned btusb_fill(struct btusb_core *c)
{
    for (;;) {
        uint8_t type = wsmbt_peek_type(c->link, WSMBT_C2H), got = 0;
        struct btusb_slot *s;
        int32_t n;
        if (type == WSMBT_EVT) {
            s = &c->evt;
        } else if (type == WSMBT_ACL) {
            s = &c->acl;
        } else if (type == 0) {
            break;                                     /* empty */
        } else if (type == WSMBT_CORRUPT) {
            uint8_t tmp[4];
            (void)wsmbt_pop(c->link, WSMBT_C2H, &got, tmp, sizeof(tmp));   /* skips the corrupt ring */
            continue;
        } else {
            s = NULL;                                  /* SCO or unknown: drop */
        }
        if (s && s->len) break;                        /* that endpoint has not taken its packet yet */
        if (s) {
            n = wsmbt_pop(c->link, WSMBT_C2H, &got, s->buf, sizeof(s->buf));
            if (n > 0) {
                s->len = (uint32_t)n;
                s->off = 0;
            }
        } else {
            uint8_t drop[WSMBT_MAX_PACKET];
            if (wsmbt_pop(c->link, WSMBT_C2H, &got, drop, sizeof(drop)) > 0) c->dropped_sco++;
        }
    }
    return (c->evt.len ? 1u : 0u) | (c->acl.len ? 2u : 0u);
}

uint32_t btusb_take(struct btusb_slot *s, uint8_t *out, uint32_t max)
{
    uint32_t n;
    if (!s->len) return 0;
    n = s->len - s->off;
    if (n > max) n = max;
    memcpy(out, s->buf + s->off, n);
    s->off += n;
    if (s->off >= s->len) s->len = s->off = 0;
    return n;
}
