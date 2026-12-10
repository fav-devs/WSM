/*
 * macfsd.h - wsm-macfsd, the Mac daemon of "Mac files in Explorer" (docs/mac-in-windows.md, stage 3b).
 *
 * It answers the Windows client over the reverse channel of the wsm-fs-pci device: macfs_guest (ring, sessions, workers)
 * + macfs_server (FUSE over POSIX), plugged into the kext's user client (wsm_fs_uc.h), FSEvents (change feed), the
 * console user (whose uid/gid the workers take) and a Full Disk Access probe.
 *
 * Files:
 *   macfsd_core.c      portable logic: plan (user + exports) from the config, status/info text, FSEvents path translation
 *                      and coalescing, config peek. Built and tested on Linux too (src/wsm-macfs/tests/test_macfsd_core).
 *   macfsd_iokit.c     macOS: user client (open, INFO, map, WAIT, KICK, ENABLE).
 *   macfsd_fsevents.c  macOS: one FSEventStream over the export roots, on a dispatch queue.
 *   macfsd_user.c      macOS: console user, per-thread credentials, TCC (Full Disk Access) probe.
 *   macfsd_main.c      macOS: the daemon (launchd LaunchDaemon com.wsm.macfsd).
 */
#ifndef MACFSD_H
#define MACFSD_H
#include <stddef.h>
#include <stdint.h>
#include "macfs_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MACFSD_VERSION "1.0.0"
#define MACFSD_APP_PATH "/Library/Application Support/WSM/WsmMacFS.app"
#define MACFSD_TCC_DB   "/Library/Application Support/com.apple.TCC/TCC.db"
#define MACFSD_FDA_MSG  "Full Disk Access is off for WsmMacFS: on the Mac open System Settings > Privacy & Security > " \
                        "Full Disk Access, click +, choose " MACFSD_APP_PATH ", turn it on."
#define MACFSD_NOBODY   ((uint32_t)-2)          /* uid and gid of "nobody" on macOS */
#define MACFSD_COALESCE_MAX 2000                /* more events than this in one FSEvents callback: one EV_ALL instead */

