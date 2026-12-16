// wsm-agent: the one compiled WSM program inside the Mac guest (docs/guest-bundle.md, "One executable").
//
// macOS TCC grants (Screen Recording, Accessibility, Post Event, Full Disk Access) attach to one signed executable
// (its path and designated requirement). The helpers used to be separate programs, each needing its own grants; they
// are now modes of this one executable, installed at ONE stable path (~/bin/wsm-agent), signed com.wsm.agent. The
// first argument selects the mode, the rest is that mode's command line, unchanged:
//
//   wsm-agent winshot ...    per-window capture + window control server (was wsm_winshot)
//   wsm-agent apps ...       running apps, menu bar, `ui` for agents (was wsm_apps)
//   wsm-agent notify ...     Mac notifications tap (was wsm_notify)
//   wsm-agent netwatch       TCP listeners pushed to the host, run as root (was wsm_netwatch)
//   wsm-agent winbus ...     window pictures over the WSM bus (was wsm-winbus)
//   wsm-agent guest ...      the legacy wsm-guest-agent verbs: pump bridge drain cmd route emit-url ... (was wsm-guest-agent)
//   wsm-agent sim ...        the iOS Simulator for agents: list boot tap swipe scroll type home screenshot geometry fps (docs/ios-simulator.md)
//   wsm-agent watchdog ...   crashes, panics, crash loops and a slow Mac, told to Windows (docs/guest-watchdog.md)
//
// The launch agents keep their separate jobs (isolation) and each runs `wsm-agent <mode> ...`. The old names
// (~/bin/wsm_winshot and so on) are forwarding shell scripts for people and older callers; a LaunchAgent must run
// ~/bin/wsm-agent itself, because TCC looks at the real executable of the process, not at what a script execs.
//
// A new compiled module is added HERE as a mode (rename its main to <mode>_main, add a row to kModes), never as a
// new executable: a new executable would need its own grants. wsm-memd stays separate (root LaunchDaemon, no grants).
#import <Foundation/Foundation.h>
#import <ApplicationServices/ApplicationServices.h>
#include <libgen.h>
#include <string.h>

int winshot_main(int argc, const char *argv[]);
int apps_main(int argc, const char **argv);
int guest_main(int argc, const char *argv[]);
int notify_main(int argc, const char *argv[]);
int netwatch_main(int argc, const char **argv);
int sim_main(int argc, const char **argv);
int watchdog_main(int argc, char **argv);
#ifdef WSM_WITH_WINBUS
int winbus_main(int argc, char **argv);
#endif

#ifndef WSM_AGENT_VERSION
#define WSM_AGENT_VERSION "1"
#endif

typedef struct {
    const char *name;       // the mode
    const char *legacy;     // the old executable name (argv[0] fallback, for symlink/hardlink callers)
    const char *usage;
} Mode;

static const Mode kModes[] = {
    {"winshot", "wsm_winshot",
     "wsm-agent winshot check [--request] | list | png <wid> <out.png> [--sck] | stream <wid>[,<wid>...] [--interval ms] [--once]\n"
     "                  | serve [--port 4445] [--bind-any] [--interval ms]   (the window server the host talks to)"},
    {"apps", "wsm_apps",
     "wsm-agent apps list | menubar [--pid N] | watch | check | activate|hide|unhide|quit <bundle>\n"
     "               | ui tree|click|type|key|screenshot|windows|drag|move|fps ...   (docs/agents.md)"},
    {"notify", "wsm_notify",
     "wsm-agent notify [run|check|once [--print] [--from-now]|dump [rec_id]] [--db <path>] [--interval <ms>]"},
    {"netwatch", "wsm_netwatch",
     "wsm-agent netwatch   (as root: LISTEN/UNLISTEN/READY lines on stdout until stdin closes; use `wsmg netwatch`)"},
    {"winbus", "wsm-winbus",
     "wsm-agent winbus run [--port 4445] | status"},
    {"guest", "wsm-guest-agent",
     "wsm-agent guest pump | bridge | drain | cmd CMD [ARG] | route URL | emit-url URL | open-on-windows PATH\n"
     "                | launch-on-windows app|window|file|folder|url TARGET | [PORT]   (legacy input/clipboard server)"},
    {"sim", "wsm_sim",
     "wsm-agent sim list | boot NAME|UDID | tap X Y | swipe X1 Y1 X2 Y2 | scroll up|down|left|right | type TEXT | home\n"
     "              | screenshot [--out FILE] | geometry | fps [--scroll DIR]   [--device NAME|UDID]   (the iOS Simulator, docs/ios-simulator.md)"},
    {"watchdog", "wsm-watchdog",
     "wsm-agent watchdog run | status [--json] | history [-n N] [--json] | scan FILE... | top [SECONDS]\n"
     "                   | config | set KEY VALUE | test-notify   [--support DIR]   (docs/guest-watchdog.md)"},
};
#define NMODES (sizeof kModes / sizeof kModes[0])

