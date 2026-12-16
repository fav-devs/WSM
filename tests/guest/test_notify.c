// Unit tests: binary plist reader, usernoted record decoding (fixtures), privacy/config, JSON line,
// rate limiting, de-duplication, and the tap against a generated SQLite database shaped like
// usernoted's (app + record tables).
#define _POSIX_C_SOURCE 200809L
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_outbox.h"
#include "../../src/wsm-guest-agent/notify/wsm_bplist.h"
#include "../../src/wsm-guest-agent/notify/wsm_notify_core.h"
#include "../../src/wsm-guest-agent/notify/wsm_notify_tap.h"
#include <sqlite3.h>
#include <stdint.h>

static const char *g_fix;

static uint8_t *fixture(const char *name, size_t *len) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", g_fix, name);
    uint8_t *b = (uint8_t *)read_file(p, len);
    if (!b) fprintf(stderr, "missing fixture %s\n", p);
    return b;
}

static const char *exp_str(const wj *e, const char *k) {
    const wj *v = wj_get(e, k);
    return v && v->t == WJ_STR ? v->s : NULL;
}

static void test_fixture(const char *name) {
    char f1[128], f2[128];
    snprintf(f1, sizeof f1, "%s.bplist", name);
    snprintf(f2, sizeof f2, "%s.expected.json", name);
    size_t bl, el;
    uint8_t *blob = fixture(f1, &bl);
    char *exp = (char *)fixture(f2, &el);
    CHECK(blob && exp);
    if (!blob || !exp) { free(blob); free(exp); return; }
    char err[128];
    wj *e = wj_parse(exp, el, err, sizeof err);
    CHECK(e != NULL);
    wn_record r;
    CHECK_INT(wn_record_from_plist(blob, bl, &r), 0);
    CHECK_STR(r.bundle, exp_str(e, "bundle"));
    CHECK_STR(r.title, exp_str(e, "title"));
    CHECK_STR(r.subtitle ? r.subtitle : "", exp_str(e, "subtitle"));
    CHECK_STR(r.body ? r.body : "", exp_str(e, "body"));
    const char *iso = exp_str(e, "time_iso");
    CHECK_INT(r.has_date, iso != NULL);
    if (iso && r.has_date) { char got[32]; wn_iso8601(r.date, got); CHECK_STR(got, iso); }
    // The whole contract line: N <base64(json)> decodes back to valid JSON with the same fields.
    wn_config c; wn_config_default(&c);
    char *json = wn_build_json(&c, "41", &r, NULL, "iVBORw0KGgo=", 0);
    char *line = wn_build_line(json);
    CHECK(line && wsm_line_valid(line, strlen(line)));
    uint8_t *dec; size_t dl;
    CHECK_INT(wsm_b64_decode(line + 2, strlen(line) - 2, &dec, &dl), 0);
    wj *j = wj_parse((const char *)dec, dl, err, sizeof err);
    CHECK(j != NULL);
    CHECK_STR(exp_str(j, "id"), "41");
    CHECK_STR(exp_str(j, "bundle"), exp_str(e, "bundle"));
    CHECK_STR(exp_str(j, "title"), exp_str(e, "title"));
    CHECK_STR(exp_str(j, "body"), exp_str(e, "body"));
    CHECK_STR(exp_str(j, "icon_png_b64"), "iVBORw0KGgo=");
    CHECK(exp_str(j, "app") && exp_str(j, "time_iso") && exp_str(j, "subtitle"));
    wj_free(j); free(dec); free(line); free(json);
    char *dump = wn_plist_dump(blob, bl);
    CHECK(dump && strlen(dump) > 10);
    free(dump);
    wn_record_free(&r); wj_free(e); free(blob); free(exp);
}