/* ---- logging (macfsd_core.c): one line to stderr with a timestamp (launchd sends it to /var/log/wsm-macfsd.log) ---- */
void macfsd_log(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* ---- plan: who the workers act as and what is exported (macfsd_core.c, portable) ---------------------------------- */
struct macfsd_user {
    int      known;                 /* 0: nobody (no console user, no user= in the config) */
    uint32_t uid, gid;
    char     home[1024];
};

struct macfsd_plan {
    struct macfsd_user user;        /* when !user.known: uid = gid = MACFSD_NOBODY */
    struct macfs_export ex[MACFS_MAX_EXPORTS];
    int nex;
};

/* Looks up a user by short name or decimal uid (getpwnam / getpwuid). 0 or -1 (unknown, or no absolute home). */
int  macfsd_user_lookup(const char *spec, struct macfsd_user *out);

/* Builds the plan from the config text (macfs_parse_config syntax; NULL or "" = defaults, i.e. "home=1") and the console
 * user (console_known = 0: nobody is logged in, or only the login window / root). Target user: user= of the config if
 * set, else the console user. Never root: user= naming uid 0 is an error, a root console counts as nobody. With no user
 * the plan is "/" as "Macintosh HD", read-only, acting as nobody (the caller sets WSMFS_REV_GS_NO_USER).
 * Returns 0, or -1 with a message for the owner in err (the config is bad: the caller keeps what it serves). */
int  macfsd_make_plan(const char *cfg, int console_known, uint32_t console_uid, struct macfsd_plan *out,
                      char *err, size_t ecap);
int  macfsd_plan_same_user(const struct macfsd_plan *a, const struct macfsd_plan *b);
int  macfsd_plan_same_exports(const struct macfsd_plan *a, const struct macfsd_plan *b);

/* guest_info: "wsm-macfsd <version>; exports <names>; cache <mode>" (never the user name). */
void macfsd_format_info(char *buf, size_t cap, const struct macfsd_plan *p, const char *cache_mode);
/* guest_status bits and guest_msg ("" when there is nothing to act on). cfg_err may be NULL or "". */
uint32_t macfsd_compose_status(int serving, int need_fda, int no_user, const char *cfg_err, char *msg, size_t cap);

/* Reads the host's config text straight from the mapped region (before a macfs_guest exists). Same contract as
 * macfs_guest_take_config: 1 if config_gen differs from *gen (text copied, *gen updated), else 0. */
int  macfsd_peek_config(void *base, uint32_t *gen, char *buf, size_t cap);

/* ---- change feed translation (macfsd_core.c, portable) ------------------------------------------------------------- */
/* Per export: the path the server knows and its resolved form (FSEvents reports resolved paths: /private/tmp, not /tmp). */
struct macfsd_watchset {
    int  n;
    char path[MACFS_MAX_EXPORTS][1024];
    char real[MACFS_MAX_EXPORTS][1024];
};
void macfsd_watchset_build(struct macfsd_watchset *ws, const struct macfs_export *ex, int n);
/* The stream roots: the resolved export paths without duplicates and without paths below another root. Returns the
 * count; roots[] point into ws. */
int  macfsd_watch_roots(const struct macfsd_watchset *ws, const char **roots, int max);

/* Event flags after mapping from FSEventStreamEventFlags (macfsd_fsevents.c), so the logic stays portable. */
#define MACFSD_EVF_SUBTREE  (1u << 0)   /* MustScanSubDirs: everything below the path */
#define MACFSD_EVF_DROPPED  (1u << 1)   /* UserDropped / KernelDropped: events were lost */
#define MACFSD_EVF_ROOT     (1u << 2)   /* RootChanged: a watched root moved or vanished */
#define MACFSD_EVF_MOUNT    (1u << 3)   /* Mount / Unmount at the path */
#define MACFSD_EVF_IGNORE   (1u << 4)   /* HistoryDone, EventIdsWrapped: no file-system change */

typedef int (*macfsd_post_fn)(void *ctx, uint32_t kind, const char *path, size_t len, uint32_t fse_flags);
/* Translates one FSEvents callback into change events: for each path and each export that contains it, CHANGED (or
 * SUBTREE); lost events, a moved root, or more than MACFSD_COALESCE_MAX events give a single EV_ALL. evf may be NULL
 * (treated as "events lost"). raw = the original FSEvents flags (diagnostics, may be NULL). Returns the number posted. */
size_t macfsd_translate_events(struct macfs_server *srv, const struct macfsd_watchset *ws, size_t n,
                               const char *const *paths, const uint32_t *evf, const uint32_t *raw,
                               macfsd_post_fn post, void *ctx);

/* ---- macOS only ---------------------------------------------------------------------------------------------------- */
#if defined(__APPLE__)
/* macfsd_iokit.c: the kext's user client (wsm_fs_uc.h). */
struct macfsd_io {
    uint32_t conn;                  /* io_connect_t */
    uint64_t addr, size;            /* the mapped reverse region */
    const char *cache_mode;         /* "copyback", "writecombine" or "default" */
    uint64_t features, irq_kind;
    uint64_t last_gen;              /* WAIT: the generation last seen (only the dispatcher waits) */
    int      errors;                /* consecutive failed calls */
    volatile int dead;              /* the device or the connection went away: the daemon must re-attach */
};
/* 0, or -1 with a reason in err (no device, no reverse channel, busy, ...). On success the region is mapped and its
 * geometry checked. */
int  macfsd_io_open(struct macfsd_io *io, char *err, size_t ecap);
void macfsd_io_close(struct macfsd_io *io);
int  macfsd_io_enable(struct macfsd_io *io, int on);
void macfsd_io_wait(struct macfsd_io *io, uint32_t timeout_ms);
void macfsd_io_kick(struct macfsd_io *io);

/* macfsd_user.c */
int  macfsd_console_user(uint32_t *uid);            /* 1: a real user is at the console (uid set), 0: nobody / login window */
int  macfsd_set_thread_user(uint32_t uid, uint32_t gid);   /* this thread acts as uid/gid from now on (0 or errno) */
int  macfsd_fda_probe(void);                        /* 1: Full Disk Access present, 0: missing, -1: cannot tell */

/* macfsd_fsevents.c */
typedef void (*macfsd_fsev_cb)(void *ctx, size_t n, const char *const *paths, const uint32_t *evf, const uint32_t *raw);
struct macfsd_fsev;
struct macfsd_fsev *macfsd_fsev_start(const char *const *roots, int n, macfsd_fsev_cb cb, void *ctx);
/* Stops and releases the stream; when it returns no callback runs and none will. */
void macfsd_fsev_stop(struct macfsd_fsev *f);
#endif

#ifdef __cplusplus
}
#endif
#endif /* MACFSD_H */
