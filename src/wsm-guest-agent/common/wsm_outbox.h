// Guest -> host event spool ("outbox").
//
// Producers (the notification tap, the link router app, `wsm-guest-agent emit-url`) cannot write
// to the host directly: they run at different times and in different processes than the channel.
// They drop one protocol line per file into
//     <support>/outbox/<ms since epoch, 13 digits>-<pid>-<seq>-<kind>[-<id>].line
// (written to a temp file and renamed, so a reader never sees half a line). The channel process
// (`wsm-guest-agent bridge` / `drain`) claims each file by renaming it into inflight/ (atomic: when
// two bridges race, exactly one wins), writes the line to the host, and then
//   kind N (notification, has an id): moves it to sent/<id>.line until the host sends NOTIFY_ACK
//                                      <id>; unacknowledged lines are re-sent by the next bridge,
//   kind U (URL) and every other kind (A, M, L, B, D, P, G): deletes it.
// Lines older than their time to live are dropped instead of sent (a URL clicked ten minutes ago
// must not suddenly open on Windows). <support> is ~/Library/Application Support/WSM unless the
// environment variable WSM_SUPPORT_DIR names another directory (tests).
#ifndef WSM_OUTBOX_H
#define WSM_OUTBOX_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_OUTBOX_MAX_LINE   (4u * 1024u * 1024u)   // bytes, without the newline
#define WSM_OUTBOX_MAX_FILES  500                    // oldest pending lines are dropped beyond this
#define WSM_TTL_NOTIFY_MS     (10LL * 60 * 1000)     // N lines: 10 minutes
#define WSM_TTL_URL_MS        (2LL * 60 * 1000)      // U and L lines: 2 minutes
#define WSM_TTL_APPS_MS       (10LL * 60 * 1000)     // A lines (running apps snapshot): 10 minutes
#define WSM_TTL_MENU_MS       (60LL * 1000)          // M lines (menu bar snapshot): 1 minute
#define WSM_TTL_CLIP_MS       (30LL * 1000)          // B and D lines (clipboard / drag offer): 30 s, an old one must not land later
#define WSM_TTL_PROGRESS_MS   (10LL * 1000)          // P lines (download progress): 10 s, the next one is due by then
#define WSM_TTL_WATCHDOG_MS   (30LL * 60 * 1000)     // G lines (the watchdog's state): 30 minutes, a newer one replaces it
#define WSM_RESEND_MS         (30LL * 1000)          // unacknowledged N lines: sent again after 30 s

// Fills out with the support directory (no trailing slash). Returns 0, or -1 if HOME is unset and
// no override exists or the path does not fit.
int wsm_support_dir(char *out, size_t outlen);
// Creates <support>/outbox and its sent/ and inflight/ subdirectories (mode 0700).
int wsm_outbox_prepare(const char *support);
// True for an id usable in NOTIFY_ACK and as a file name: 1..64 of [A-Za-z0-9._-], not "." or "..".
int wsm_id_valid(const char *id);
// Kinds the spool carries: N (notification), U (URL for Windows), A (running Mac apps), M (menu bar
// of the frontmost app), L (launch something on Windows, from WSM Companion), B (clipboard image or
// rich text offer), D (files dragged on the Mac), P (download progress), G (the watchdog's state). See
// docs/guest-host-protocol.md, docs/mac-apps-mirroring.md, docs/companion.md, docs/clipboard.md,
// docs/drag-out.md, docs/taskbar-progress.md and docs/guest-watchdog.md.
int wsm_outbox_kind_valid(char kind);
// True for a complete protocol line this spool accepts: "<kind> <base64>". An A line's payload is
// at least 4 characters ("A 0"/"A 1" belong to the host's window reporter).
int wsm_line_valid(const char *line, size_t len);
// Queues one line. id is required for 'N' (see wsm_id_valid), ignored otherwise. Queuing an A or M
// line drops the older A/M lines that are still waiting (B and D likewise) (snapshots: only the newest counts).
// now_ms is the current time (ms since the epoch), passed in for testability.
int wsm_outbox_put(const char *support, char kind, const char *id, const char *line, int64_t now_ms);
// Recovery: inflight files whose owner process is gone go back to the queue; sent/ lines younger
// than their TTL and last sent at least WSM_RESEND_MS ago are queued again (the host never
// acknowledged them); older ones are deleted.
void wsm_outbox_recover(const char *support, int64_t now_ms);
// Writes every pending, unexpired line to out ("<line>\n", flushed per line). Returns the number of
// lines written, or -1 if writing to out failed (the line being written is put back in the queue).
int wsm_outbox_drain(const char *support, FILE *out, int64_t now_ms);
// NOTIFY_ACK: forget the notification <id> (in sent/, or queued again by recover). Returns 0 if it
// existed, 1 if not, -1 for an invalid id.
int wsm_outbox_ack(const char *support, const char *id);
// Host presence marker (<support>/host-seen): the bridge touches it every few seconds while it runs,
// `drain` and `cmd` on every call. The link router uses its age to decide whether a URL sent to
// Windows would actually be picked up. Age is -1 when the marker does not exist.
#define WSM_HOST_SEEN_FRESH_MS (30LL * 1000)
int wsm_host_seen_touch(const char *support);
int64_t wsm_host_seen_age_ms(const char *support, int64_t now_ms);
// Milliseconds since the epoch (wall clock).
int64_t wsm_now_ms(void);

#ifdef __cplusplus
}
#endif
#endif