static const Mode *find_mode(const char *name) {
    for (size_t i = 0; i < NMODES; i++)
        if (!strcmp(name, kModes[i].name) || !strcmp(name, kModes[i].legacy)) return &kModes[i];
    return NULL;
}

static void usage(FILE *f) {
    fprintf(f, "usage: wsm-agent <mode> [args...]     (one executable, one set of macOS permissions)\n\nmodes:\n");
    for (size_t i = 0; i < NMODES; i++) fprintf(f, "  %s\n", kModes[i].usage);
    fprintf(f, "\nwsm-agent modes | version | self-check [--request]\n");
}

static const char *yes(BOOL b) { return b ? "granted" : "denied"; }

// Permissions of THIS executable, the ones the owner grants once: nothing is changed unless --request.
static int self_check(BOOL request) {
    BOOL sr = CGPreflightScreenCaptureAccess();
    BOOL ax = AXIsProcessTrusted();
    BOOL pe = CGPreflightPostEventAccess();
    if (request) {
        if (!sr) CGRequestScreenCaptureAccess();
        if (!ax) AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)@{(__bridge id)kAXTrustedCheckOptionPrompt: @YES});
        if (!pe) CGRequestPostEventAccess();
    }
    printf("wsm-agent %s\nmodes=", WSM_AGENT_VERSION);
    for (size_t i = 0; i < NMODES; i++) {
#ifndef WSM_WITH_WINBUS
        if (!strcmp(kModes[i].name, "winbus")) continue;
#endif
        printf("%s%s", i ? "," : "", kModes[i].name);
    }
    printf("\nscreen=%s accessibility=%s postevent=%s\n", yes(sr), yes(ax), yes(pe));
    printf("(Full Disk Access is checked by `wsm-agent notify check`)\n");
    return (sr && ax && pe) ? 0 : 1;
}

int main(int argc, const char *argv[]) {
    // Mode: first argument, or (symlink/hardlink callers) the name this executable was started under.
    char self[1024];
    snprintf(self, sizeof self, "%s", argc > 0 ? argv[0] : "wsm-agent");
    const Mode *m = NULL;
    int shift = 0;
    if (argc >= 2 && (m = find_mode(argv[1]))) shift = 1;
    else if ((m = find_mode(basename(self)))) shift = 0;
    if (!m) {
        if (argc >= 2) {
            if (!strcmp(argv[1], "modes")) { for (size_t i = 0; i < NMODES; i++) puts(kModes[i].name); return 0; }
            if (!strcmp(argv[1], "version") || !strcmp(argv[1], "--version")) { puts("wsm-agent " WSM_AGENT_VERSION); return 0; }
            if (!strcmp(argv[1], "self-check")) return self_check(argc > 2 && !strcmp(argv[2], "--request"));
            if (!strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) { usage(stdout); return 0; }
            fprintf(stderr, "wsm-agent: unknown mode '%s'\n", argv[1]);
        }
        usage(stderr);
        return 2;
    }
    // `wsm-agent <mode> --help` is answered here: some modes would otherwise start serving on an unknown argument.
    if (shift && argc >= 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h") || !strcmp(argv[2], "help"))) {
        printf("usage: %s\n", m->usage);
        return 0;
    }
    // The mode sees `argv[0] = <mode>, argv[1] = its own first argument`, as the old programs saw their own name.
    int n = argc - shift;
    const char **a = argv + shift;
    if (!strcmp(m->name, "winshot")) return winshot_main(n, a);
    if (!strcmp(m->name, "apps")) return apps_main(n, a);
    if (!strcmp(m->name, "notify")) return notify_main(n, a);
    if (!strcmp(m->name, "netwatch")) return netwatch_main(n, a);
    if (!strcmp(m->name, "guest")) return guest_main(n, a);
    if (!strcmp(m->name, "sim")) return sim_main(n, a);
    if (!strcmp(m->name, "watchdog")) return watchdog_main(n, (char **)a);
    if (!strcmp(m->name, "winbus")) {
#ifdef WSM_WITH_WINBUS
        return winbus_main(n, (char **)a);
#else
        fprintf(stderr, "wsm-agent: winbus was not built into this wsm-agent (no WSM bus headers at build time)\n");
        return 127;
#endif
    }
    return 2;
}