static void test_bplist_robustness(void) {
    size_t n;
    uint8_t *bad = fixture("corrupt_truncated.bplist", &n);
    wn_record r;
    CHECK(bad && wn_record_from_plist(bad, n, &r) != 0);
    free(bad);
    CHECK(bp_parse((const uint8_t *)"bplist00", 8) == NULL);
    CHECK(wn_record_from_plist((const uint8_t *)"not a plist at all, just some text....!!", 41, &r) != 0);
    // Fuzz: every single-byte corruption of a valid blob must be handled (parse or refuse).
    uint8_t *good = fixture("keyed_archive.bplist", &n);
    if (good) {
        for (size_t i = 0; i < n; i++)
            for (int v = 0; v < 256; v += 51) {
                uint8_t save = good[i];
                good[i] = (uint8_t)v;
                if (wn_record_from_plist(good, n, &r) == 0) wn_record_free(&r);
                good[i] = save;
            }
        for (size_t k = 0; k < n; k++) { if (wn_record_from_plist(good, k, &r) == 0) wn_record_free(&r); }
        CHECK(1);
        free(good);
    }
}

static void test_config_privacy(void) {
    wn_config c;
    const char *txt = "# comment\n\n  on \ncontent=title\nicons=off\ndeny= com.a , com.b\nrate=3/6\nfuture=1\n";
    wn_config_parse(&c, txt, strlen(txt));
    CHECK(c.enabled && c.content == WN_CONTENT_TITLE && !c.icons && c.ndeny == 2);
    CHECK_STR(c.deny[1], "com.b");
    CHECK(c.burst == 3 && c.per_minute == 6);
    CHECK(!wn_app_allowed(&c, "com.a") && wn_app_allowed(&c, "com.c"));
    wn_config_parse(&c, "off\n", 4);
    CHECK(!c.enabled);
    wn_config_parse(&c, "", 0);
    CHECK(!c.enabled);
    wn_config_parse(&c, "notifications=on\nallow=com.x\n", 29);
    CHECK(c.enabled && wn_app_allowed(&c, "com.x") && !wn_app_allowed(&c, "com.y"));

    wn_record r = { (char *)"com.apple.MobileSMS", (char *)"Alex", (char *)"Chat", (char *)"secret", 0, 1 };
    char err[64];
    wn_config_parse(&c, "on\ncontent=title\n", 17);
    char *j = wn_build_json(&c, "1", &r, "Messages", "AAAA", 0);
    wj *v = wj_parse(j, strlen(j), err, sizeof err);
    CHECK_STR(exp_str(v, "title"), "Alex");
    CHECK_STR(exp_str(v, "body"), "");
    CHECK_STR(exp_str(v, "subtitle"), "");
    CHECK_STR(exp_str(v, "app"), "Messages");
    CHECK_STR(exp_str(v, "time_iso"), "2001-01-01T00:00:00Z");
    CHECK_STR(exp_str(v, "icon_png_b64"), "AAAA");
    wj_free(v); free(j);
    wn_config_parse(&c, "on\ncontent=none\nicons=off\n", 26);
    j = wn_build_json(&c, "1", &r, NULL, "AAAA", 0);
    v = wj_parse(j, strlen(j), err, sizeof err);
    CHECK_STR(exp_str(v, "title"), "MobileSMS");                // no content: app name only
    CHECK_STR(exp_str(v, "body"), "New notification");
    CHECK(wj_get(v, "icon_png_b64") == NULL);
    CHECK(strstr(j, "secret") == NULL && strstr(j, "Alex") == NULL);
    wj_free(v); free(j);
    // Icons over the host's 256 KB are left out; the limit itself is still sent.
    wn_config_parse(&c, "on\n", 3);
    char *big = (char *)malloc(WN_MAX_ICON_B64 + 5);
    if (big) {
        memset(big, 'A', WN_MAX_ICON_B64 + 4);
        big[WN_MAX_ICON_B64 + 4] = 0;
        j = wn_build_json(&c, "1", &r, NULL, big, 0);
        CHECK(j && strstr(j, "icon_png_b64") == NULL);
        free(j);
        big[WN_MAX_ICON_B64] = 0;
        j = wn_build_json(&c, "1", &r, NULL, big, 0);
        CHECK(j && strstr(j, "icon_png_b64") != NULL);
        char *line = j ? wn_build_line(j) : NULL;
        CHECK(line && strlen(line) <= WN_MAX_LINE);                 // biggest icon + text still fits
        free(line); free(j); free(big);
    }
    // Long bodies are clipped on a UTF-8 boundary.
    char longbody[5000];
    for (int i = 0; i < 4998; i += 2) { longbody[i] = (char)0xC3; longbody[i + 1] = (char)0xA9; }
    longbody[4998] = 0;
    wn_record lr = { (char *)"b", (char *)"t", NULL, longbody, 0, 0 };
    wn_config_default(&c);
    j = wn_build_json(&c, "2", &lr, NULL, NULL, 0);
    v = wj_parse(j, strlen(j), err, sizeof err);
    CHECK(v && strlen(exp_str(v, "body")) <= 2048 + 3);
    wj_free(v); free(j);
}

