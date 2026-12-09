// Line channel between the Windows host and the guest helpers (see docs/guest-host-protocol.md).
//
//   wsm-guest-agent bridge      long-lived: host commands on stdin, guest events on stdout. The host
//                               runs it over its ssh connection, exactly like the window reporter.
//   wsm-guest-agent drain       one-shot: print every pending event line and exit (for hosts that
//                               poll with short ssh commands instead of keeping a channel open).
//   wsm-guest-agent cmd <COMMAND> [ARG]   one-shot: run one host command (e.g. NOTIFY_ACK 42).
//
// Guest -> host lines: "N <base64(json)>" (notification), "U <base64(url)>" (open on Windows).
// Host -> guest lines: "NOTIFY_ACK <id>", "OPENURL <base64(url)>", "PING" (answered "PONG").
// Unknown commands are ignored (logged to stderr), so either side can be upgraded first.
#ifndef WSM_BRIDGE_H
#define WSM_BRIDGE_H
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Handles one host command line (without the newline). Replies, if any, go to `reply`.
// Returns 0 when handled, 1 when ignored (unknown/invalid), -1 on an internal error.
int wsm_bridge_command(const char *support, const char *line, FILE *reply);
// Entry point for the subcommands above. argv[1] is the subcommand. Returns the exit code.
int wsm_bridge_main(int argc, const char **argv);
// Hook for OPENURL, provided by the link router module (wsm_link_open.c). NULL = not built in.
extern int (*wsm_bridge_openurl_hook)(const char *support, const char *url);

#ifdef __cplusplus
}
#endif
#endif
