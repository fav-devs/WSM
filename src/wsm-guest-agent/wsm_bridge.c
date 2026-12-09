#define _POSIX_C_SOURCE 200809L
#include "wsm_bridge.h"
#include "common/wsm_b64.h"
#include "common/wsm_outbox.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

int (*wsm_bridge_openurl_hook)(const char *support, const char *url);

#define MAX_CMD 65536

int wsm_bridge_command(const char *support, const char *line, FILE *reply) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
    if (n == 4 && !strncmp(line, "PING", 4)) { fputs("PONG\n", reply); fflush(reply); return 0; }
    if (n > 11 && !strncmp(line, "NOTIFY_ACK ", 11)) {
        char id[80];
        size_t k = n - 11;
        if (k >= sizeof id) return 1;
        memcpy(id, line + 11, k); id[k] = 0;
        int rc = wsm_outbox_ack(support, id);
        return rc < 0 ? 1 : 0;                       // unknown id: already acked or expired, fine
    }
    if (n > 8 && !strncmp(line, "OPENURL ", 8)) {
        uint8_t *url; size_t ul;
        if (!wsm_bridge_openurl_hook) { fprintf(stderr, "bridge: OPENURL not supported by this build\n"); return 1; }
        if (wsm_b64_decode(line + 8, n - 8, &url, &ul) != 0) { fprintf(stderr, "bridge: OPENURL: bad base64\n"); return 1; }
        int rc = strlen((char *)url) == ul ? wsm_bridge_openurl_hook(support, (const char *)url) : 1;   // no NUL inside
        free(url);
        return rc;
    }
    fprintf(stderr, "bridge: ignored command (%zu bytes)\n", n);
    return 1;
}

static int run_bridge(const char *support) {
    signal(SIGPIPE, SIG_IGN);
    wsm_outbox_recover(support, wsm_now_ms());
    char *acc = (char *)malloc(MAX_CMD + 1);
    if (!acc) return 1;
    size_t len = 0;
    int discarding = 0;
    int64_t touched = 0;
    for (;;) {
        int64_t now = wsm_now_ms();
        if (now - touched >= 5000 || now < touched) { wsm_host_seen_touch(support); touched = now; }
        if (wsm_outbox_drain(support, stdout, wsm_now_ms()) < 0) { free(acc); return 1; }   // host gone
        fd_set r;
        FD_ZERO(&r);
        FD_SET(0, &r);
        struct timeval tv = { 0, 250 * 1000 };
        int s = select(1, &r, NULL, NULL, &tv);
        if (s < 0) { if (errno == EINTR) continue; break; }
        if (s == 0) continue;
        char buf[4096];
        ssize_t got = read(0, buf, sizeof buf);
        if (got < 0) { if (errno == EINTR) continue; break; }
        if (got == 0) break;                          // stdin closed: the ssh session ended
        for (ssize_t i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (!discarding) { acc[len] = 0; wsm_bridge_command(support, acc, stdout); }
                len = 0; discarding = 0;
            } else if (!discarding) {
                if (len < MAX_CMD) acc[len++] = c;
                else { discarding = 1; fprintf(stderr, "bridge: command too long, dropped\n"); }
            }
        }
    }
    wsm_outbox_drain(support, stdout, wsm_now_ms());
    free(acc);
    return 0;
}

int wsm_bridge_main(int argc, const char **argv) {
    char support[1024];
    if (wsm_support_dir(support, sizeof support) != 0) { fprintf(stderr, "wsm-guest-agent: HOME is not set\n"); return 2; }
    if (wsm_outbox_prepare(support) != 0) { fprintf(stderr, "wsm-guest-agent: cannot create %s/outbox\n", support); return 2; }
    const char *sub = argc > 1 ? argv[1] : "";
    if (!strcmp(sub, "drain") || !strcmp(sub, "cmd")) wsm_host_seen_touch(support);
    if (!strcmp(sub, "bridge")) return run_bridge(support);
    if (!strcmp(sub, "drain")) {
        signal(SIGPIPE, SIG_IGN);
        wsm_outbox_recover(support, wsm_now_ms());
        return wsm_outbox_drain(support, stdout, wsm_now_ms()) < 0 ? 1 : 0;
    }
    if (!strcmp(sub, "cmd") && argc >= 3) {
        char line[MAX_CMD];
        int k = snprintf(line, sizeof line, "%s%s%s", argv[2], argc >= 4 ? " " : "", argc >= 4 ? argv[3] : "");
        if (k < 0 || (size_t)k >= sizeof line) return 2;
        int rc = wsm_bridge_command(support, line, stdout);
        return rc == 0 ? 0 : 1;
    }
    fprintf(stderr, "usage: wsm-guest-agent bridge | drain | cmd <COMMAND> [ARG]\n");
    return 2;
}
