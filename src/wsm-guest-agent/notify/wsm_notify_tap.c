#define _POSIX_C_SOURCE 200809L
#include "wsm_notify_tap.h"
#include "../common/wsm_outbox.h"
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct wn_tap {
    char db_path[1024], support[1024], cfg_path[1100], state_path[1100];
    wn_hooks hooks;
    wn_config cfg;
    time_t cfg_mtime; off_t cfg_size; int cfg_loaded;
    sqlite3 *db;
    char query[512];
    int has_app_table;
    int64_t last_data_version;
    int64_t watermark;            // highest rec_id handled; -1 = not yet known
    int skip_history;
    wn_limiter lim; int lim_ready;
    wn_dedup dedup;
    int64_t last_summary_ms;
    char err[1536];
};

const char *wn_default_db_path(char *out, size_t n) {
    const char *h = getenv("HOME");
    if (!h || !*h) return NULL;
    int k = snprintf(out, n, "%s/Library/Group Containers/group.com.apple.usernoted/db2/db", h);
    return (k > 0 && (size_t)k < n) ? out : NULL;
}

wn_tap *wn_tap_new(const char *db_path, const char *support, const wn_hooks *hooks) {
    wn_tap *t = (wn_tap *)calloc(1, sizeof *t);
    if (!t) return NULL;
    if (db_path) snprintf(t->db_path, sizeof t->db_path, "%s", db_path);
    else if (!wn_default_db_path(t->db_path, sizeof t->db_path)) { free(t); return NULL; }
    snprintf(t->support, sizeof t->support, "%s", support);
    snprintf(t->cfg_path, sizeof t->cfg_path, "%s/notifications", support);
    snprintf(t->state_path, sizeof t->state_path, "%s/notify-state", support);
    if (hooks) t->hooks = *hooks;
    wn_config_default(&t->cfg);
    t->watermark = -1;
    t->last_data_version = -1;
    return t;
}

static void close_db(wn_tap *t) {
    if (t->db) sqlite3_close(t->db);
    t->db = NULL;
    t->last_data_version = -1;
}

void wn_tap_free(wn_tap *t) {
    if (!t) return;
    close_db(t);
    free(t);
}

const char *wn_tap_error(const wn_tap *t) { return t->err; }
void wn_tap_skip_history(wn_tap *t) { t->skip_history = 1; t->watermark = -1; }

