// Line channel between the Windows host and the guest helpers (see docs/guest-host-protocol.md).
//
// The host's transport (feature/notify-links-misc, WindowStreamer):
//   guest -> host  lines on the window reporter's stdout, next to its "C <b64>" clipboard lines;
//                  the reporter runs `wsm-guest-agent pump` and copies its output;
//   host -> guest  lines appended to ~/Library/Caches/WSM/host-commands (send_guest_command),
//                  tailed by `pump` (and by `bridge`), see common/wsm_hostcmd.h.
//
//   wsm-guest-agent pump        one-shot, fast: run new host commands (OPENURL in a detached child),
//                               print every pending event line, exit. What the reporter calls.
//   wsm-guest-agent bridge      long-lived alternative: commands on stdin and from host-commands,
//                               events on stdout (for a host that keeps an ssh channel open).
//   wsm-guest-agent drain       one-shot: print every pending event line and exit.
//   wsm-guest-agent cmd <COMMAND> [ARG]   one-shot: run one host command (e.g. NOTIFY_ACK 42).
//
// Guest -> host lines: "N <base64(json)>" (notification), "U <base64(url)>" (open on Windows).
// Host -> guest lines: "NOTIFY_ACK <id>", "OPENURL <base64(url)>", "PING" (answered "PONG" on stdin
// channels only), "ACTIVATE|QUIT|HIDE <bundle>", "APPS_SYNC" (docs/mac-apps-mirroring.md),
// "W <base64(json)>" (docs/companion.md).
//   wsm-guest-agent open-on-windows <path>            queue an L line (docs/companion.md)
//   wsm-guest-agent launch-on-windows <kind> <target> Unknown commands are ignored (logged to stderr), so either side can be upgraded first.
#ifndef WSM_BRIDGE_H
#define WSM_BRIDGE_H
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Handles one host command line (without the newline). Replies, if any, go to `reply`.
// Returns 0 when handled, 1 when ignored (unknown/invalid), -1 on an internal error.
int wsm_bridge_command(const char *support, const char *line, FILE *reply);
// Runs the commands appended to host-commands since the last poll. Returns how many, or -1.
int wsm_bridge_poll_host_commands(const char *support);
// Entry point for the subcommands above. argv[1] is the subcommand. Returns the exit code.
int wsm_bridge_main(int argc, const char **argv);
// ACTIVATE without a running `wsm_apps watch`: `open -g -b <bundle>`, detached.
void wsm_bridge_activate_fallback(const char *bundle);
// Hook for OPENURL, provided by the link router module (wsm_link_open.c). NULL = not built in.
extern int (*wsm_bridge_openurl_hook)(const char *support, const char *url);

#ifdef __cplusplus
}
#endif
#endif
