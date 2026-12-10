/*
 * macfsd_main.c - wsm-macfsd: serves the Mac's files to Windows over the reverse channel of the wsm-fs-pci device
 * (docs/mac-in-windows.md, stage 3b). Runs as root under launchd (LaunchDaemon com.wsm.macfsd) from
 * /Library/Application Support/WSM/WsmMacFS.app so that it can hold Full Disk Access.
 *
 * Threads:
 *   main        attach/retry, config (every 500 ms), console user (every 1 s), Full Disk Access probe (every 60 s),
 *               status, signals (kqueue EVFILT_SIGNAL: no signal handler ever interrupts a worker's system call).
 *   dispatcher  macfs_guest: session, heartbeat, ring intake; blocks in the user client's WAIT. The only waiter.
 *   workers     macfs_guest: run requests through macfs_server with the target user's uid/gid (pthread_setugid_np),
 *               never as root. A thread keeps the identity it took, so a change of user restarts the guest (new
 *               workers); a change of exports only swaps the server (macfs_guest_replace_server).
 *   fsevents    a serial dispatch queue: FSEvents -> change events (macfsd_translate_events).
 *
 * Shutdown (SIGTERM/SIGINT, or the device went away): stop FSEvents, macfs_guest_stop (quiesces and joins every
 * thread, guest_status = 0), ENABLE(0), destroy the server, unmap and close the user client.
 */
#include "macfsd.h"
#include "macfs_guest.h"
#include "macfs_server.h"
#include "wsm_rev_ring.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TICK_MS          500
#define RETRY_MS         10000
#define CONSOLE_TICKS    2          /* 1 s */
#define FDA_TICKS        120        /* 60 s */
#define STATUS_REFRESH_MS 10000
#define WORKERS          8

struct daemon {
    struct macfsd_io io;
    int kq;
    int stop;

    pthread_rwlock_t lock;          /* g, srv, ws: the FSEvents callback reads them under the read lock */
    struct macfs_guest *g;
    struct macfs_server *srv;
    struct macfsd_watchset ws;
    struct macfsd_fsev *fsev;

    struct macfsd_plan cur;         /* what is served now */
    uint32_t wuid, wgid;            /* identity of the running guest's workers (read by worker_init) */

    char cfg[WSMFS_REV_CONFIG_MAX + 1];       /* scratch for the host's config text */
    char good_cfg[WSMFS_REV_CONFIG_MAX + 1];  /* the last accepted config ("" = defaults) */
    uint32_t cfg_gen;
    char cfg_err[256];              /* "" = config fine */

    int console_known;
    uint32_t console_uid;
    int need_fda;                   /* 1 = Full Disk Access is missing */

    uint32_t last_status;
    char last_msg[512], last_info[256];
    uint64_t last_status_ms;
};

static struct daemon D;
static struct macfsd_plan plan_tmp;   /* main thread only; too big for comfort on the stack next to the rest */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Sleeps up to ms; returns early (with d->stop set) on SIGTERM/SIGINT. */
static void nap(struct daemon *d, uint32_t ms)
{
    struct kevent ev;
    struct timespec ts;
    int n;
    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    n = kevent(d->kq, NULL, 0, &ev, 1, &ts);
    if (n > 0 && ev.filter == EVFILT_SIGNAL) {
        macfsd_log("signal %d: stopping", (int)ev.ident);
        d->stop = 1;
    }
}

/* ---- macfs_guest_ops ----------------------------------------------------------------------------------------------- */
static void op_wait(void *ctx, uint32_t timeout_ms) { macfsd_io_wait(&((struct daemon *)ctx)->io, timeout_ms); }
static void op_kick(void *ctx) { macfsd_io_kick(&((struct daemon *)ctx)->io); }
static int op_worker_init(void *ctx)
{
    struct daemon *d = ctx;
    int e = macfsd_set_thread_user(d->wuid, d->wgid);
    if (e) macfsd_log("worker cannot take uid %u gid %u: %s", d->wuid, d->wgid, strerror(e));
    return e;
}

/* ---- change feed --------------------------------------------------------------------------------------------------- */
static int post_ev(void *ctx, uint32_t kind, const char *path, size_t len, uint32_t fse_flags)
{
    return macfs_guest_post_event((struct macfs_guest *)ctx, kind, path, len, fse_flags);
}

