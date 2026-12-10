#define _POSIX_C_SOURCE 200809L
#include "wsm_bridge.h"
#include "common/wsm_apps.h"
#include "common/wsm_b64.h"
#include "common/wsm_clip.h"
#include "common/wsm_hostcmd.h"
#include "common/wsm_outbox.h"
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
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
    // Running-apps mirroring (docs/mac-apps-mirroring.md): queued for `wsm_apps watch`, which runs in
    // the GUI session. When that agent is not running, ACTIVATE falls back to `open -b`.
    const char *verbs[] = { "ACTIVATE ", "QUIT ", "HIDE " };
    for (size_t i = 0; i < sizeof verbs / sizeof verbs[0]; i++) {
        size_t vl = strlen(verbs[i]);
        if (n <= vl || strncmp(line, verbs[i], vl) != 0) continue;
        char verb[16], bundle[300];
        size_t bl = n - vl;
        if (bl >= sizeof bundle) return 1;
        memcpy(verb, line, vl - 1); verb[vl - 1] = 0;
        memcpy(bundle, line + vl, bl); bundle[bl] = 0;
        if (wsm_appcmd_put(support, verb, bundle, wsm_now_ms()) != 0) { fprintf(stderr, "bridge: %s refused\n", verb); return 1; }
        int64_t age = wsm_apps_agent_age_ms(support, wsm_now_ms());
        if (i == 0 && (age < 0 || age > 15000)) wsm_bridge_activate_fallback(bundle);
        return 0;
    }
    if (n == 9 && !strncmp(line, "APPS_SYNC", 9)) return wsm_appcmd_put(support, "SYNC", NULL, wsm_now_ms()) ? 1 : 0;
    // Host windows for WSM Companion (docs/companion.md).
    if (n > 2 && !strncmp(line, "W ", 2)) {
        uint8_t *js; size_t jl;
        if (wsm_b64_decode(line + 2, n - 2, &js, &jl) != 0) { fprintf(stderr, "bridge: W: bad base64\n"); return 1; }
        int rc = wsm_hostwin_store(support, (const char *)js, jl);
        free(js);
        if (rc) fprintf(stderr, "bridge: W: not a valid host windows document\n");
        return rc ? 1 : 0;
    }
    // Clipboard image / rich text from Windows (docs/clipboard.md): stored for `wsm_apps watch`, which
    // runs in the GUI session where NSPasteboard is dependable.
    if (n > 5 && !strncmp(line, "CLIP ", 5)) {
        uint8_t *js; size_t jl;
        if (wsm_b64_decode(line + 5, n - 5, &js, &jl) != 0) { fprintf(stderr, "bridge: CLIP: bad base64\n"); return 1; }
        int rc = wsm_clipin_store(support, (const char *)js, jl);
        free(js);
        if (rc) fprintf(stderr, "bridge: CLIP: not a valid clipboard document\n");
        return rc ? 1 : 0;
    }
    fprintf(stderr, "bridge: ignored command (%zu bytes)\n", n);
    return 1;
}

// `open -b <bundle>` in a detached grandchild (never waited for: pump must return at once).
// WSM_TEST_APPS_LOG: append "open -b <bundle>" to that file instead (tests).
void wsm_bridge_activate_fallback(const char *bundle) {
    const char *log = getenv("WSM_TEST_APPS_LOG");
    if (log && *log) {
        FILE *f = fopen(log, "a");
        if (f) { fprintf(f, "open -b %s\n", bundle); fclose(f); }
        return;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
            execl("/usr/bin/open", "open", "-g", "-b", bundle, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static FILE *devnull(void) {
    static FILE *f;
    if (!f) f = fopen("/dev/null", "w");
    return f ? f : stderr;
}

static int hostcmd_state(const char *support, char *cmd, size_t cn, char *state, size_t sn) {
    if (wsm_hostcmd_path(cmd, cn) != 0) return -1;
    int k = snprintf(state, sn, "%s/host-commands.state", support);
    return (k < 0 || (size_t)k >= sn) ? -1 : 0;
}

static void handle_inline(const char *line, void *ctx) { wsm_bridge_command((const char *)ctx, line, devnull()); }

// Runs the host's commands from ~/Library/Caches/WSM/host-commands (see wsm_hostcmd.h).
int wsm_bridge_poll_host_commands(const char *support) {
    char cmd[1100], state[1100];
    if (hostcmd_state(support, cmd, sizeof cmd, state, sizeof state)) return -1;
    return wsm_hostcmd_poll(cmd, state, WSM_HOSTCMD_ROTATE, handle_inline, (void *)support);
}

// `pump`, for the host's window reporter: run new host commands, then print every pending event
// line, and return at once. OPENURL can take seconds (it starts an app), so those commands run in
// a detached child that has neither the reporter's pipe nor its stdin.
typedef struct { const char *support; char **open; size_t n, cap; } pump_ctx;

static void handle_pump(const char *line, void *vctx) {
    pump_ctx *c = (pump_ctx *)vctx;
    if (strncmp(line, "OPENURL ", 8) != 0) { wsm_bridge_command(c->support, line, devnull()); return; }
    if (c->n == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 8;
        char **v = (char **)realloc(c->open, cap * sizeof *v);
        if (!v) return;
        c->open = v; c->cap = cap;
    }
    char *d = strdup(line);
    if (d) c->open[c->n++] = d;
}

static int run_pump(const char *support) {
    signal(SIGPIPE, SIG_IGN);
    wsm_outbox_recover(support, wsm_now_ms());
    char cmd[1100], state[1100];
    pump_ctx c = { support, NULL, 0, 0 };
    if (hostcmd_state(support, cmd, sizeof cmd, state, sizeof state) == 0)
        wsm_hostcmd_poll(cmd, state, WSM_HOSTCMD_ROTATE, handle_pump, &c);
    if (c.n) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); if (nul > 1) close(nul); }
            for (size_t i = 0; i < c.n; i++) wsm_bridge_command(support, c.open[i], devnull());
            _exit(0);
        }
        if (pid < 0)   // no child: run them here rather than lose them
            for (size_t i = 0; i < c.n; i++) wsm_bridge_command(support, c.open[i], devnull());
    }
    for (size_t i = 0; i < c.n; i++) free(c.open[i]);
    free(c.open);
    return wsm_outbox_drain(support, stdout, wsm_now_ms()) < 0 ? 1 : 0;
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
        wsm_bridge_poll_host_commands(support);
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
    if (!strcmp(sub, "drain") || !strcmp(sub, "cmd") || !strcmp(sub, "pump")) wsm_host_seen_touch(support);
    if (!strcmp(sub, "pump")) return run_pump(support);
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
    if (!strcmp(sub, "open-on-windows") && argc == 3) {
        char err[200] = "";
        if (wsm_open_on_windows(support, argv[2], wsm_now_ms(), err, sizeof err) != 0) {
            fprintf(stderr, "open-on-windows: %s\n", err);
            return 1;
        }
        return 0;
    }
    if (!strcmp(sub, "launch-on-windows") && argc == 4) {
        char err[200] = "";
        if (wsm_launch_put(support, argv[2], argv[3], wsm_now_ms(), err, sizeof err) != 0) {
            fprintf(stderr, "launch-on-windows: %s\n", err);
            return 1;
        }
        return 0;
    }
    fprintf(stderr, "usage: wsm-guest-agent pump | bridge | drain | cmd <COMMAND> [ARG] | open-on-windows <path> |\n"
                    "       launch-on-windows app|window|file|folder|url <target>\n");
    return 2;
}
