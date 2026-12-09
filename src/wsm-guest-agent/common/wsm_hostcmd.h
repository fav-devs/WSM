// Host -> guest commands, as the Windows host delivers them (docs/guest-host-protocol.md): the host
// appends one line per command ("OPENURL <b64>", "NOTIFY_ACK <id>") to
//     ~/Library/Caches/WSM/host-commands
// over its ssh shell (WindowStreamer::send_guest_command, `printf '%s\n' ... >> file`).
// The guest tails that file: it remembers the device, inode and offset it has read up to (a small
// state file, locked while in use), starts again at 0 when the file was truncated or replaced, keeps
// an unfinished last line for the next poll, and rotates the file (rename to host-commands.old) once
// everything was read and it grew past rotate_bytes. A line appended to the old file in the instant
// of the rename is still read on the next poll, from the saved offset. Polling never blocks: when
// another process holds the lock the poll is skipped. A line longer than WSM_HOSTCMD_MAX_LINE is
// dropped whole (its tail is never read as a command). On the very first poll (no state yet) a
// file not written for two minutes is skipped to its end: it is from an earlier session.
// Not detected: someone truncating the file in place and refilling it past the saved offset
// between two polls (the host only appends; only the guest rotates, by rename).
#ifndef WSM_HOSTCMD_H
#define WSM_HOSTCMD_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_HOSTCMD_MAX_LINE   65536          // longer lines are skipped
#define WSM_HOSTCMD_ROTATE     (64u * 1024u)  // rotate once this much has been read

// $WSM_HOST_COMMANDS, else $HOME/Library/Caches/WSM/host-commands. Returns 0 or -1.
int wsm_hostcmd_path(char *out, size_t outlen);

// Calls handle(line, ctx) for every new complete line (without "\r\n"; empty lines skipped).
// state_path: where the read position is kept (e.g. <support>/host-commands.state).
// Returns the number of lines handled (0 also when the lock was busy or the file does not exist),
// or -1 on an error with the state file.
int wsm_hostcmd_poll(const char *cmd_path, const char *state_path, size_t rotate_bytes,
                     void (*handle)(const char *line, void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif
#endif