static void on_fsevents(void *ctx, size_t n, const char *const *paths, const uint32_t *evf, const uint32_t *raw)
{
    struct daemon *d = ctx;
    pthread_rwlock_rdlock(&d->lock);
    if (d->g && d->srv) macfsd_translate_events(d->srv, &d->ws, n, paths, evf, raw, post_ev, d->g);
    pthread_rwlock_unlock(&d->lock);
}

static void fsevents_stop(struct daemon *d)
{
    if (!d->fsev) return;
    macfsd_fsev_stop(d->fsev);
    d->fsev = NULL;
}

static void fsevents_start(struct daemon *d)
{
    const char *roots[MACFS_MAX_EXPORTS];
    int n = macfsd_watch_roots(&d->ws, roots, MACFS_MAX_EXPORTS);
    if (n == 0) return;
    d->fsev = macfsd_fsev_start(roots, n, on_fsevents, d);
    if (!d->fsev) macfsd_log("FSEvents stream failed to start: Windows sees Mac-side changes only after its cache times out");
}

/* ---- serving -------------------------------------------------------------------------------------------------------- */
static struct macfs_server *make_server(const struct macfsd_plan *p)
{
    struct macfs_server_opts o;
    struct macfs_server *s = NULL;
    int rc;
    memset(&o, 0, sizeof(o));
    o.attr_timeout_s = 1.0;
    o.allow_xattr = 0;              /* xattrs are off */
    o.cross_mounts = 0;             /* never into wsmfs / network / devfs mounts (no Windows -> Mac -> Windows loop) */
    o.uid = p->user.uid;
    o.gid = p->user.gid;
    rc = macfs_server_create(p->ex, p->nex, &o, &s);
    if (rc != 0) {
        macfsd_log("cannot create the file server: %s", strerror(rc));
        return NULL;
    }
    if (macfs_server_export_count(s) != p->nex)
        macfsd_log("warning: the server accepted %d of %d exports", macfs_server_export_count(s), p->nex);
    return s;
}

static int guest_start(struct daemon *d, struct macfs_server *srv, const struct macfsd_plan *p)
{
    struct macfs_guest_ops ops;
    struct macfs_guest_opts go;
    int rc;
    memset(&ops, 0, sizeof(ops));
    memset(&go, 0, sizeof(go));
    ops.ctx = d;
    ops.wait = op_wait;
    ops.kick = op_kick;
    ops.worker_init = op_worker_init;
    go.workers = WORKERS;
    d->wuid = p->user.uid;          /* read by the new workers in op_worker_init */
    d->wgid = p->user.gid;
    rc = macfs_guest_start((void *)(uintptr_t)d->io.addr, (size_t)d->io.size, srv, &ops, &go, &d->g);
    if (rc != 0) {
        macfsd_log("cannot start serving: %s", strerror(rc));
        d->g = NULL;
        return -1;
    }
    return 0;
}

static void log_plan(const struct macfsd_plan *p)
{
    char names[256];
    int i;
    names[0] = 0;
    for (i = 0; i < p->nex; i++) {
        size_t l = strlen(names);
        snprintf(names + l, sizeof(names) - l, "%s%s%s", i ? ", " : "", p->ex[i].name, p->ex[i].read_only ? " (ro)" : "");
    }
    if (p->user.known) macfsd_log("serving %d export(s) [%s] as uid %u", p->nex, names, p->user.uid);
    else macfsd_log("nobody is logged in and no user is configured: serving [%s] read-only as nobody", names);
}

/* Makes plan p the served state: starts the guest if there is none, restarts it for a new user, swaps the server for new
 * exports, does nothing if nothing changed. Returns 0, or -1 (the old state is kept, except when a (re)started guest
 * failed to start: then d->g is NULL and the caller ends the session). */
static int apply_plan(struct daemon *d, const struct macfsd_plan *p)
{
    struct macfs_server *ns, *old = NULL;
    int same_user = macfsd_plan_same_user(&d->cur, p), rc = 0;
    if (d->g && same_user && macfsd_plan_same_exports(&d->cur, p)) return 0;
    ns = make_server(p);
    if (!ns) return -1;

    fsevents_stop(d);
    pthread_rwlock_wrlock(&d->lock);
    if (!d->g) {
        if (guest_start(d, ns, p) != 0) rc = -1;
    } else if (!same_user) {
        /* workers keep the identity they took: new workers for a new user */
        macfs_guest_stop(d->g);
        d->g = NULL;
        old = d->srv;
        d->srv = NULL;
        if (guest_start(d, ns, p) != 0) rc = -1;
    } else {
        old = macfs_guest_replace_server(d->g, ns);
    }
    if (rc == 0) {
        d->srv = ns;
        d->cur = *p;
        macfsd_watchset_build(&d->ws, p->ex, p->nex);
    }
    pthread_rwlock_unlock(&d->lock);
    if (rc != 0) macfs_server_destroy(ns);
    macfs_server_destroy(old);      /* NULL-safe; no worker uses it any more (quiesced or joined) */
    if (rc == 0) {
        log_plan(p);
        fsevents_start(d);
    }
    return rc;
}

