// Unit tests: running-apps mirroring and WSM Companion, guest side (common/wsm_apps.c) and the bridge
// commands that feed it (ACTIVATE/QUIT/HIDE/APPS_SYNC/W in wsm_bridge.c).
//   test_apps <tmp dir>
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"   // test paths are short; buffers are generous
#endif
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_apps.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_outbox.h"
#include "../../src/wsm-guest-agent/wsm_bridge.h"
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static char g_tmp[900];

static void fresh_dir(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", g_tmp, name);
    char cmd[2100];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s'", out, out);
    if (system(cmd) != 0) { fprintf(stderr, "cannot make %s\n", out); exit(2); }
}

static void write_text(const char *path, const char *s) {
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(2); }
    fputs(s, f);
    fclose(f);
}

// Every pending outbox line, joined by '\n' (malloc'ed).
static char *drain(const char *support, int64_t now) {
    char p[1100];
    snprintf(p, sizeof p, "%s/drain.txt", g_tmp);
    FILE *f = fopen(p, "wb");
    wsm_outbox_drain(support, f, now);
    fclose(f);
    size_t n;
    char *s = read_file(p, &n);
    return s ? s : strdup("");
}

// Decodes "<kind> <b64>" and returns the JSON (malloc'ed) or NULL.
static char *payload(const char *line, char kind) {
    if (!line || line[0] != kind || line[1] != ' ') return NULL;
    const char *end = strchr(line, '\n');
    size_t n = end ? (size_t)(end - line - 2) : strlen(line + 2);
    uint8_t *d; size_t dl;
    if (wsm_b64_decode(line + 2, n, &d, &dl) != 0) return NULL;
    return (char *)d;
}

