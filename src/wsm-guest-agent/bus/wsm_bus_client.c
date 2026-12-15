/* wsm_bus_client.c - see wsm_bus_client.h. macOS only (IOKit). */
#include "wsm_bus_client.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>

struct wsmbus_client {
    io_connect_t conn;
};

static int ioret(kern_return_t kr)
{
    switch (kr) {
    case KERN_SUCCESS: return 0;
    case kIOReturnNotFound: return WSMBUS_E_NOENT;
    case kIOReturnBusy: return WSMBUS_E_BUSY;
    case kIOReturnNotPermitted:
    case kIOReturnNotPrivileged: return WSMBUS_E_PERM;
    case kIOReturnNotReady: return WSMBUS_E_AGAIN;
    case kIOReturnBadArgument: return WSMBUS_E_INVAL;
    default: return WSMBUS_E_IO;
    }
}

int wsmbus_client_open(wsmbus_client **out)
{
    io_service_t svc;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr;
    wsmbus_client *c;

    *out = NULL;
    svc = IOServiceGetMatchingService(MACH_PORT_NULL /* = default main port on every macOS */, IOServiceMatching("WsmBusPCI"));
    if (svc == IO_OBJECT_NULL) return WSMBUS_E_NOENT;
    kr = IOServiceOpen(svc, mach_task_self(), WSMBUS_UC_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return ioret(kr);
    c = (wsmbus_client *)calloc(1, sizeof(*c));
    if (!c) {
        IOServiceClose(conn);
        return WSMBUS_E_IO;
    }
    c->conn = conn;
    *out = c;
    return 0;
}

void wsmbus_client_close(wsmbus_client *c)
{
    if (!c) return;
    IOServiceClose(c->conn);   /* the kext closes every channel we held and revokes the mappings */
    free(c);
}

int wsmbus_client_info(wsmbus_client *c, struct wsmbus_client_info *info)
{
    uint64_t o[6] = {0};
    uint32_t n = 6;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_GET_INFO, NULL, 0, o, &n);
    if (kr != KERN_SUCCESS) return ioret(kr);
    info->version = (uint32_t)o[0];
    info->session = (uint32_t)o[1];
    info->host_epoch = (uint32_t)o[2];
    info->guest_epoch = (uint32_t)o[3];
    info->proto_errors = o[4];
    info->present_mask = o[5];
    return 0;
}

int wsmbus_client_device(wsmbus_client *c, uint32_t chan, struct wsmbus_uc_device *d)
{
    uint64_t in = chan;
    size_t sz = sizeof(*d);
    kern_return_t kr = IOConnectCallMethod(c->conn, WSMBUS_UC_GET_DEVICE, &in, 1, NULL, 0, NULL, NULL, d, &sz);
    if (kr == KERN_SUCCESS) d->name[sizeof(d->name) - 1] = 0;
    return ioret(kr);
}

int wsmbus_client_descriptor(wsmbus_client *c, uint32_t chan, void *buf, uint32_t *len)
{
    uint64_t in = chan;
    size_t sz = *len;
    kern_return_t kr = IOConnectCallMethod(c->conn, WSMBUS_UC_GET_DESC, &in, 1, NULL, 0, NULL, NULL, buf, &sz);
    *len = (uint32_t)sz;
    return ioret(kr);
}

int wsmbus_client_find(wsmbus_client *c, uint32_t dev_class, const char *name_part, struct wsmbus_uc_device *d)
{
    struct wsmbus_client_info info;
    uint32_t ch;
    int rc = wsmbus_client_info(c, &info);
    if (rc) return rc;
    for (ch = 1; ch < WSMBUS_MAX_CHANNELS; ch++) {
        if (!((info.present_mask >> ch) & 1)) continue;
        if (wsmbus_client_device(c, ch, d) != 0 || d->dev_class != dev_class) continue;
        if (name_part && !strstr(d->name, name_part)) continue;
        return (int)ch;
    }
    return WSMBUS_E_NOENT;
}

int wsmbus_client_open_channel(wsmbus_client *c, const struct wsmbus_uc_device *d, const void *params, uint32_t plen,
                               struct wsmbus_channel *ch, int32_t *status)
{
    uint64_t in[3] = { d->chan, d->gen, d->dev_class }, o[4] = {0}, st = 0;
    uint32_t n = 1;
    kern_return_t kr;
    int rc;