static void update_status(struct daemon *d, int force)
{
    char msg[512], info[256];
    uint64_t now = mono_ms();
    uint32_t st;
    if (!d->g) return;
    st = macfsd_compose_status(1, d->need_fda == 1, !d->cur.user.known, d->cfg_err, msg, sizeof(msg));
    macfsd_format_info(info, sizeof(info), &d->cur, d->io.cache_mode);
    if (!force && st == d->last_status && strcmp(msg, d->last_msg) == 0 && strcmp(info, d->last_info) == 0 &&
        now - d->last_status_ms < STATUS_REFRESH_MS)
        return;
    macfs_guest_set_status(d->g, st, msg, info);
    d->last_status = st;
    snprintf(d->last_msg, sizeof(d->last_msg), "%s", msg);
    snprintf(d->last_info, sizeof(d->last_info), "%s", info);
    d->last_status_ms = now;
}

static void probe_fda(struct daemon *d)
{
    int r = macfsd_fda_probe();
    if (r < 0) {
        if (d->need_fda < 0) { macfsd_log("cannot tell whether Full Disk Access is on (%s)", MACFSD_TCC_DB); d->need_fda = 0; }
        return;
    }
    if (r == 0 && d->need_fda != 1) macfsd_log("Full Disk Access is OFF: protected folders (Desktop, Documents, Mail, ...) will fail");
    if (r == 1 && d->need_fda != 0) macfsd_log("Full Disk Access is on");
    d->need_fda = r == 0;
}

static void check_console(struct daemon *d)
{
    uint32_t uid = 0;
    int known = macfsd_console_user(&uid);
    char err[256];
    if (known == d->console_known && (!known || uid == d->console_uid)) return;
    d->console_known = known;
    d->console_uid = known ? uid : 0;
    if (known) macfsd_log("console user is now uid %u", uid);
    else macfsd_log("nobody is logged in at the console");
    if (macfsd_make_plan(d->good_cfg, d->console_known, d->console_uid, &plan_tmp, err, sizeof(err)) != 0) {
        macfsd_log("cannot plan for the new console user: %s", err);   /* e.g. user= vanished: keep serving */
        return;
    }
    if (apply_plan(d, &plan_tmp) != 0 && !d->g) return;
    update_status(d, 1);
}

static void check_config(struct daemon *d)
{
    char err[256];
    if (!macfs_guest_take_config(d->g, &d->cfg_gen, d->cfg, sizeof(d->cfg))) return;
    if (macfsd_make_plan(d->cfg, d->console_known, d->console_uid, &plan_tmp, err, sizeof(err)) != 0) {
        macfsd_log("settings rejected (generation %u): %s", d->cfg_gen, err);
        snprintf(d->cfg_err, sizeof(d->cfg_err), "%s", err);
        update_status(d, 1);
        return;
    }
    if (apply_plan(d, &plan_tmp) != 0) {
        if (!d->g) return;
        macfsd_log("settings generation %u could not be applied; keeping the previous exports", d->cfg_gen);
        update_status(d, 1);
        return;
    }
    snprintf(d->good_cfg, sizeof(d->good_cfg), "%s", d->cfg);
    d->cfg_err[0] = 0;
    macfs_guest_ack_config(d->g, d->cfg_gen);
    macfsd_log("settings generation %u applied", d->cfg_gen);
    update_status(d, 1);
}