static int count_lines(const char *s, char kind) {
    int n = 0;
    for (const char *p = s; p && *p; ) {
        if (p[0] == kind && p[1] == ' ') n++;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return n;
}

static void test_bundle(void) {
    CHECK(wsm_bundle_valid("com.apple.Safari"));
    CHECK(wsm_bundle_valid("org.mozilla.firefox-dev_2"));
    CHECK(!wsm_bundle_valid(""));
    CHECK(!wsm_bundle_valid(NULL));
    CHECK(!wsm_bundle_valid(".hidden"));
    CHECK(!wsm_bundle_valid("-x"));
    CHECK(!wsm_bundle_valid("com.x;rm -rf"));
    CHECK(!wsm_bundle_valid("com.x y"));
    char big[300]; memset(big, 'a', 256); big[256] = 0;
    CHECK(!wsm_bundle_valid(big));
    CHECK(wsm_bundle_quit_protected("com.apple.dock"));
    CHECK(wsm_bundle_quit_protected("COM.APPLE.FINDER"));
    CHECK(!wsm_bundle_quit_protected("com.apple.Safari"));
}

static void test_apps_json(void) {
    wsm_app_info a[] = {
        { "com.z.bg", "Zeta Helper", NULL, "/Applications/Z.app", NULL, 40, WSM_POLICY_PROHIBITED, 0, 0, 0 },
        { "com.apple.Safari", "Safari", "/c/s.png", "/Applications/Safari.app", "3", 12, WSM_POLICY_REGULAR, 0, 1, 2 },
        { "com.menu.only", "Bartender \"5\"", NULL, NULL, NULL, 30, WSM_POLICY_ACCESSORY, 0, 0, 0 },
        { "com.apple.mail", "mail", NULL, NULL, NULL, 20, WSM_POLICY_REGULAR, 1, 0, -1 },
        { "", "no bundle", NULL, NULL, NULL, 50, WSM_POLICY_REGULAR, 0, 0, 0 },
        { "com.bad pid", "x", NULL, NULL, NULL, 51, WSM_POLICY_REGULAR, 0, 0, 0 },
        { "com.zero.pid", "x", NULL, NULL, NULL, 0, WSM_POLICY_REGULAR, 0, 0, 0 },
    };
    char *j = wsm_apps_json(a, sizeof a / sizeof a[0]);
    CHECK_STR(j, "{\"v\":1,\"apps\":["
        "{\"bundle\":\"com.apple.mail\",\"name\":\"mail\",\"pid\":20,\"policy\":\"regular\",\"hidden\":true,\"active\":false,\"windows\":-1,\"badge\":\"\",\"icon\":\"\",\"path\":\"\"},"
        "{\"bundle\":\"com.apple.Safari\",\"name\":\"Safari\",\"pid\":12,\"policy\":\"regular\",\"hidden\":false,\"active\":true,\"windows\":2,\"badge\":\"3\",\"icon\":\"/c/s.png\",\"path\":\"/Applications/Safari.app\"},"
        "{\"bundle\":\"com.menu.only\",\"name\":\"Bartender \\\"5\\\"\",\"pid\":30,\"policy\":\"accessory\",\"hidden\":false,\"active\":false,\"windows\":0,\"badge\":\"\",\"icon\":\"\",\"path\":\"\"},"
        "{\"bundle\":\"com.z.bg\",\"name\":\"Zeta Helper\",\"pid\":40,\"policy\":\"prohibited\",\"hidden\":false,\"active\":false,\"windows\":0,\"badge\":\"\",\"icon\":\"\",\"path\":\"/Applications/Z.app\"}]}");
    char err[80];
    wj *v = wj_parse(j, strlen(j), err, sizeof err);
    CHECK(v && wj_get(v, "apps") && wj_get(v, "apps")->count == 4);
    wj_free(v);
    // Order of the input does not matter: the same state gives the same text.
    wsm_app_info b[sizeof a / sizeof a[0]];
    for (size_t i = 0; i < sizeof a / sizeof a[0]; i++) b[i] = a[sizeof a / sizeof a[0] - 1 - i];
    char *k = wsm_apps_json(b, sizeof b / sizeof b[0]);
    CHECK_STR(k, j);
    free(j); free(k);
    j = wsm_apps_json(NULL, 0);
    CHECK_STR(j, "{\"v\":1,\"apps\":[]}");
    free(j);
}

static void test_menubar_json(void) {
    wsm_menu_node file_items[] = {
        { "New Window", "N", 1, 1, 0, NULL, 0 },
        { "", NULL, 0, 0, 1, NULL, 0 },
        { "Save As\xE2\x80\xA6", "S", 1 | 2, 0, 0, NULL, 0 },
    };
    wsm_menu_node deep3[] = { { "level3", NULL, 0, 1, 0, NULL, 0 } };
    wsm_menu_node deep2[] = { { "level2", NULL, 0, 1, 0, deep3, 1 } };
    wsm_menu_node deep1[] = { { "level1", NULL, 0, 1, 0, deep2, 1 } };
    wsm_menu_node bar[] = {
        { "Apple", NULL, 0, 1, 0, NULL, 0 },
        { "File", NULL, 0, 1, 0, file_items, 3 },
        { "Deep", NULL, 0, 1, 0, deep1, 1 },
    };
    char *j = wsm_menubar_json("com.apple.TextEdit", "TextEdit", 77, 1, bar, 3, 0);
    CHECK_STR(j, "{\"v\":1,\"bundle\":\"com.apple.TextEdit\",\"name\":\"TextEdit\",\"pid\":77,\"ax\":true,\"items\":["
        "{\"title\":\"Apple\",\"enabled\":true},"
        "{\"title\":\"File\",\"enabled\":true,\"items\":["
          "{\"title\":\"New Window\",\"enabled\":true,\"key\":\"N\",\"mods\":1},"
          "{\"title\":\"\",\"enabled\":false,\"separator\":true},"
          "{\"title\":\"Save As\xE2\x80\xA6\",\"enabled\":false,\"key\":\"S\",\"mods\":3}]},"
        "{\"title\":\"Deep\",\"enabled\":true,\"items\":[{\"title\":\"level1\",\"enabled\":true,\"items\":["
          "{\"title\":\"level2\",\"enabled\":true}]}]}],\"truncated\":true}");
    free(j);
    j = wsm_menubar_json("com.apple.TextEdit", "TextEdit", 77, 1, bar, 3, 2);   // node budget
    CHECK_STR(j, "{\"v\":1,\"bundle\":\"com.apple.TextEdit\",\"name\":\"TextEdit\",\"pid\":77,\"ax\":true,\"items\":["
        "{\"title\":\"Apple\",\"enabled\":true},{\"title\":\"File\",\"enabled\":true,\"items\":[]}],\"truncated\":true}");
    free(j);
    j = wsm_menubar_json("com.apple.TextEdit", "TextEdit", 77, 0, bar, 3, 0);   // no Accessibility
    CHECK_STR(j, "{\"v\":1,\"bundle\":\"com.apple.TextEdit\",\"name\":\"TextEdit\",\"pid\":77,\"ax\":false,\"items\":[]}");
    free(j);
    j = wsm_menubar_json("bad bundle", NULL, -3, 0, NULL, 0, 0);
    CHECK_STR(j, "{\"v\":1,\"bundle\":\"\",\"name\":\"\",\"pid\":0,\"ax\":false,\"items\":[]}");
    free(j);
}

static void test_emit(void) {
    char sup[1000];
    fresh_dir(sup, sizeof sup, "emit");
    wsm_emitter e = { NULL, 0 };
    int64_t t = 1700000000000LL;
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[]}", t, WSM_APPS_REFRESH_MS, 0), 1);
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[]}", t + 1000, WSM_APPS_REFRESH_MS, 0), 0);
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[1]}", t + 2000, WSM_APPS_REFRESH_MS, 0), 1);
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[2]}", t + 3000, WSM_APPS_REFRESH_MS, 0), 1);
    // Three snapshots queued, only the newest is still waiting.
    char *out = drain(sup, t + 4000);
    CHECK_INT(count_lines(out, 'A'), 1);
    char *p = payload(out, 'A');
    CHECK_STR(p, "{\"v\":1,\"apps\":[2]}");
    free(p); free(out);
    out = drain(sup, t + 4000);
    CHECK_STR(out, "");                                         // A lines are not kept for an ACK
    free(out);
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[2]}", t + 5000, WSM_APPS_REFRESH_MS, 1), 1);   // force
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"v\":1,\"apps\":[2]}", t + 5000 + WSM_APPS_REFRESH_MS, WSM_APPS_REFRESH_MS, 0), 1);
    out = drain(sup, t + 6000 + WSM_APPS_REFRESH_MS);
    CHECK_INT(count_lines(out, 'A'), 1);
    free(out);
    // M lines are coalesced on their own; an A line next to them is untouched.
    wsm_emitter m = { NULL, 0 };
    CHECK_INT(wsm_emit_snapshot(sup, &m, 'M', "{\"m\":1}", t, 0, 0), 1);
    CHECK_INT(wsm_emit_snapshot(sup, &e, 'A', "{\"a\":1}", t, 0, 0), 1);
    CHECK_INT(wsm_emit_snapshot(sup, &m, 'M', "{\"m\":2}", t + 1, 0, 0), 1);
    CHECK_INT(wsm_emit_snapshot(sup, &m, 'M', "{\"m\":2}", t + 999999, 0, 0), 0);   // no refresh for M
    out = drain(sup, t + 10);
    CHECK_INT(count_lines(out, 'M'), 1);
    CHECK_INT(count_lines(out, 'A'), 1);
    free(out);
    // An M line nobody picked up within a minute is dropped (a stale menu is useless).
    CHECK_INT(wsm_emit_snapshot(sup, &m, 'M', "{\"m\":3}", t, 0, 0), 1);
    out = drain(sup, t + WSM_TTL_MENU_MS + 1);
    CHECK_STR(out, "");
    free(out);
    CHECK_INT(wsm_emit_snapshot(sup, &m, 'N', "{}", t, 0, 0), -1);
    wsm_emitter_free(&e); wsm_emitter_free(&m);
}