static void test_limiter_dedup(void) {
    wn_config c; wn_config_default(&c);         // 8 burst, 30/min, 4 per app per 10 s
    wn_limiter l; wn_limiter_init(&l, &c, 0);
    int ok = 0;
    for (int i = 0; i < 10; i++) ok += wn_limiter_take(&l, &c, "chatty", i);
    CHECK_INT(ok, 4);                           // per-app cap
    for (int i = 0; i < 10; i++) ok += wn_limiter_take(&l, &c, i % 2 ? "a" : "b", 100 + i);
    CHECK_INT(ok, 8);                           // global burst used up (4 + 4)
    CHECK_INT(l.dropped, 12);
    CHECK_INT(wn_limiter_take(&l, &c, "c", 200), 0);
    CHECK_INT(wn_limiter_take(&l, &c, "c", 200 + 2001), 1);   // refilled: 30/min = one per 2 s
    wn_dedup d; memset(&d, 0, sizeof d);
    wn_record r = { (char *)"x", (char *)"t", NULL, (char *)"b", 0, 0 };
    CHECK_INT(wn_dedup_seen(&d, &r, 1000, 2000), 0);
    CHECK_INT(wn_dedup_seen(&d, &r, 1500, 2000), 1);
    CHECK_INT(wn_dedup_seen(&d, &r, 4000, 2000), 0);
    wn_record r2 = { (char *)"x", (char *)"t", NULL, (char *)"c", 0, 0 };
    CHECK_INT(wn_dedup_seen(&d, &r2, 4001, 2000), 0);
}

// ---------------------------------------------------------------- tap against a fake usernoted DB

static char g_lines[64][8192];
static int g_nlines;
static void capture(void *ctx, const char *line) { (void)ctx; if (g_nlines < 64) snprintf(g_lines[g_nlines++], 8192, "%s", line); }
static char *fake_name(void *ctx, const char *b) { (void)ctx; return strcmp(b, "com.apple.MobileSMS") ? NULL : strdup("Messages"); }
static char *fake_icon(void *ctx, const char *b) { (void)ctx; (void)b; return strdup("iVBORw0KGgo="); }

static void db_exec(sqlite3 *db, const char *sql) {
    char *e = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &e) != SQLITE_OK) { fprintf(stderr, "sql: %s\n", e); g_failures++; }
    sqlite3_free(e);
}

