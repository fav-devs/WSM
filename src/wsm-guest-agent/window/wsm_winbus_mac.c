/*
 * wsm-winbus: window pictures over the WSM bus (docs/window-bus.md). A LaunchAgent (com.wsm.winbus, `wsmg agents
 * enable winbus`) that opens the WSMBUS_CLASS_WINDOW channel and relays it to wsm_winshot's TCP port, so window mode
 * needs no ssh tunnel: the host reads the helper's frames straight from shared memory.
 *
 *   wsm-winbus run [--port 4445]      the agent (stays up; waits for the bus and the channel, reopens after a close)
 *   wsm-winbus status                 one line: is the channel present / open
 *
 * Nothing here knows the picture format: bytes from the helper go up as WIN_BYTES frames, the host's commands come down
 * and are written to the helper. A WIN_RESET from the host starts a new session (new connection to the helper).
 * Needs WsmBus.kext with class 7 allowed for user clients (bus/kext/WsmBusPCI.cpp userClassAllowed) and a wsmd that
 * announces the window device (WSM_WINDOW_BUS, on by default).
 */
#include "wsm_bus_client.h"
#include "wsm_winbus_core.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

struct mac_ctx {
    wsmbus_client *bus;
    struct wsmbus_channel *ch;
    int port;
};

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char ts[32];
    va_list ap;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "%s wsm-winbus: ", ts);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void io_notify(void *ctx)
{
    struct mac_ctx *m = (struct mac_ctx *)ctx;
    wsmbus_client_notify(m->bus, m->ch);
}

static int io_wait_room(void *ctx)
{
    (void)ctx;
    /* The host frees room as it decodes (and rings us, but the down side owns the wait call): a short sleep is enough;
       a full g2h ring means the host is the slow side anyway. */
    struct timespec ts = { 0, 500 * 1000 };
    nanosleep(&ts, NULL);
    return g_stop ? 1 : 0;
}

static int io_connect(void *ctx)
{
    struct mac_ctx *m = (struct mac_ctx *)ctx;
    struct sockaddr_in a;
    int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)m->port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        logf_("cannot reach wsm_winshot on 127.0.0.1:%d (is com.wsm.winshot loaded?)", m->port);
        close(fd);
        return -1;
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return fd;
}

/* One open channel, until it closes or we stop. */
static void serve_channel(wsmbus_client *c, struct wsmbus_channel *ch, int port)
{
    struct mac_ctx m = { c, ch, port };
    struct wsmwin_io io = { io_notify, io_wait_room, io_connect, &m };
    struct wsmwin_relay r;
    pthread_t up;
    time_t last_check = 0;
    wsmwin_relay_init(&r, &ch->rx, &ch->tx, &io, 0);
    if (pthread_create(&up, NULL, wsmwin_relay_up, &r) != 0) {
        wsmwin_relay_destroy(&r);
        return;
    }
    while (!g_stop) {
        uint64_t got = 0;
        int rc = wsmwin_relay_down(&r);
        if (rc < 0) { logf_("h2g ring broken (%d): closing the channel", rc); break; }
        if (rc == 0 && wsmbus_ring_consumer_prepare_wait(&ch->rx))
            wsmbus_client_wait(c, 1ull << ch->chan, 500, &got);
        if (time(NULL) != last_check) {          /* the channel may have closed (host restart, device removed) */
            struct wsmbus_uc_device d;
            last_check = time(NULL);
            if (wsmbus_client_device(c, ch->chan, &d) != 0 || !d.mine || d.gen != ch->gen) {
                logf_("channel %u closed by the host", ch->chan);
                break;
            }
        }
    }
    wsmwin_relay_stop(&r);
    pthread_join(up, NULL);
    logf_("relay done: %llu sessions, %llu connects, %llu MB up", (unsigned long long)r.sessions,
          (unsigned long long)r.connects, (unsigned long long)(r.bytes_up >> 20));
    wsmwin_relay_destroy(&r);
}

static int cmd_run(int port)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    int backoff = 1;
    while (!g_stop) {
        wsmbus_client *c = NULL;
        struct wsmbus_uc_device d;
        struct wsmbus_channel ch;
        struct wsmbus_window_open op = { 1, (uint32_t)port };
        int32_t status = 0;
        if (wsmbus_client_open(&c) != 0) { sleep((unsigned)backoff); backoff = backoff < 30 ? backoff * 2 : 30; continue; }
        if (wsmbus_client_find(c, WSMBUS_CLASS_WINDOW, NULL, &d) < 0) {
            wsmbus_client_close(c);                  /* no window device announced (older wsmd, or turned off) */
            sleep((unsigned)backoff); backoff = backoff < 30 ? backoff * 2 : 30;
            continue;
        }
        if (wsmbus_client_open_channel(c, &d, &op, sizeof(op), &ch, &status) != 0 || status != 0) {
            logf_("open refused (%d)", (int)status);
            wsmbus_client_close(c);
            sleep((unsigned)backoff); backoff = backoff < 30 ? backoff * 2 : 30;
            continue;
        }
        backoff = 1;
        logf_("window channel %u open: relaying to wsm_winshot on port %d", ch.chan, port);
        serve_channel(c, &ch, port);
        wsmbus_client_close_channel(c, &ch);
        wsmbus_client_close(c);
        if (!g_stop) sleep(1);
    }
    return 0;
}

static int cmd_status(void)
{
    wsmbus_client *c = NULL;
    struct wsmbus_uc_device d;
    if (wsmbus_client_open(&c) != 0) { printf("no WSM bus in this Mac\n"); return 1; }
    if (wsmbus_client_find(c, WSMBUS_CLASS_WINDOW, NULL, &d) < 0) { printf("no window device announced by the PC\n"); wsmbus_client_close(c); return 1; }
    printf("window device on channel %u: %s\n", d.chan, d.mine ? "open (here)" : d.open_state == 2 /* WSMBUS_OS_OPEN, wsm_bus_core.h */ ? "open (another process)" : "not open");
    wsmbus_client_close(c);
    return 0;
}

int winbus_main(int argc, char **argv)
{
    int port = 4445;
    if (argc >= 2 && strcmp(argv[1], "status") == 0) return cmd_status();
    if (argc >= 2 && strcmp(argv[1], "run") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
            else { fprintf(stderr, "wsm-winbus: unknown option %s\n", argv[i]); return 2; }
        }
        if (port <= 0 || port > 65535) { fprintf(stderr, "wsm-winbus: bad port\n"); return 2; }
        return cmd_run(port);
    }
    fprintf(stderr, "usage: wsm-agent winbus run [--port 4445] | wsm-agent winbus status\n");
    return 2;
}