static void test_lines(void) {
    CHECK(!wsm_line_valid("A 0", 3));            // the reporter's own setup flag, never queued
    CHECK(!wsm_line_valid("A 1", 3));
    CHECK(wsm_line_valid("A e30=", 6));
    CHECK(wsm_line_valid("M e30=", 6));
    CHECK(wsm_line_valid("L e30=", 6));
    CHECK(!wsm_line_valid("W e30=", 6));         // host -> guest only
    CHECK(wsm_outbox_kind_valid('L') && !wsm_outbox_kind_valid('W') && !wsm_outbox_kind_valid('C'));
}

static void test_badge(void) {
    char b[16];
    CHECK_INT(wsm_parse_badge("\"StatusLabel\"={ \"label\"=\"3\" }\n", b, sizeof b), 1);
    CHECK_STR(b, "3");
    CHECK_INT(wsm_parse_badge("\"StatusLabel\"={ \"label\"=\"\\\"new\\\"\" }", b, sizeof b), 5);
    CHECK_STR(b, "\"new\"");
    CHECK_INT(wsm_parse_badge("\"StatusLabel\"=[ NULL ]", b, sizeof b), 0);
    CHECK_INT(wsm_parse_badge("", b, sizeof b), 0);
    CHECK_INT(wsm_parse_badge(NULL, b, sizeof b), 0);
    CHECK_INT(wsm_parse_badge("\"label\"=\"unterminated", b, sizeof b), 0);
    CHECK_STR(b, "");
    CHECK_INT(wsm_parse_badge("\"label\"=\"0123456789ABCDEFXYZ\"", b, sizeof b), 15);   // cut to the buffer
}