static void db_add(sqlite3 *db, int app_id, const char *fixture_name) {
    size_t n;
    uint8_t *blob = fixture(fixture_name, &n);
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "INSERT INTO record (app_id, uuid, data, delivered_date, presented, style) VALUES (?1, randomblob(16), ?2, 800000000, 1, 1)", -1, &st, NULL);
    sqlite3_bind_int(st, 1, app_id);
    sqlite3_bind_blob(st, 2, blob, (int)n, SQLITE_TRANSIENT);
    CHECK_INT(sqlite3_step(st), SQLITE_DONE);
    sqlite3_finalize(st);
    free(blob);
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static void decode_line(const char *line, char *out, size_t n) {
    uint8_t *d; size_t dl;
    out[0] = 0;
    if (strncmp(line, "N ", 2) || wsm_b64_decode(line + 2, strlen(line) - 2, &d, &dl)) return;
    snprintf(out, n, "%s", (char *)d);
    free(d);
}

static void test_tap(const char *tmp) {
    char support[512], db_path[600], cfg[600], json[8192];
    snprintf(support, sizeof support, "%s/tap-support", tmp);
    snprintf(db_path, sizeof db_path, "%s/usernoted.db", tmp);
    snprintf(cfg, sizeof cfg, "%s/notifications", support);
    CHECK_INT(wsm_outbox_prepare(support), 0);
    sqlite3 *db;
    CHECK_INT(sqlite3_open(db_path, &db), SQLITE_OK);
    db_exec(db, "PRAGMA journal_mode=WAL;"
                "CREATE TABLE app (app_id INTEGER PRIMARY KEY, identifier VARCHAR, badge INTEGER NULL, flags INTEGER, path VARCHAR);"
                "CREATE TABLE record (rec_id INTEGER PRIMARY KEY, app_id INTEGER, uuid BLOB, data BLOB, request_date REAL,"
                " request_last_date REAL, delivered_date REAL, presented Bool, style INTEGER, snooze_fire_date REAL);"
                "INSERT INTO app (app_id, identifier, flags) VALUES (1, 'com.apple.MobileSMS', 0), (2, 'com.example.chat', 0),"
                " (3, 'com.apple.reminders', 0), (4, 'com.apple.iCal', 0);");
    db_add(db, 1, "plain_message.bplist");      // history: must never be replayed
    db_add(db, 2, "utf16_emoji.bplist");

    wn_hooks h = { fake_name, fake_icon, NULL, capture };
    wn_tap *t = wn_tap_new(db_path, support, &h);
    // Switch off (no file): nothing, and the database is not opened.
    CHECK_INT(wn_tap_poll(t, 1000), 0);
    write_text(cfg, "on\n");
    CHECK_INT(wn_tap_poll(t, 2000), 0);         // first run: watermark = newest record
    db_add(db, 1, "plain_message.bplist");
    db_add(db, 3, "flat_no_date.bplist");
    db_add(db, 4, "keyed_archive.bplist");
    g_nlines = 0;
    CHECK_INT(wn_tap_poll(t, 3000), 3);
    CHECK_INT(g_nlines, 3);
    decode_line(g_lines[0], json, sizeof json);
    char err[64];
    wj *v = wj_parse(json, strlen(json), err, sizeof err);
    CHECK_STR(exp_str(v, "id"), "3");
    CHECK_STR(exp_str(v, "app"), "Messages");
    CHECK_STR(exp_str(v, "title"), "Alex");
    CHECK_STR(exp_str(v, "time_iso"), "2026-12-09T10:15:30Z");
    CHECK_STR(exp_str(v, "icon_png_b64"), "iVBORw0KGgo=");
    wj_free(v);
    decode_line(g_lines[2], json, sizeof json);
    v = wj_parse(json, strlen(json), err, sizeof err);
    CHECK_STR(exp_str(v, "bundle"), "com.apple.iCal");
    CHECK_STR(exp_str(v, "body"), "in 10 minutes");
    wj_free(v);
    CHECK_INT(wn_tap_poll(t, 4000), 0);         // nothing new
    wn_tap_free(t);

    // Restart: continues from the saved state, and the app table wins over the plist's app key.
    db_add(db, 2, "plain_message.bplist");
    t = wn_tap_new(db_path, support, &h);
    g_nlines = 0;
    CHECK_INT(wn_tap_poll(t, 5000), 1);
    decode_line(g_lines[0], json, sizeof json);
    v = wj_parse(json, strlen(json), err, sizeof err);
    CHECK_STR(exp_str(v, "id"), "6");
    CHECK_STR(exp_str(v, "bundle"), "com.example.chat");
    wj_free(v);

    // Privacy: deny list and content=none take effect without a restart.
    write_text(cfg, "on\ncontent=none\ndeny=com.apple.reminders\n");
    db_add(db, 3, "flat_no_date.bplist");
    db_add(db, 1, "plain_message.bplist");
    g_nlines = 0;
    CHECK_INT(wn_tap_poll(t, 6000 + 1000), 1);
    decode_line(g_lines[0], json, sizeof json);
    CHECK(strstr(json, "Alex") == NULL && strstr(json, "slides") == NULL);
    CHECK(strstr(json, "\"title\":\"Messages\"") != NULL);

    // A burst is cut by the rate limit and summarized later.
    write_text(cfg, "on\nrate=2/1\n");
    for (int i = 0; i < 3; i++) db_add(db, 2, "utf16_emoji.bplist");   // exact repeats: de-duplicated
    db_add(db, 1, "plain_message.bplist");
    db_add(db, 3, "flat_no_date.bplist");
    db_add(db, 4, "keyed_archive.bplist");
    g_nlines = 0;
    int n = wn_tap_poll(t, 10000);
    CHECK_INT(n, 2);                            // burst of 2; 2 dropped by the limit, 2 repeats ignored
    CHECK_INT(wn_tap_poll(t, 80000), 1);        // the summary line
    decode_line(g_lines[g_nlines - 1], json, sizeof json);
    CHECK(strstr(json, "not shown") != NULL && strstr(json, "\"id\":\"wsm-drop-") != NULL);

    // Database recreated (fewer rows than the watermark): restart from its newest record.
    db_exec(db, "DELETE FROM record;");
    db_add(db, 1, "plain_message.bplist");
    g_nlines = 0;
    CHECK_INT(wn_tap_poll(t, 90000), 0);
    db_add(db, 1, "keyed_archive.bplist");
    CHECK_INT(wn_tap_poll(t, 95000), 1);

    // Without hooks.print the lines go to the outbox, ready for the bridge.
    wn_tap_free(t);
    wn_hooks h2 = { NULL, NULL, NULL, NULL };
    t = wn_tap_new(db_path, support, &h2);
    write_text(cfg, "on\n");
    db_add(db, 4, "keyed_archive.bplist");
    CHECK_INT(wn_tap_poll(t, wsm_now_ms()), 1);
    char drained[700];
    snprintf(drained, sizeof drained, "%s/drained.txt", tmp);
    FILE *f = fopen(drained, "w+");
    CHECK_INT(wsm_outbox_drain(support, f, wsm_now_ms()), 1);
    fclose(f);
    char *dump = NULL;
    CHECK_INT(wn_tap_dump(t, -1, &dump), 0);
    CHECK(dump && strstr(dump, "NSKeyedArchiver"));
    free(dump);
    wn_tap_free(t);

    // Unreadable database: a clear error, no crash.
    wn_tap *bad = wn_tap_new("/nonexistent/db2/db", support, &h);
    CHECK_INT(wn_tap_poll(bad, 1000), -1);
    CHECK(strstr(wn_tap_error(bad), "Full Disk Access") != NULL);
    wn_tap_free(bad);
    sqlite3_close(db);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: test_notify <fixtures dir> <tmp dir>\n"); return 2; }
    g_fix = argv[1];
    const char *names[] = { "plain_message", "utf16_emoji", "flat_no_date", "keyed_archive" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) test_fixture(names[i]);
    test_bplist_robustness();
    test_config_privacy();
    test_limiter_dedup();
    test_tap(argv[2]);
    return test_summary("test_notify");
}
