/*
 * wsmbusctl - command-line check of the WSM bus inside the Mac (first-run test plan, docs/wsm-bus.md).
 *   wsmbusctl info                 session state, epochs, errors, clock offset
 *   wsmbusctl list                 devices the Windows host announced
 *   wsmbusctl echo [count] [size]  round trips through the host's echo device (class TEST): latency and throughput
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "wsm_bus_client.h"

static const char *class_name(uint32_t c)
{
    switch (c) {
    case WSMBUS_CLASS_AUDIO_OUT: return "audio-out";
    case WSMBUS_CLASS_AUDIO_IN: return "audio-in";
    case WSMBUS_CLASS_CAMERA: return "camera";
    case WSMBUS_CLASS_HID: return "hid";
    case WSMBUS_CLASS_STATUS: return "status";
    case WSMBUS_CLASS_BLE: return "ble";
    case WSMBUS_CLASS_WINDOW: return "window";
    case WSMBUS_CLASS_TEST: return "test";
    default: return "?";
    }
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int do_echo(wsmbus_client *c, int count, uint32_t size)
{
    struct wsmbus_uc_device d;
    struct wsmbus_channel ch;
    int32_t status;
    uint8_t *buf;
    uint64_t *lat, t0;
    int i, rc;

    if (wsmbus_client_find(c, WSMBUS_CLASS_TEST, NULL, &d) < 0) {
        fprintf(stderr, "no echo device: start wsmd with the bus enabled (docs/wsm-bus.md)\n");
        return 1;
    }
    rc = wsmbus_client_open_channel(c, &d, NULL, 0, &ch, &status);
    if (rc || status) {
        fprintf(stderr, "open failed: rc %d, host status %d\n", rc, status);
        return 1;
    }
    if (size > ch.tx.max_payload) size = ch.tx.max_payload;
    buf = (uint8_t *)malloc(size ? size : 1);
    lat = (uint64_t *)calloc((size_t)count, sizeof(uint64_t));
    if (!buf || !lat) return 1;
    for (uint32_t k = 0; k < size; k++) buf[k] = (uint8_t)k;
    t0 = now_ns();
    for (i = 0; i < count; i++) {
        uint64_t s = now_ns(), got;
        struct wsmbus_frame f;
        const uint8_t *p;
        while (wsmbus_ring_write(&ch.tx, 1, 0, (uint32_t)i, s, buf, size) == WSMBUS_E_AGAIN) {}
        wsmbus_client_notify(c, &ch);
        for (;;) {
            rc = wsmbus_ring_peek(&ch.rx, &f, &p);
            if (rc == 1) break;
            if (rc < 0) { fprintf(stderr, "ring error\n"); return 1; }
            if (now_ns() - s > 50000) wsmbus_client_wait(c, 1ull << ch.chan, 100, &got);   /* spin 50 us, then sleep */
        }
        if (f.aux != (uint32_t)i || f.len != size || memcmp(p, buf, size) != 0) {
            fprintf(stderr, "echo mismatch at %d\n", i);
            return 1;
        }
        wsmbus_ring_consume(&ch.rx);
        lat[i] = now_ns() - s;
    }
    {
        double secs = (double)(now_ns() - t0) / 1e9;
        qsort(lat, (size_t)count, sizeof(uint64_t), cmp_u64);
        printf("echo: %d x %u bytes in %.3f s: p50 %.1f us, p99 %.1f us, max %.1f us, %.1f MB/s each way\n", count, size,
               secs, (double)lat[count / 2] / 1e3, (double)lat[count * 99 / 100] / 1e3, (double)lat[count - 1] / 1e3,
               (double)count * size / secs / 1e6);
    }
    wsmbus_client_close_channel(c, &ch);
    free(buf);
    free(lat);
    return 0;
}

int main(int argc, char **argv)
{
    wsmbus_client *c;
    struct wsmbus_client_info info;
    const char *cmd = argc > 1 ? argv[1] : "info";
    int rc = wsmbus_client_open(&c), ret = 0;

    if (rc) {
        fprintf(stderr, "WsmBus.kext not loaded or no wsm-bus-pci device (%d)\n", rc);
        return 2;
    }
    if (wsmbus_client_info(c, &info) != 0) {
        fprintf(stderr, "GET_INFO failed\n");
        return 2;
    }
    if (!strcmp(cmd, "info")) {
        int64_t off = 0;
        uint64_t rtt = 0;
        wsmbus_client_clock(c, &off, &rtt);
        printf("session %s, host epoch %u, guest epoch %u, protocol errors %" PRIu64 ", devices %d\n",
               info.session == 2 ? "up" : info.session == 1 ? "handshake" : "down", info.host_epoch, info.guest_epoch,
               info.proto_errors, __builtin_popcountll(info.present_mask));
        if (rtt) printf("clock: host - guest = %" PRId64 " ns (best round trip %.1f us)\n", off, (double)rtt / 1e3);
    } else if (!strcmp(cmd, "list")) {
        for (uint32_t ch = 1; ch < WSMBUS_MAX_CHANNELS; ch++) {
            struct wsmbus_uc_device d;
            if (!((info.present_mask >> ch) & 1) || wsmbus_client_device(c, ch, &d) != 0) continue;
            printf("%2u  %-9s  gen %-3u  %-7s  %s\n", ch, class_name(d.dev_class), d.gen,
                   d.open_state == 2 ? "open" : d.open_state == 1 ? "opening" : "closed", d.name);
        }
    } else if (!strcmp(cmd, "echo")) {
        int n = argc > 2 ? atoi(argv[2]) : 1000;
        uint32_t size = argc > 3 ? (uint32_t)atoi(argv[3]) : 64;
        ret = do_echo(c, n > 0 ? n : 1000, size);
    } else {
        fprintf(stderr, "usage: wsmbusctl info | list | echo [count] [size]\n");
        ret = 2;
    }
    wsmbus_client_close(c);
    return ret;
}