typedef struct { char log[2000]; int n; } cmd_log;
static void on_cmd(const char *verb, const char *bundle, void *ctx) {
    cmd_log *l = (cmd_log *)ctx;
    size_t k = strlen(l->log);
    snprintf(l->log + k, sizeof l->log - k, "%s%s%s;", verb, *bundle ? " " : "", bundle);
    l->n++;
}

static void test_appcmd(void) {
    char sup[1000];
    fresh_dir(sup, sizeof sup, "appcmd");
    int64_t t = 1700000000000LL;
    CHECK_INT(wsm_appcmd_put(sup, "ACTIVATE", "com.apple.Safari", t), 0);
    CHECK_INT(wsm_appcmd_put(sup, "HIDE", "com.apple.mail", t + 1), 0);
    CHECK_INT(wsm_appcmd_put(sup, "SYNC", NULL, t + 2), 0);
    CHECK_INT(wsm_appcmd_put(sup, "QUIT", "com.apple.TextEdit", t + 3), 0);
    CHECK(wsm_appcmd_put(sup, "QUIT", "com.apple.dock", t) != 0);        // never quit the Dock
    CHECK(wsm_appcmd_put(sup, "ACTIVATE", "bad bundle", t) != 0);
    CHECK(wsm_appcmd_put(sup, "LAUNCH", "com.apple.Safari", t) != 0);
    CHECK(wsm_appcmd_put(sup, "ACTIVATE", NULL, t) != 0);
    cmd_log l = { "", 0 };
    CHECK_INT(wsm_appcmd_take(sup, t + 5000, on_cmd, &l), 4);
    CHECK_STR(l.log, "ACTIVATE com.apple.Safari;HIDE com.apple.mail;SYNC;QUIT com.apple.TextEdit;");
    CHECK_INT(wsm_appcmd_take(sup, t + 5000, on_cmd, &l), 0);            // each runs once
    // Too old: dropped without running.
    CHECK_INT(wsm_appcmd_put(sup, "ACTIVATE", "com.apple.Safari", t), 0);
    CHECK_INT(wsm_appcmd_take(sup, t + WSM_APPCMD_TTL_MS + 1, on_cmd, &l), 0);
    // A hand-written file with junk is ignored and removed.
    char p[1200];
    snprintf(p, sizeof p, "%s/apps-cmd/%013lld-1-0.cmd", sup, (long long)t);
    write_text(p, "ACTIVATE com.x;reboot\n");
    CHECK_INT(wsm_appcmd_take(sup, t, on_cmd, &l), 0);
    CHECK(access(p, F_OK) != 0);
    // Bounded spool.
    for (int i = 0; i < WSM_APPCMD_MAX_FILES + 10; i++) wsm_appcmd_put(sup, "HIDE", "com.a.b", t + i);
    cmd_log m = { "", 0 };
    CHECK_INT(wsm_appcmd_take(sup, t + 100, on_cmd, &m), WSM_APPCMD_MAX_FILES);
    // Agent liveness marker.
    CHECK_INT(wsm_apps_agent_age_ms(sup, wsm_now_ms()), -1);
    CHECK_INT(wsm_apps_agent_touch(sup), 0);
    int64_t age = wsm_apps_agent_age_ms(sup, wsm_now_ms());
    CHECK(age >= 0 && age < 5000);
}

