// Glue between the routing core (wsm_link.c), the outbox and the Mac:
//   - OPENURL from the host (installed into the bridge by wsm_link_install_bridge_hook),
//   - `wsm-guest-agent route [--dry-run] <url>` and `wsm-guest-agent emit-url <url>`,
//   - wsm_link_queue(), used by WSM Link Router.app to send a URL to Windows.
// Opening runs /usr/bin/open in the logged-in user's GUI session (the bridge runs under ssh, whose
// processes are outside it), the same way the host's gui_open_command does. The child never
// inherits the bridge's stdin/stdout: those carry the protocol.
#define _POSIX_C_SOURCE 200809L
#include "wsm_link.h"
#include "wsm_link_open.h"
#include "../common/wsm_b64.h"
#include "../common/wsm_outbox.h"
#include "../wsm_bridge.h"
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Scheme and host only: URLs can carry tokens, logs should not.
static void log_url(const char *what, const char *url, const char *extra) {
    wl_url u;
    if (wl_url_parse(url, &u)) fprintf(stderr, "link: %s (unparsable URL) %s\n", what, extra ? extra : "");
    else fprintf(stderr, "link: %s %s:%s%s %s\n", what, u.scheme, u.host[0] ? "//" : "", u.host, extra ? extra : "");
}

int wsm_link_queue(const char *support, const char *url) {
    if (!wl_url_clean(url)) return -1;
    size_t n = strlen(url);
    char *b64 = wsm_b64_encode_alloc((const uint8_t *)url, n);
    if (!b64) return -1;
    size_t bl = strlen(b64);
    char *line = (char *)malloc(bl + 3);
    if (!line) { free(b64); return -1; }
    line[0] = 'U'; line[1] = ' ';
    memcpy(line + 2, b64, bl + 1);
    free(b64);
    int rc = wsm_outbox_prepare(support) == 0 ? wsm_outbox_put(support, 'U', NULL, line, wsm_now_ms()) : -1;
    free(line);
    return rc;
}

// Runs argv (absolute path in argv[0]) with stdin from /dev/null and stdout sent to stderr.
// Returns the exit status, or -1. Killed after 20 s (open returns at once normally).
static int run_argv(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) { dup2(nul, 0); if (nul > 2) close(nul); }
        dup2(2, 1);
        signal(SIGPIPE, SIG_DFL);
        execv(argv[0], argv);
        _exit(127);
    }
    for (int waited = 0; waited < 2000; waited++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0 && errno != EINTR) return -1;
        struct timespec ts = { 0, 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return -1;
}

int wsm_link_open_in_gui(const char *bundle, const char *url) {
#ifdef WSM_TEST_HOOKS
    const char *rec = getenv("WSM_TEST_OPENURL_LOG");
    if (rec && *rec) {
        FILE *f = fopen(rec, "a");
        if (!f) return -1;
        fprintf(f, "%s\t%s\n", bundle && *bundle ? bundle : "-", url);
        fclose(f);
        return 0;
    }
#endif
    char uid[24];
    snprintf(uid, sizeof uid, "%ld", (long)getuid());
    struct passwd *pw = getpwuid(getuid());
    char user[256];
    snprintf(user, sizeof user, "%s", pw && pw->pw_name ? pw->pw_name : "");
    char b[WL_BUNDLE_LEN], u[WL_MAX_URL + 1];
    snprintf(b, sizeof b, "%s", bundle ? bundle : "");
    snprintf(u, sizeof u, "%s", url);
    int with_b = b[0] != 0;
    // 1. In the console user's GUI session (works from ssh with WSM's NOPASSWD sudo).
    if (user[0]) {
        char *a1[] = { "/usr/bin/sudo", "-n", "/bin/launchctl", "asuser", uid, "/usr/bin/sudo", "-n", "-u", user,
                       "/usr/bin/open", with_b ? "-b" : u, with_b ? b : NULL, with_b ? u : NULL, NULL };
        if (run_argv(a1) == 0) return 0;
    }
    // 2. Plain open (fine when already inside the GUI session).
    char *a2[] = { "/usr/bin/open", with_b ? "-b" : u, with_b ? b : NULL, with_b ? u : NULL, NULL };
    if (run_argv(a2) == 0) return 0;
    // 3. The app is gone: let LaunchServices choose (if that is the router, its loop guard sends
    //    the URL to a Mac browser).
    if (with_b) {
        char *a3[] = { "/usr/bin/open", u, NULL };
        if (run_argv(a3) == 0) return 0;
    }
    return -1;
}

