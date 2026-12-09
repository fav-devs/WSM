// Running-apps mirroring and WSM Companion, guest side, the pure part (no AppKit, unit-tested on Linux).
// Contract: docs/mac-apps-mirroring.md (A/M lines, ACTIVATE/QUIT/HIDE/APPS_SYNC) and docs/companion.md
// (W and L lines).
//
//   guest -> host  "A <base64(json)>"  running Mac apps, sent when the list changes (+ every 5 min)
//                  "M <base64(json)>"  menu bar of the frontmost app, sent when it changes
//                  "L <base64(json)>"  launch/open something on Windows (WSM Companion, open-on-windows)
//   host -> guest  "ACTIVATE <bundle>", "QUIT <bundle>", "HIDE <bundle>", "APPS_SYNC"   (host-commands)
//                  "W <base64(json)>"  the host's Windows apps/windows/folders, for WSM Companion
//
// `pump` runs over ssh, outside the user's GUI session, where NSRunningApplication's activate/hide/
// terminate are not dependable. So pump only queues ACTIVATE/QUIT/HIDE/APPS_SYNC in a spool
// (<support>/apps-cmd/) that `wsm_apps watch` (a LaunchAgent in the Aqua session) runs. W is stored as
// <support>/host-windows.json for WSM Companion to read.
#ifndef WSM_APPS_H
#define WSM_APPS_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_APPS_MAX            512                  // apps per snapshot
#define WSM_APPS_REFRESH_MS     (5LL * 60 * 1000)    // unchanged A snapshot re-sent this often
#define WSM_APPCMD_TTL_MS       (30LL * 1000)        // a queued command older than this is dropped
#define WSM_APPCMD_MAX_FILES    64
#define WSM_HOSTWIN_MAX         (60u * 1024u)        // bytes of W JSON accepted
#define WSM_MENU_MAX_NODES      400
#define WSM_MENU_MAX_DEPTH      3

enum { WSM_POLICY_REGULAR = 0, WSM_POLICY_ACCESSORY = 1, WSM_POLICY_PROHIBITED = 2 };

typedef struct {
    const char *bundle;   // may be NULL/"" (processes without a bundle id are left out)
    const char *name;
    const char *icon;     // path of a cached PNG in the guest, or NULL
    const char *path;     // the .app bundle path, or NULL
    const char *badge;    // Dock badge text, or NULL
    long pid;
    int policy;           // WSM_POLICY_*
    int hidden, active;
    int windows;          // on-screen normal windows, -1 = unknown
} wsm_app_info;

// True for a bundle id this protocol carries: 1..255 of [A-Za-z0-9._-], not starting with '.' or '-'.
int wsm_bundle_valid(const char *b);
// Bundles WSM never quits (the session would break or come back at once): Dock, Finder, loginwindow ...
int wsm_bundle_quit_protected(const char *b);

// The A payload: {"v":1,"apps":[{...}]} in a canonical order (regular, accessory, prohibited; then name,
// case-insensitive; then pid), so equal states give equal text. malloc'ed; NULL on allocation failure.
char *wsm_apps_json(const wsm_app_info *apps, size_t n);

typedef struct wsm_menu_node {
    const char *title;
    const char *key;      // shortcut character ("S"), or NULL
    int mods;             // bit 0 command, 1 shift, 2 option, 3 control
    int enabled;
    int separator;
    const struct wsm_menu_node *kids;
    size_t nkids;
} wsm_menu_node;
// The M payload: {"v":1,"bundle","name","pid","ax":true|false,"items":[{"title","enabled","key"?,
// "mods"?,"separator"?,"items"?}]}. At most max_nodes nodes and WSM_MENU_MAX_DEPTH levels; the
// output says "truncated":true when something was left out. ax=false: no Accessibility grant, items empty.
char *wsm_menubar_json(const char *bundle, const char *name, long pid, int ax_ok,
                       const wsm_menu_node *items, size_t n, size_t max_nodes);

// Change-only emission of snapshots. Holds the last text sent.
typedef struct { char *last; int64_t last_ms; } wsm_emitter;
void wsm_emitter_free(wsm_emitter *e);
// Queues "<kind> <base64(json)>" in the outbox when json differs from the last one sent, when
// force is set, or (refresh_ms > 0) when the last one is older than refresh_ms.
// Returns 1 when queued, 0 when nothing to do, -1 on an error.
int wsm_emit_snapshot(const char *support, wsm_emitter *e, char kind, const char *json,
                      int64_t now_ms, int64_t refresh_ms, int force);

// Dock badge from `lsappinfo info -only StatusLabel <app>` output ("StatusLabel"={ "label"="3" }).
// Returns the length written to out (0 = no badge).
size_t wsm_parse_badge(const char *lsappinfo_out, char *out, size_t outlen);

// ---- command spool (pump -> wsm_apps watch)
// verb: "ACTIVATE", "QUIT", "HIDE" (bundle required) or "SYNC" (bundle NULL). Returns 0, or -1 when
// the verb/bundle is not valid or the spool cannot be written.
int wsm_appcmd_put(const char *support, const char *verb, const char *bundle, int64_t now_ms);
// Runs fn(verb, bundle or "", ctx) for every queued command, oldest first, and deletes it. Commands
// older than WSM_APPCMD_TTL_MS are dropped without running. Returns how many ran.
int wsm_appcmd_take(const char *support, int64_t now_ms,
                    void (*fn)(const char *verb, const char *bundle, void *ctx), void *ctx);
// Liveness of `wsm_apps watch`: it touches <support>/apps-agent.alive every few seconds.
int wsm_apps_agent_touch(const char *support);
int64_t wsm_apps_agent_age_ms(const char *support, int64_t now_ms);   // -1: never ran

// ---- host -> guest W (WSM Companion)
// Validates the decoded W payload (a JSON object with "v":1, at most WSM_HOSTWIN_MAX bytes) and writes
// it atomically to <support>/host-windows.json. Returns 0 or -1.
int wsm_hostwin_store(const char *support, const char *json, size_t len);

// ---- guest -> host L
// kind: "app" / "window" (target = an app / window id the host listed in W), "file", "folder" (target = absolute guest path,
// must be under the shared Windows folders root, see wsm_shared_root), "url" (http, https, mailto, tel).
// Queues "L <base64({"v":1,"kind","target"})>". Returns 0, or -1 (refused; reason in err).
int wsm_launch_put(const char *support, const char *kind, const char *target, int64_t now_ms,
                   char *err, size_t errlen);
// The shared Windows folders in the guest: $WSM_SHARED_ROOT, else $HOME/Windows (no trailing slash).
int wsm_shared_root(char *out, size_t outlen);
// open-on-windows: a path under the shared root is sent as is (file or folder). Any other regular file
// is first copied to the folder the host named in host-windows.json ("folders":{"mac_outbox": <guest
// path>}), under a free name, and that copy is sent. Returns 0, or -1 with a reason in err.
int wsm_open_on_windows(const char *support, const char *path, int64_t now_ms, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