static void test_hostwin(void) {
    char sup[1000], p[1200];
    fresh_dir(sup, sizeof sup, "hostwin");
    const char *ok = "{\"v\":1,\"apps\":[],\"windows\":[]}";
    CHECK_INT(wsm_hostwin_store(sup, ok, strlen(ok)), 0);
    snprintf(p, sizeof p, "%s/host-windows.json", sup);
    size_t n;
    char *s = read_file(p, &n);
    CHECK_STR(s, ok);
    free(s);
    CHECK(wsm_hostwin_store(sup, "[1]", 3) != 0);
    CHECK(wsm_hostwin_store(sup, "{\"v\":2}", 7) != 0);
    CHECK(wsm_hostwin_store(sup, "{\"v\":1", 6) != 0);
    CHECK(wsm_hostwin_store(sup, "", 0) != 0);
    char *big = (char *)malloc(WSM_HOSTWIN_MAX + 20);
    memset(big, ' ', WSM_HOSTWIN_MAX + 10);
    memcpy(big, "{\"v\":1}", 7);
    CHECK(wsm_hostwin_store(sup, big, WSM_HOSTWIN_MAX + 10) != 0);
    free(big);
    s = read_file(p, &n);
    CHECK_STR(s, ok);                                                     // a bad document changes nothing
    free(s);
}

static char *l_payload(const char *sup) {
    char *out = drain(sup, wsm_now_ms());
    char *p = payload(out, 'L');
    free(out);
    return p;
}