static wl_config *load(const char *support) {
    wl_config *c = (wl_config *)calloc(1, sizeof *c);
    if (!c) return NULL;
    char err[256];
    if (wl_config_load(c, support, err, sizeof err)) fprintf(stderr, "link: link-rules.json ignored: %s\n", err);
    if (c->warnings[0]) fprintf(stderr, "link: link-rules.json: %s\n", c->warnings);
    return c;
}

int wsm_link_openurl(const char *support, const char *url) {
    if (!wl_openurl_allowed(url)) { log_url("OPENURL refused (scheme not allowed or bad URL)", url, NULL); return 1; }
    wl_config *c = load(support);
    if (!c) return -1;
    char *key = (char *)malloc(strlen(url) + 1);
    if (key && wl_loop_key(url, key, strlen(url) + 1) == 0)
        wl_guard_record(support, key, wsm_now_ms(), c->loop_guard_seconds);
    free(key);
    wl_decision d;
    wl_decide_openurl(c, url, &d);
    wl_config_free(c);
    free(c);
    int rc = wsm_link_open_in_gui(d.bundle, url);
    log_url(rc == 0 ? "OPENURL opened" : "OPENURL failed", url, d.bundle[0] ? d.bundle : "(default app)");
    return rc == 0 ? 0 : -1;
}

int wsm_link_install_bridge_hook(void) {
    wsm_bridge_openurl_hook = wsm_link_openurl;
    return 0;
}

// Full decision for a link clicked in the Mac, as WSM Link Router.app makes it.
static int route(const char *support, const char *url, int dry) {
    wl_config *c = load(support);
    if (!c) return 2;
    int64_t now = wsm_now_ms();
    int guard = 0;
    size_t n = strlen(url) + 1;
    char *key = (char *)malloc(n);
    if (key && wl_loop_key(url, key, n) == 0) guard = wl_guard_check(support, key, now, c->loop_guard_seconds);
    free(key);
    int64_t age = wsm_host_seen_age_ms(support, now);
    wl_decision d;
    wl_decide(c, url, guard, age >= 0 && age <= WSM_HOST_SEEN_FRESH_MS, &d);
    wl_config_free(c);
    free(c);
    if (d.target == WL_TO_WINDOWS) printf("windows\t%s\n", d.reason);
    else printf("mac\t%s\t%s\n", d.bundle[0] ? d.bundle : "-", d.reason);
    fflush(stdout);
    if (dry) return 0;
    if (d.target == WL_TO_WINDOWS) return wsm_link_queue(support, url) == 0 ? 0 : 1;
    return wsm_link_open_in_gui(d.bundle, url) == 0 ? 0 : 1;
}

int wsm_link_main(int argc, const char **argv) {
    char support[1024];
    if (wsm_support_dir(support, sizeof support) != 0) { fprintf(stderr, "wsm-guest-agent: HOME is not set\n"); return 2; }
    const char *sub = argc > 1 ? argv[1] : "";
    if (!strcmp(sub, "route") && (argc == 3 || (argc == 4 && !strcmp(argv[2], "--dry-run"))))
        return route(support, argv[argc - 1], argc == 4);
    if (!strcmp(sub, "emit-url") && argc == 3) {
        if (wsm_link_queue(support, argv[2]) != 0) { fprintf(stderr, "emit-url: not a clean URL or outbox not writable\n"); return 1; }
        return 0;
    }
    fprintf(stderr, "usage: wsm-guest-agent route [--dry-run] <url> | emit-url <url>\n");
    return 2;
}