static void load_config(wn_tap *t) {
    struct stat st;
    if (stat(t->cfg_path, &st) != 0) {             // no switch file: off (the default)
        if (t->cfg_loaded) { wn_config_default(&t->cfg); t->cfg_loaded = 0; }
        return;
    }
    if (t->cfg_loaded && st.st_mtime == t->cfg_mtime && st.st_size == t->cfg_size) return;
    char buf[8192];
    FILE *f = fopen(t->cfg_path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    wn_config_parse(&t->cfg, buf, n);
    t->cfg_mtime = st.st_mtime; t->cfg_size = st.st_size; t->cfg_loaded = 1;
    t->lim_ready = 0;
}

static int column_exists(sqlite3 *db, const char *table, const char *col) {
    char sql[128];
    snprintf(sql, sizeof sql, "PRAGMA table_info(%s)", table);   // table names are constants
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    int found = 0;
    while (!found && sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *name = sqlite3_column_text(st, 1);
        if (name && strcmp((const char *)name, col) == 0) found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

static int open_db(wn_tap *t) {
    if (t->db) return 0;
    // Read-only, no mutex sharing, never create. usernoted keeps the database in WAL mode; a
    // read-only connection sees committed rows. Busy: wait up to 500 ms for usernoted's writes.
    int rc = sqlite3_open_v2(t->db_path, &t->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL);
    if (rc != SQLITE_OK) {
        snprintf(t->err, sizeof t->err, "cannot open %s: %s (Full Disk Access for wsm_notify? see docs/unattended-grants.md)",
                 t->db_path, t->db ? sqlite3_errmsg(t->db) : sqlite3_errstr(rc));
        close_db(t);
        return -1;
    }
    sqlite3_busy_timeout(t->db, 500);
    if (!column_exists(t->db, "record", "rec_id") || !column_exists(t->db, "record", "data")) {
        snprintf(t->err, sizeof t->err, "unexpected schema in %s (no record.rec_id/data, or not readable: %s)",
                 t->db_path, sqlite3_errmsg(t->db));
        close_db(t);
        return -1;
    }
    t->has_app_table = column_exists(t->db, "record", "app_id") && column_exists(t->db, "app", "app_id") &&
                       column_exists(t->db, "app", "identifier");
    if (t->has_app_table)
        snprintf(t->query, sizeof t->query,
                 "SELECT r.rec_id, r.data, a.identifier FROM record r LEFT JOIN app a ON a.app_id = r.app_id "
                 "WHERE r.rec_id > ?1 ORDER BY r.rec_id LIMIT ?2");
    else
        snprintf(t->query, sizeof t->query, "SELECT rec_id, data, NULL FROM record WHERE rec_id > ?1 ORDER BY rec_id LIMIT ?2");
    t->err[0] = 0;
    return 0;
}

static int64_t scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

static void emit(wn_tap *t, const char *id, const char *line) {
    if (t->hooks.print) t->hooks.print(t->hooks.ctx, line);
    else if (wsm_outbox_put(t->support, 'N', id, line, wsm_now_ms()) != 0)
        snprintf(t->err, sizeof t->err, "cannot write the outbox in %s", t->support);
}

static int forward(wn_tap *t, int64_t rec_id, const char *app_id, const void *data, int len, int64_t now_ms) {
    wn_record r;
    if (!data || len <= 0 || wn_record_from_plist((const uint8_t *)data, (size_t)len, &r) != 0) return 0;
    if (app_id && *app_id) { free(r.bundle); r.bundle = strdup(app_id); }   // the app table is authoritative
    int sent = 0;
    if (wn_app_allowed(&t->cfg, r.bundle) && !wn_dedup_seen(&t->dedup, &r, now_ms, 2000) &&
        wn_limiter_take(&t->lim, &t->cfg, r.bundle, now_ms)) {
        char id[32];
        snprintf(id, sizeof id, "%lld", (long long)rec_id);
        char *name = t->hooks.app_name && r.bundle ? t->hooks.app_name(t->hooks.ctx, r.bundle) : NULL;
        char *icon = t->cfg.icons && t->hooks.icon_png_b64 && r.bundle ? t->hooks.icon_png_b64(t->hooks.ctx, r.bundle) : NULL;
        char *json = wn_build_json(&t->cfg, id, &r, name, icon, (double)now_ms / 1000.0 - WN_MAC_EPOCH);
        char *line = json ? wn_build_line(json) : NULL;
        if (line && icon && strlen(line) > WN_MAX_LINE) {   // the host would refuse it: no icon
            free(line); free(json);
            json = wn_build_json(&t->cfg, id, &r, name, NULL, (double)now_ms / 1000.0 - WN_MAC_EPOCH);
            line = json ? wn_build_line(json) : NULL;
        }
        if (line && strlen(line) <= WN_MAX_LINE) { emit(t, id, line); sent = 1; }
        free(line); free(json); free(name); free(icon);
    }
    wn_record_free(&r);
    return sent;
}

// After a burst was cut by the rate limit, one summary (at most once a minute).
static int summarize(wn_tap *t, int64_t now_ms) {
    if (!t->lim.dropped || now_ms - t->last_summary_ms < 60000) return 0;
    char title[96], id[40];
    snprintf(title, sizeof title, "%u more Mac notification%s not shown", t->lim.dropped, t->lim.dropped == 1 ? " was" : "s were");
    snprintf(id, sizeof id, "wsm-drop-%lld", (long long)now_ms);
    wn_record r = { (char *)"com.wsm.notify", title, NULL, (char *)"Open Notification Center in the Mac to see them.", 0, 0 };
    wn_config c = t->cfg;
    if (c.content == WN_CONTENT_NONE) c.content = WN_CONTENT_FULL;   // our own text, not user content
    char *json = wn_build_json(&c, id, &r, "WSM", NULL, (double)now_ms / 1000.0 - WN_MAC_EPOCH);
    char *line = json ? wn_build_line(json) : NULL;
    if (line) emit(t, id, line);
    free(line); free(json);
    t->lim.dropped = 0;
    t->last_summary_ms = now_ms;
    return 1;
}

int wn_tap_poll(wn_tap *t, int64_t now_ms) {
    load_config(t);
    if (!t->cfg.enabled) { close_db(t); return 0; }            // switch off: don't even open the DB
    if (!t->lim_ready) { wn_limiter_init(&t->lim, &t->cfg, now_ms); t->lim_ready = 1; }
    if (open_db(t)) return -1;
    // Cheap change check: data_version moves whenever another connection (usernoted) commits.
    int64_t dv = scalar(t->db, "PRAGMA data_version");
    int64_t maxid = scalar(t->db, "SELECT max(rec_id) FROM record");
    if (maxid < 0) { snprintf(t->err, sizeof t->err, "cannot read record: %s", sqlite3_errmsg(t->db)); close_db(t); return -1; }
    if (t->watermark < 0) {
        int64_t saved = t->skip_history ? -1 : wn_state_read(t->state_path);
        t->watermark = saved >= 0 ? saved : maxid;   // first run: start at "now", never replay history
        t->skip_history = 0;
        if (saved < 0) wn_state_write(t->state_path, t->watermark);
    }
    if (maxid < t->watermark) {                      // database recreated (reset, macOS upgrade)
        t->watermark = maxid;
        wn_state_write(t->state_path, t->watermark);
        return 0;
    }
    int queued = summarize(t, now_ms);
    if (dv == t->last_data_version && maxid == t->watermark) return queued;
    t->last_data_version = dv;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(t->db, t->query, -1, &st, NULL) != SQLITE_OK) {
        snprintf(t->err, sizeof t->err, "query failed: %s", sqlite3_errmsg(t->db));
        close_db(t);
        return -1;
    }
    sqlite3_bind_int64(st, 1, t->watermark);
    sqlite3_bind_int(st, 2, 100);
    int64_t high = t->watermark;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int64_t rec = sqlite3_column_int64(st, 0);
        const void *blob = sqlite3_column_blob(st, 1);
        int len = sqlite3_column_bytes(st, 1);
        const unsigned char *app = sqlite3_column_text(st, 2);
        queued += forward(t, rec, (const char *)app, blob, len, now_ms);
        if (rec > high) high = rec;
    }
    sqlite3_finalize(st);
    if (high != t->watermark) {
        t->watermark = high;
        wn_state_write(t->state_path, high);
        if (high < maxid) t->last_data_version = -1;   // more than one page: continue next poll
    }
    return queued;
}

int wn_tap_dump(wn_tap *t, int64_t rec_id, char **out) {
    *out = NULL;
    if (open_db(t)) return -1;
    sqlite3_stmt *st;
    const char *sql = rec_id < 0 ? "SELECT data FROM record ORDER BY rec_id DESC LIMIT 1" : "SELECT data FROM record WHERE rec_id = ?1";
    if (sqlite3_prepare_v2(t->db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (rec_id >= 0) sqlite3_bind_int64(st, 1, rec_id);
    int rc = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        *out = wn_plist_dump((const uint8_t *)sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0));
        rc = *out ? 0 : -1;
    }
    sqlite3_finalize(st);
    return rc;
}