static void test_launch(void) {
    char sup[1000], root[1000], other[1000], p[1300], err[200];
    fresh_dir(sup, sizeof sup, "launch-support");
    fresh_dir(root, sizeof root, "launch-share");
    fresh_dir(other, sizeof other, "launch-mac");
    setenv("WSM_SHARED_ROOT", root, 1);
    snprintf(p, sizeof p, "%s/C/Users/me/Documents", root);
    char cmd[3000];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s' '%s/C/Users/me/Downloads/From Mac' && echo hi > '%s/report.docx' && "
             "echo mac > '%s/notes.txt' && ln -s '%s/notes.txt' '%s/C/escape.txt'", p, root, p, other, other, root);
    CHECK_INT(system(cmd), 0);
    int64_t now = wsm_now_ms();

    CHECK_INT(wsm_launch_put(sup, "url", "https://example.com/a?b=1", now, err, sizeof err), 0);
    char *j = l_payload(sup);
    CHECK_STR(j, "{\"v\":1,\"kind\":\"url\",\"target\":\"https://example.com/a?b=1\"}");
    free(j);
    CHECK(wsm_launch_put(sup, "url", "javascript:alert(1)", now, err, sizeof err) != 0);
    CHECK(wsm_launch_put(sup, "url", "file:///C:/Windows/System32/cmd.exe", now, err, sizeof err) != 0);
    CHECK(wsm_launch_put(sup, "url", "https://", now, err, sizeof err) != 0);
    CHECK(wsm_launch_put(sup, "cmd", "calc.exe", now, err, sizeof err) != 0);
    CHECK_STR(err, "unknown kind");
    CHECK(wsm_launch_put(sup, "app", "bad\nid", now, err, sizeof err) != 0);
    CHECK_INT(wsm_launch_put(sup, "window", "w4660", now, err, sizeof err), 0);
    j = l_payload(sup);
    CHECK_STR(j, "{\"v\":1,\"kind\":\"window\",\"target\":\"w4660\"}");
    free(j);
    CHECK_INT(wsm_launch_put(sup, "app", "Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", now, err, sizeof err), 0);
    j = l_payload(sup);
    CHECK_STR(j, "{\"v\":1,\"kind\":\"app\",\"target\":\"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App\"}");
    free(j);

    char f[1300], want[2400];
    snprintf(f, sizeof f, "%s/report.docx", p);
    CHECK_INT(wsm_launch_put(sup, "file", f, now, err, sizeof err), 0);
    j = l_payload(sup);
    char rf[4096];
    CHECK(realpath(f, rf) != NULL);
    snprintf(want, sizeof want, "{\"v\":1,\"kind\":\"file\",\"target\":\"%s\"}", rf);
    CHECK_STR(j, want);
    free(j);
    CHECK(wsm_launch_put(sup, "folder", f, now, err, sizeof err) != 0);           // a file is not a folder
    CHECK_INT(wsm_launch_put(sup, "folder", p, now, err, sizeof err), 0);
    free(l_payload(sup));
    snprintf(f, sizeof f, "%s/notes.txt", other);
    CHECK(wsm_launch_put(sup, "file", f, now, err, sizeof err) != 0);            // outside the share
    CHECK_STR(err, "not inside the shared Windows folders");
    snprintf(f, sizeof f, "%s/C/escape.txt", root);
    CHECK(wsm_launch_put(sup, "file", f, now, err, sizeof err) != 0);            // a symlink out of the share
    CHECK(wsm_launch_put(sup, "folder", root, now, err, sizeof err) != 0);       // the root itself
    snprintf(f, sizeof f, "%s/C/../../launch-mac/notes.txt", root);
    CHECK(wsm_launch_put(sup, "file", f, now, err, sizeof err) != 0);            // .. out of the share

    // open-on-windows: inside the share as is; outside: copied to the folder the host named.
    snprintf(f, sizeof f, "%s/report.docx", p);
    CHECK_INT(wsm_open_on_windows(sup, f, now, err, sizeof err), 0);
    j = l_payload(sup);
    CHECK(j && strstr(j, "\"kind\":\"file\"") && strstr(j, "report.docx"));
    free(j);
    snprintf(f, sizeof f, "%s/notes.txt", other);
    CHECK(wsm_open_on_windows(sup, f, now, err, sizeof err) != 0);               // no host-windows.json yet
    char hw[2400];
    snprintf(hw, sizeof hw, "{\"v\":1,\"folders\":{\"mac_outbox\":\"%s/C/Users/me/Downloads/From Mac\"}}", root);
    CHECK_INT(wsm_hostwin_store(sup, hw, strlen(hw)), 0);
    CHECK_INT(wsm_open_on_windows(sup, f, now, err, sizeof err), 0);
    CHECK_INT(wsm_open_on_windows(sup, f, now, err, sizeof err), 0);
    char *out = drain(sup, wsm_now_ms());
    CHECK_INT(count_lines(out, 'L'), 2);
    CHECK(strstr(out, "L ") != NULL);
    char *second = strchr(out, '\n');
    char *j1 = payload(out, 'L'), *j2 = second ? payload(second + 1, 'L') : NULL;
    CHECK(j1 && strstr(j1, "From Mac/notes.txt\""));
    CHECK(j2 && strstr(j2, "From Mac/notes (2).txt\""));
    free(j1); free(j2); free(out);
    snprintf(f, sizeof f, "%s/C/Users/me/Downloads/From Mac/notes (2).txt", root);
    size_t n;
    char *copied = read_file(f, &n);
    CHECK_STR(copied, "mac\n");
    free(copied);
    CHECK(wsm_open_on_windows(sup, other, now, err, sizeof err) != 0);           // a folder outside the share
    CHECK(wsm_open_on_windows(sup, "/no/such/file", now, err, sizeof err) != 0);
    snprintf(hw, sizeof hw, "{\"v\":1,\"folders\":{\"mac_outbox\":\"%s\"}}", other);   // not a shared folder
    CHECK_INT(wsm_hostwin_store(sup, hw, strlen(hw)), 0);
    snprintf(f, sizeof f, "%s/notes.txt", other);
    CHECK(wsm_open_on_windows(sup, f, now, err, sizeof err) != 0);
    unsetenv("WSM_SHARED_ROOT");
}