    memset(ch, 0, sizeof(*ch));
    *status = WSMBUS_E_IO;
    kr = IOConnectCallMethod(c->conn, WSMBUS_UC_OPEN, in, 3, params, plen, &st, &n, NULL, NULL);
    if (kr != KERN_SUCCESS) return ioret(kr);
    *status = (int32_t)(int64_t)st;
    if (*status != 0) return 0;
    n = 4;
    kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_MAP, in, 1, o, &n);
    if (kr != KERN_SUCCESS) {
        uint64_t cin = d->chan;
        IOConnectCallScalarMethod(c->conn, WSMBUS_UC_CLOSE, &cin, 1, NULL, NULL);
        return ioret(kr);
    }
    ch->chan = d->chan;
    ch->gen = d->gen;
    ch->dev_class = d->dev_class;
    ch->base = (void *)(uintptr_t)o[0];
    ch->size = o[1];
    /* sizes come from the kext, which validated the table; check them against the mapping anyway */
    if (o[2] + o[3] > o[1] || (rc = wsmbus_ring_attach(&ch->rx, ch->base, (uint32_t)o[2])) != 0 ||
        (rc = wsmbus_ring_attach(&ch->tx, (uint8_t *)ch->base + o[2], (uint32_t)o[3])) != 0) {
        wsmbus_client_close_channel(c, ch);
        return WSMBUS_E_IO;
    }
    return 0;
}

void wsmbus_client_close_channel(wsmbus_client *c, struct wsmbus_channel *ch)
{
    uint64_t in = ch->chan;
    if (!ch->chan) return;
    IOConnectCallScalarMethod(c->conn, WSMBUS_UC_CLOSE, &in, 1, NULL, NULL);
    memset(ch, 0, sizeof(*ch));
}

int wsmbus_client_notify(wsmbus_client *c, const struct wsmbus_channel *ch)
{
    uint64_t in = ch->chan;
    return ioret(IOConnectCallScalarMethod(c->conn, WSMBUS_UC_NOTIFY, &in, 1, NULL, NULL));
}

int wsmbus_client_wait(wsmbus_client *c, uint64_t mask, uint32_t timeout_ms, uint64_t *got)
{
    uint64_t in[2] = { mask, timeout_ms }, o = 0;
    uint32_t n = 1;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_WAIT, in, 2, &o, &n);
    *got = o;
    return ioret(kr);
}

int wsmbus_client_clock(wsmbus_client *c, int64_t *offset_ns, uint64_t *rtt_ns)
{
    uint64_t o[3] = {0};
    uint32_t n = 3;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_CLOCK, NULL, 0, o, &n);
    *offset_ns = (int64_t)o[0];
    *rtt_ns = o[1];
    return ioret(kr);
}

int wsmbus_client_balloon(wsmbus_client *c, uint64_t target, uint64_t max_step, struct wsmbus_balloon_state *st)
{
    uint64_t in[2] = { target, max_step }, o[5] = {0};
    uint32_t n = 5;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_BALLOON, in, 2, o, &n);
    memset(st, 0, sizeof(*st));
    if (kr == kIOReturnUnsupported) return WSMBUS_E_IO;
    if (kr != KERN_SUCCESS) return ioret(kr);
    st->bytes = o[0];
    st->released = o[1];
    st->caps = o[2];
    st->last_error = (uint32_t)o[3];
    st->max = o[4];
    return 0;
}

int wsmbus_client_free_hint(wsmbus_client *c, uint64_t max_bytes, uint64_t *done)
{
    uint64_t in[1] = { max_bytes }, o[2] = {0};
    uint32_t n = 2;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, WSMBUS_UC_FREE_HINT, in, 1, o, &n);
    *done = 0;
    /* an older kext (no such selector) or a mode without hints: the caller stops trying */
    if (kr == kIOReturnUnsupported || kr == kIOReturnBadArgument) return WSMBUS_E_IO;
    if (kr != KERN_SUCCESS) return ioret(kr);
    *done = o[0];
    return 0;
}

int wsmbus_client_mem_report(wsmbus_client *c, const struct wsmbus_mem_guest *g, struct wsmbus_mem_host *h)
{
    size_t sz = sizeof(*h);
    kern_return_t kr = IOConnectCallStructMethod(c->conn, WSMBUS_UC_MEM_REPORT, g, sizeof(*g), h, &sz);
    if (kr != KERN_SUCCESS) memset(h, 0, sizeof(*h));
    return ioret(kr);
}