/* One attachment of the user client: serve until a signal or until the device goes away. -1: could not start. */
static int run_session(struct daemon *d)
{
    char err[256];
    uint64_t tick = 0;
    int ok;

    d->cfg_gen = 0;
    d->cfg[0] = 0;
    macfsd_peek_config((void *)(uintptr_t)d->io.addr, &d->cfg_gen, d->cfg, sizeof(d->cfg));
    d->console_known = macfsd_console_user(&d->console_uid);
    if (!d->console_known) d->console_uid = 0;
    probe_fda(d);
    memset(&d->cur, 0, sizeof(d->cur));
    d->last_status_ms = 0;

    ok = macfsd_make_plan(d->cfg, d->console_known, d->console_uid, &plan_tmp, err, sizeof(err)) == 0;
    if (ok) {
        snprintf(d->good_cfg, sizeof(d->good_cfg), "%s", d->cfg);
        d->cfg_err[0] = 0;
    } else {
        macfsd_log("settings rejected (generation %u): %s; serving the defaults", d->cfg_gen, err);
        snprintf(d->cfg_err, sizeof(d->cfg_err), "%s", err);
        d->good_cfg[0] = 0;
        if (macfsd_make_plan("", d->console_known, d->console_uid, &plan_tmp, err, sizeof(err)) != 0) {
            macfsd_log("cannot plan the defaults: %s", err);
            return -1;
        }
    }
    if (apply_plan(d, &plan_tmp) != 0) return -1;
    if (ok) macfs_guest_ack_config(d->g, d->cfg_gen);
    if (macfsd_io_enable(&d->io, 1) != 0) macfsd_log("interrupts could not be enabled: polling with 100 ms latency");
    update_status(d, 1);

    while (!d->stop && d->g && !__atomic_load_n(&d->io.dead, __ATOMIC_ACQUIRE)) {
        nap(d, TICK_MS);
        if (d->stop) break;
        tick++;
        check_config(d);
        if (!d->g) break;
        if (tick % CONSOLE_TICKS == 0) check_console(d);
        if (!d->g) break;
        if (tick % FDA_TICKS == 0) probe_fda(d);
        update_status(d, 0);
    }
    return 0;
}

static void end_session(struct daemon *d)
{
    struct macfs_guest *g;
    struct macfs_server *s;
    fsevents_stop(d);
    pthread_rwlock_wrlock(&d->lock);
    g = d->g;
    s = d->srv;
    d->g = NULL;
    d->srv = NULL;
    pthread_rwlock_unlock(&d->lock);
    if (g) macfs_guest_stop(g);     /* quiesce + join; guest_status = 0 */
    if (d->io.conn && !__atomic_load_n(&d->io.dead, __ATOMIC_ACQUIRE)) macfsd_io_enable(&d->io, 0);
    macfs_server_destroy(s);
    macfsd_io_close(&d->io);
    memset(&d->cur, 0, sizeof(d->cur));
}

int main(int argc, char **argv)
{
    struct daemon *d = &D;
    struct kevent kev[2];
    char err[256], last_err[256];

    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        printf("wsm-macfsd %s\n", MACFSD_VERSION);
        return 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (geteuid() != 0) {
        fprintf(stderr, "wsm-macfsd must run as root (it is started by launchd: com.wsm.macfsd)\n");
        return 1;
    }
    umask(022);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTERM, SIG_IGN);       /* delivered through kqueue instead */
    signal(SIGINT, SIG_IGN);
    d->kq = kqueue();
    if (d->kq < 0) {
        macfsd_log("kqueue: %s", strerror(errno));
        return 1;
    }
    EV_SET(&kev[0], SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&kev[1], SIGINT, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    if (kevent(d->kq, kev, 2, NULL, 0, NULL) < 0) {
        macfsd_log("kevent: %s", strerror(errno));
        return 1;
    }
    pthread_rwlock_init(&d->lock, NULL);
    d->need_fda = -1;
    macfsd_log("starting, version %s, pid %d", MACFSD_VERSION, (int)getpid());

    last_err[0] = 0;
    while (!d->stop) {
        if (macfsd_io_open(&d->io, err, sizeof(err)) != 0) {
            if (strcmp(err, last_err) != 0) {
                macfsd_log("%s; retrying every %d s", err, RETRY_MS / 1000);
                snprintf(last_err, sizeof(last_err), "%s", err);
            }
            nap(d, RETRY_MS);
            continue;
        }
        last_err[0] = 0;
        if (run_session(d) != 0) {
            end_session(d);
            if (!d->stop) nap(d, RETRY_MS);
            continue;
        }
        end_session(d);
        if (!d->stop) {
            macfsd_log("reverse channel lost; re-attaching");
            nap(d, 1000);
        }
    }
    macfsd_log("stopped");
    return 0;
}