static void test_bridge_commands(void) {
    char sup[1000], log[1100];
    fresh_dir(sup, sizeof sup, "bridge-apps");
    snprintf(log, sizeof log, "%s/fallback.log", sup);
    setenv("WSM_TEST_APPS_LOG", log, 1);
    FILE *devnull = fopen("/dev/null", "w");
    // No agent running: ACTIVATE also opens the app directly; HIDE only waits in the spool.
    CHECK_INT(wsm_bridge_command(sup, "ACTIVATE com.apple.Safari", devnull), 0);
    CHECK_INT(wsm_bridge_command(sup, "HIDE com.apple.Safari", devnull), 0);
    size_t n;
    char *s = read_file(log, &n);
    CHECK_STR(s, "open -b com.apple.Safari\n");
    free(s);
    // Agent alive: no fallback.
    wsm_apps_agent_touch(sup);
    CHECK_INT(wsm_bridge_command(sup, "ACTIVATE com.apple.mail", devnull), 0);
    s = read_file(log, &n);
    CHECK_STR(s, "open -b com.apple.Safari\n");
    free(s);
    CHECK_INT(wsm_bridge_command(sup, "QUIT com.apple.dock", devnull), 1);
    CHECK_INT(wsm_bridge_command(sup, "QUIT com.apple.TextEdit", devnull), 0);
    CHECK_INT(wsm_bridge_command(sup, "ACTIVATE com.x;y", devnull), 1);
    CHECK_INT(wsm_bridge_command(sup, "APPS_SYNC", devnull), 0);
    cmd_log l = { "", 0 };
    CHECK_INT(wsm_appcmd_take(sup, wsm_now_ms(), on_cmd, &l), 5);
    CHECK_STR(l.log, "ACTIVATE com.apple.Safari;HIDE com.apple.Safari;ACTIVATE com.apple.mail;QUIT com.apple.TextEdit;SYNC;");
    // W: stored for WSM Companion.
    const char *doc = "{\"v\":1,\"windows\":[{\"title\":\"x\"}]}";
    char *b = wsm_b64_encode_alloc(doc, strlen(doc));
    char line[300];
    snprintf(line, sizeof line, "W %s", b);
    free(b);
    CHECK_INT(wsm_bridge_command(sup, line, devnull), 0);
    char p[1200];
    snprintf(p, sizeof p, "%s/host-windows.json", sup);
    s = read_file(p, &n);
    CHECK_STR(s, doc);
    free(s);
    CHECK_INT(wsm_bridge_command(sup, "W !!!!", devnull), 1);
    CHECK_INT(wsm_bridge_command(sup, "W WzFd", devnull), 1);            // "[1]": not an object
    fclose(devnull);
    unsetenv("WSM_TEST_APPS_LOG");
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: test_apps <tmp dir>\n"); return 2; }
    snprintf(g_tmp, sizeof g_tmp, "%s/apps", argv[1]);
    char cmd[1000];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", g_tmp);
    if (system(cmd) != 0) return 2;
    test_bundle();
    test_apps_json();
    test_menubar_json();
    test_emit();
    test_lines();
    test_badge();
    test_appcmd();
    test_hostwin();
    test_launch();
    test_bridge_commands();
    return test_summary("test_apps");
}
