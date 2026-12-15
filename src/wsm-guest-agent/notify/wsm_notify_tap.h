// The notification tap: polls usernoted's database and queues one `N` line per new notification.
//
// Why this mechanism (macOS 26, see docs/guest-notifications.md for the full comparison):
//   * UNUserNotificationCenter only sees the calling app's own notifications.
//   * `log stream` on usernoted does not log titles/bodies (they are <private>) and needs root/admin.
//   * The Notification Center accessibility tree needs Accessibility and a visible banner; it misses
//     notifications that are not shown as banners (Focus, "None" style) and breaks with UI changes.
//   * usernoted's SQLite database holds every delivered notification with app id, title, subtitle,
//     body and date, readable by the logged-in user's processes that have Full Disk Access (since
//     macOS 15 it lives in the TCC-protected group container group.com.apple.usernoted).
// The database is opened read-only and never written. Its schema is discovered at run time
// (PRAGMA table_info), and the blob is decoded tolerantly (wsm_notify_core.c), so small format
// changes degrade to missing fields instead of crashes.
//
// Pure C + SQLite: the same code runs on Linux in tests against a generated fixture database.
#ifndef WSM_NOTIFY_TAP_H
#define WSM_NOTIFY_TAP_H
#include "wsm_notify_core.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Optional platform hooks (macOS: NSWorkspace). Return malloc'ed strings or NULL.
    char *(*app_name)(void *ctx, const char *bundle);
    char *(*icon_png_b64)(void *ctx, const char *bundle);
    void *ctx;
    // Where lines go: the outbox (default) or, when `print` is set, this callback (dry run / tests).
    void (*print)(void *ctx, const char *line);
} wn_hooks;

typedef struct wn_tap wn_tap;

// db_path NULL = wn_default_db_path(). support = WSM support dir (config, state, outbox).
wn_tap *wn_tap_new(const char *db_path, const char *support, const wn_hooks *hooks);
void wn_tap_free(wn_tap *t);
// One polling step: reloads the config when its file changed, (re)opens the database when
// needed, and forwards new records. Returns the number of lines queued, 0 when there was nothing
// new or the switch is off, -1 when the database cannot be read (see wn_tap_error).
int wn_tap_poll(wn_tap *t, int64_t now_ms);
const char *wn_tap_error(const wn_tap *t);
// Starts from the newest record instead of the saved state (first run, or --from-now).
void wn_tap_skip_history(wn_tap *t);
// Writes the plist dump of record rec_id (or the newest when rec_id < 0) to buf. 0 on success.
int wn_tap_dump(wn_tap *t, int64_t rec_id, char **out);
// $HOME/Library/Group Containers/group.com.apple.usernoted/db2/db (macOS 15+), or NULL.
const char *wn_default_db_path(char *out, size_t n);

#ifdef __cplusplus
}
#endif
#endif
