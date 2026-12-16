// Unit tests: `wsmg ui`, guest side (common/wsm_ui.c): requests, the client's arguments, the spool between
// the ssh client and the Aqua agent, key combinations and the accessibility tree JSON. docs/agents.md.
//   test_ui <tmp dir>
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_motion.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_ui.h"
#include "../../src/wsm-guest-agent/common/wsm_apps.h"
#include <sys/wait.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static char g_tmp[900];

static void fresh_dir(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", g_tmp, name);
    char cmd[2100];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s'", out, out);
    if (system(cmd) != 0) { fprintf(stderr, "cannot make %s\n", out); exit(2); }
}
static int exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
static void set_mtime(const char *path, int64_t ms) {
    struct timeval tv[2];
    tv[0].tv_sec = tv[1].tv_sec = (time_t)(ms / 1000);
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(path, tv);
}
static int64_t now_ms(void) { return (int64_t)time(NULL) * 1000; }

static int args8(wsm_ui_req *r, int *st, int *om, char *of, const char *const *v) {
    int n = 0;
    while (n < 8 && v[n]) n++;
    char err[200];
    return wsm_ui_parse_args(n, v, r, st, om, of, 512, err, sizeof err);
}
static int args(wsm_ui_req *r, int *st, int *om, char *of, const char *a0, const char *a1, const char *a2, const char *a3,
                const char *a4, const char *a5) {
    const char *v[6] = {a0, a1, a2, a3, a4, a5};
    int n = 0;
    while (n < 6 && v[n]) n++;
    char err[200];
    return wsm_ui_parse_args(n, v, r, st, om, of, 512, err, sizeof err);
}

static void test_keys(void) {
    uint16_t k = 0;
    uint32_t f = 0;
    CHECK(wsm_key_parse("cmd+shift+t", &k, &f) == 0 && k == 17 && f == (WSM_MOD_CMD | WSM_MOD_SHIFT));
    CHECK(wsm_key_parse("Return", &k, &f) == 0 && k == 36 && f == 0);
    CHECK(wsm_key_parse("ctrl+opt+left", &k, &f) == 0 && k == 123 && f == (WSM_MOD_CTRL | WSM_MOD_OPT));
    CHECK(wsm_key_parse("f5", &k, &f) == 0 && k == 96);
    CHECK(wsm_key_parse("cmd+-", &k, &f) == 0 && k == 27 && f == WSM_MOD_CMD);
    CHECK(wsm_key_parse("command+option+escape", &k, &f) == 0 && k == 53 && f == (WSM_MOD_CMD | WSM_MOD_OPT));
    CHECK(wsm_key_parse("cmd", &k, &f) == -1);            // no key
    CHECK(wsm_key_parse("a+b", &k, &f) == -1);            // two keys
    CHECK(wsm_key_parse("cmd+cmd+a", &k, &f) == -1);
    CHECK(wsm_key_parse("cmd+", &k, &f) == -1);
    CHECK(wsm_key_parse("+", &k, &f) == -1);
    CHECK(wsm_key_parse("cmd++", &k, &f) == -1);
    CHECK(wsm_key_parse("hyper+a", &k, &f) == -1);
    CHECK(wsm_key_parse("", &k, &f) == -1);
    CHECK(wsm_key_parse(NULL, &k, &f) == -1);
}

static void test_requests(void) {
    CHECK(wsm_ui_target_valid("0") && wsm_ui_target_valid("0.12.3") && !wsm_ui_target_valid("") && !wsm_ui_target_valid("0.") &&
          !wsm_ui_target_valid(".1") && !wsm_ui_target_valid("1..2") && !wsm_ui_target_valid("a") && !wsm_ui_target_valid("123456"));
    wsm_ui_req r, b;
    wsm_ui_req_init(&r);
    snprintf(r.id, sizeof r.id, "%s", "123-45-6");
    r.op = WSM_UI_CLICK;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.Safari");
    snprintf(r.target, sizeof r.target, "%s", "0.2.5");
    r.dbl = 1;
    char *j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"123-45-6\",\"op\":\"click\",\"app\":\"com.apple.Safari\",\"target\":\"0.2.5\",\"double\":true}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.op == WSM_UI_CLICK && b.dbl && !b.right && !strcmp(b.target, "0.2.5") &&
          !strcmp(b.app, "com.apple.Safari"));
    wsm_ui_req_free(&b);
    free(j);
    // A click needs exactly one of target and x,y.
    r.has_xy = 1;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.target[0] = 0;
    r.x = 10.5;
    r.y = -3;
    j = wsm_ui_req_json(&r);
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.has_xy && b.x == 10.5 && b.y == -3);
    wsm_ui_req_free(&b);
    free(j);

    wsm_ui_req t;
    wsm_ui_req_init(&t);
    snprintf(t.id, sizeof t.id, "%s", "t1");
    t.op = WSM_UI_TYPE;
    t.text = strdup("h\xC3\xA9 \"quoted\"\n");
    j = wsm_ui_req_json(&t);
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.text && !strcmp(b.text, "h\xC3\xA9 \"quoted\"\n"));
    wsm_ui_req_free(&b);
    free(j);
    free(t.text);
    t.text = strdup("bad \xFF");
    CHECK(wsm_ui_req_json(&t) == NULL);
    wsm_ui_req_free(&t);

    const char *bad[] = {
        "{\"v\":2,\"id\":\"a\",\"op\":\"tree\"}",
        "{\"v\":1,\"id\":\"../x\",\"op\":\"tree\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"format-disk\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"tree\",\"depth\":99}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"tree\",\"app\":\"bad bundle\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"key\",\"keys\":\"cmd+nothing\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"type\",\"text\":\"\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"click\",\"x\":1}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"click\",\"target\":\"0;1\"}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"screenshot\",\"max_px\":10}",
        "{\"v\":1,\"id\":\"a\",\"op\":\"click\",\"x\":1,\"y\":2,\"right\":\"yes\"}",
        "[1]", "nope",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int rc = wsm_ui_req_parse(bad[i], strlen(bad[i]), &b);
        if (rc != -1) fprintf(stderr, "accepted: %s\n", bad[i]);
        CHECK(rc == -1);
    }
    const char *ok = "{\"v\":1,\"id\":\"a\",\"op\":\"screenshot\"}";
    CHECK(wsm_ui_req_parse(ok, strlen(ok), &b) == 0 && b.max_px == 1568 && b.app[0] == 0);
}

static void test_args(void) {
    wsm_ui_req r;
    int st, om;
    char of[512];
    CHECK(args(&r, &st, &om, of, "tree", "--app", "com.apple.TextEdit", "--depth", "3", NULL) == 0 && r.op == WSM_UI_TREE && r.depth == 3 &&
          r.max_nodes == 400 && !strcmp(r.app, "com.apple.TextEdit"));
    CHECK(args(&r, &st, &om, of, "tree", "--depth", "31", NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "click", "--id", "0.2", "--double", NULL, NULL) == 0 && r.dbl && !strcmp(r.target, "0.2"));
    CHECK(args(&r, &st, &om, of, "click", "--at", "100.5,20", "--right", NULL, NULL) == 0 && r.has_xy && r.x == 100.5 && r.y == 20 && r.right);
    CHECK(args(&r, &st, &om, of, "click", NULL, NULL, NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "click", "--id", "1", "--at", "1,2", NULL) == -1);
    CHECK(args(&r, &st, &om, of, "click", "--at", "1;2", NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "type", "hello world", NULL, NULL, NULL, NULL) == 0 && r.text && !strcmp(r.text, "hello world") && !st);
    wsm_ui_req_free(&r);
    CHECK(args(&r, &st, &om, of, "type", "--stdin", NULL, NULL, NULL, NULL) == 0 && st && !r.text);
    CHECK(args(&r, &st, &om, of, "type", "--stdin", "x", NULL, NULL, NULL) == -1);
    wsm_ui_req_free(&r);
    CHECK(args(&r, &st, &om, of, "type", NULL, NULL, NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "key", "cmd+s", NULL, NULL, NULL, NULL) == 0 && !strcmp(r.keys, "cmd+s"));
    CHECK(args(&r, &st, &om, of, "key", "cmd+zz", NULL, NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "screenshot", "--base64", "--max", "800", NULL, NULL) == 0 && om == 1 && r.max_px == 800);
    CHECK(args(&r, &st, &om, of, "screenshot", "--out", "/tmp/x.png", NULL, NULL, NULL) == 0 && om == 2 && !strcmp(of, "/tmp/x.png"));
    CHECK(args(&r, &st, &om, of, "screenshot", "--max", "100", NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "screenshot", "--depth", "3", NULL, NULL, NULL) == -1);   // not a screenshot flag
    CHECK(args(&r, &st, &om, of, "tree", "--app", "x;y", NULL, NULL, NULL) == -1);
    CHECK(args(&r, &st, &om, of, "dance", NULL, NULL, NULL, NULL, NULL) == -1);
}

static void test_spool(void) {
    char sup[1000];
    fresh_dir(sup, sizeof sup, "ui-spool");
    const int64_t now = now_ms();
    wsm_ui_req r, got;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_KEY;
    snprintf(r.keys, sizeof r.keys, "%s", "cmd+s");
    CHECK(wsm_ui_put(sup, &r) == -1);   // no id
    snprintf(r.id, sizeof r.id, "%s", "b-2");
    CHECK(wsm_ui_put(sup, &r) == 0);
    snprintf(r.id, sizeof r.id, "%s", "a-1");
    CHECK(wsm_ui_put(sup, &r) == 0);
    char p[1300];
    snprintf(p, sizeof p, "%s/ui/b-2.req", sup);
    set_mtime(p, now - 2000);   // b-2 was written first
    CHECK(wsm_ui_take(sup, now, &got) == 1 && !strcmp(got.id, "b-2") && got.op == WSM_UI_KEY && !exists(p));
    wsm_ui_req_free(&got);
    CHECK(wsm_ui_take(sup, now, &got) == 1 && !strcmp(got.id, "a-1"));
    wsm_ui_req_free(&got);
    CHECK(wsm_ui_take(sup, now, &got) == 0);

    // Stale, invalid, and misnamed requests are removed unanswered.
    snprintf(r.id, sizeof r.id, "%s", "old");
    CHECK(wsm_ui_put(sup, &r) == 0);
    snprintf(p, sizeof p, "%s/ui/old.req", sup);
    set_mtime(p, now - WSM_UI_TTL_MS - 5000);
    char q[1300];
    snprintf(q, sizeof q, "%s/ui/junk.req", sup);
    FILE *f = fopen(q, "w");
    if (f) { fputs("{\"v\":1}", f); fclose(f); }
    char m[1300];
    snprintf(m, sizeof m, "%s/ui/other.req", sup);
    f = fopen(m, "w");
    if (f) { fputs("{\"v\":1,\"id\":\"victim\",\"op\":\"key\",\"keys\":\"return\"}", f); fclose(f); }
    CHECK(wsm_ui_take(sup, now, &got) == 0 && !exists(p) && !exists(q) && !exists(m));

    // Answers.
    char *out = NULL;
    size_t len = 0;
    CHECK(wsm_ui_poll(sup, "a-1", &out, &len) == 0 && !out);
    CHECK(wsm_ui_respond(sup, "a-1", "{\"ok\":true}", 11) == 0);
    CHECK(wsm_ui_poll(sup, "a-1", &out, &len) == 1 && out && !strcmp(out, "{\"ok\":true}") && len == 11);
    free(out);
    CHECK(wsm_ui_poll(sup, "a-1", &out, &len) == 0);   // taken
    CHECK(wsm_ui_respond_error(sup, "e", WSM_UI_EXIT_NOTFOUND, "no \"such\" element") == 0);
    CHECK(wsm_ui_poll(sup, "e", &out, &len) == 1);
    char err[80];
    wj *v = out ? wj_parse(out, len, err, sizeof err) : NULL;
    CHECK(v && wj_get(v, "ok") && wj_get(v, "ok")->t == WJ_BOOL && !wj_get(v, "ok")->b && wj_get(v, "code")->n == 3 &&
          !strcmp(wj_str(wj_get(v, "error")), "no \"such\" element"));
    wj_free(v);
    free(out);
    CHECK(wsm_ui_respond(sup, "../escape", "{}", 2) == -1);
    CHECK(wsm_ui_poll(sup, "../escape", &out, &len) == -1);

    // fps: "counting has started", for a client that scrolls meanwhile; the answer takes the mark away.
    CHECK(!wsm_ui_started(sup, "f-1"));
    CHECK(wsm_ui_mark_started(sup, "f-1") == 0 && wsm_ui_started(sup, "f-1"));
    CHECK(wsm_ui_mark_started(sup, "../escape") == -1 && !wsm_ui_started(sup, "../escape"));
    CHECK(wsm_ui_respond(sup, "f-1", "{}", 2) == 0 && wsm_ui_poll(sup, "f-1", &out, &len) == 1 && !wsm_ui_started(sup, "f-1"));
    free(out);
    CHECK(wsm_ui_mark_started(sup, "f-2") == 0);
    wsm_ui_cancel(sup, "f-2");
    CHECK(!wsm_ui_started(sup, "f-2"));

    // Cancel and prune.
    snprintf(r.id, sizeof r.id, "%s", "c");
    CHECK(wsm_ui_put(sup, &r) == 0);
    CHECK(wsm_ui_respond(sup, "c", "{}", 2) == 0);
    wsm_ui_cancel(sup, "c");
    snprintf(p, sizeof p, "%s/ui/c.req", sup);
    CHECK(!exists(p));
    char png[1300];
    CHECK(wsm_ui_png_path(png, sizeof png, sup, "s1") == 0);
    f = fopen(png, "w");
    if (f) { fputs("png", f); fclose(f); }
    CHECK(wsm_ui_prune(sup, now, 60000) == 0 && exists(png));
    set_mtime(png, now - 120000);
    CHECK(wsm_ui_prune(sup, now, 60000) == 1 && !exists(png));
    CHECK(wsm_ui_png_path(png, sizeof png, sup, "a/b") == -1);
}

static void test_tree(void) {
    wsm_ui_node leaf[3];
    memset(leaf, 0, sizeof leaf);
    for (int i = 0; i < 3; i++) { leaf[i].index = i; leaf[i].enabled = 1; leaf[i].role = "AXButton"; }
    leaf[0].title = "OK";
    leaf[0].has_frame = 1;
    leaf[0].x = 10; leaf[0].y = 20; leaf[0].w = 80.4; leaf[0].h = 24;
    leaf[0].n = 5;   // counted, not looked into
    leaf[1].enabled = 0;
    leaf[1].desc = "close \"x\"";
    char longv[700];
    memset(longv, 'v', sizeof longv);
    longv[sizeof longv - 1] = 0;
    leaf[2].value = longv;
    leaf[2].index = 7;   // ids follow the real AX index even when nodes before it were skipped
    wsm_ui_node win;
    memset(&win, 0, sizeof win);
    win.index = 1;
    win.role = "AXWindow";
    win.title = "Untitled";
    win.enabled = 1;
    win.focused = 1;
    win.n = 3;
    win.kids = leaf;

    char *j = wsm_ui_tree_json("com.apple.TextEdit", 42, &win, 1, 12, 400);
    char err[80];
    wj *v = j ? wj_parse(j, strlen(j), err, sizeof err) : NULL;
    CHECK(v != NULL);
    if (v) {
        CHECK(!strcmp(wj_str(wj_get(v, "app")), "com.apple.TextEdit") && wj_get(v, "pid")->n == 42 && wj_get(v, "nodes")->n == 4 &&
              wj_get(v, "truncated")->b);
        const wj *tree = wj_get(v, "tree");
        CHECK(tree && tree->t == WJ_ARR && tree->count == 1);
        const wj *w = tree && tree->count ? tree->items[0] : NULL;
        CHECK(w && !strcmp(wj_str(wj_get(w, "id")), "1") && wj_get(w, "focused") && !wj_get(w, "enabled"));
        const wj *kids = w ? wj_get(w, "children") : NULL;
        CHECK(kids && kids->count == 3);
        if (kids && kids->count == 3) {
            CHECK(!strcmp(wj_str(wj_get(kids->items[0], "id")), "1.0") && !strcmp(wj_str(wj_get(kids->items[0], "title")), "OK"));
            const wj *fr = wj_get(kids->items[0], "frame");
            CHECK(fr && fr->count == 4 && fr->items[2]->n == 80);
            CHECK(wj_get(kids->items[0], "more") && wj_get(kids->items[0], "more")->n == 5 && !wj_get(kids->items[0], "children"));
            CHECK(wj_get(kids->items[1], "enabled") && !wj_get(kids->items[1], "enabled")->b);
            CHECK(!strcmp(wj_str(wj_get(kids->items[1], "desc")), "close \"x\""));
            CHECK(!strcmp(wj_str(wj_get(kids->items[2], "id")), "1.7") && strlen(wj_str(wj_get(kids->items[2], "value"))) == 300);
        }
    }
    wj_free(v);
    free(j);

    // Limits: depth 1 shows the window and says how much more there is; max_nodes 2 stops after one button.
    j = wsm_ui_tree_json("x", 1, &win, 1, 1, 400);
    v = j ? wj_parse(j, strlen(j), err, sizeof err) : NULL;
    CHECK(v && wj_get(v, "truncated")->b && wj_get(v, "nodes")->n == 1 && wj_get(wj_get(v, "tree")->items[0], "more")->n == 3);
    wj_free(v);
    free(j);
    j = wsm_ui_tree_json("x", 1, &win, 1, 12, 2);
    v = j ? wj_parse(j, strlen(j), err, sizeof err) : NULL;
    CHECK(v && wj_get(v, "truncated")->b && wj_get(v, "nodes")->n == 2);
    wj_free(v);
    free(j);
    j = wsm_ui_tree_json("x", 1, NULL, 0, 12, 400);
    CHECK_STR(j, "{\"app\":\"x\",\"pid\":1,\"nodes\":0,\"truncated\":false,\"tree\":[]}");
    free(j);
}

// windows, drag, --window and --keycodes (wsm_sim's requests).
static void test_sim_ops(void) {
    wsm_ui_req r, b;
    wsm_ui_req_init(&r);
    snprintf(r.id, sizeof r.id, "%s", "w1");
    r.op = WSM_UI_WINDOWS;
    CHECK(wsm_ui_req_json(&r) == NULL);   // windows needs an app
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    char *j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"w1\",\"op\":\"windows\",\"app\":\"com.apple.iphonesimulator\"}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.op == WSM_UI_WINDOWS);
    free(j);
    r.window = 7;   // windows raises nothing
    CHECK(wsm_ui_req_json(&r) == NULL);

    wsm_ui_req_init(&r);
    snprintf(r.id, sizeof r.id, "%s", "d1");
    r.op = WSM_UI_DRAG;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    CHECK(wsm_ui_req_json(&r) == NULL);   // no points
    r.npath = 2;
    r.path[0][0] = 100; r.path[0][1] = 700.5;
    r.path[1][0] = 100; r.path[1][1] = 300;
    r.ms = 250;
    r.window = 4242;
    j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"d1\",\"op\":\"drag\",\"app\":\"com.apple.iphonesimulator\",\"path\":[[100,700.5],[100,300]],\"ms\":250,\"window\":4242}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.op == WSM_UI_DRAG && b.npath == 2 && b.path[0][1] == 700.5 &&
          b.path[1][1] == 300 && b.ms == 250 && b.window == 4242);
    free(j);
    r.ms = WSM_UI_MAX_DRAG_MS + 1;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.ms = 0;
    r.path[1][0] = 1e9;   // off any screen
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.path[1][0] = 100;
    r.app[0] = 0;          // a window without its app
    CHECK(wsm_ui_req_json(&r) == NULL);

    // Parsed documents: shapes the agent must refuse.
    const char *bad[] = {
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[]}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1]]}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,\"2\"]]}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2]],\"ms\":-1}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2],[1,2]]}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"click\",\"x\":1,\"y\":2,\"path\":[[1,2]]}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"key\",\"keys\":\"return\",\"window\":3}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"key\",\"keys\":\"return\",\"app\":\"a.b\",\"window\":1.5}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"key\",\"keys\":\"return\",\"keycodes\":true}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"screenshot\",\"app\":\"a.b\",\"window\":3}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(wsm_ui_req_parse(bad[i], strlen(bad[i]), &b) == -1);
    const char *good = "{\"v\":1,\"id\":\"x\",\"op\":\"type\",\"app\":\"a.b\",\"window\":4294967295,\"keycodes\":true,\"text\":\"Hi!\"}";
    CHECK(wsm_ui_req_parse(good, strlen(good), &b) == 0 && b.keycodes && b.window == 4294967295L && !strcmp(b.text, "Hi!"));
    wsm_ui_req_free(&b);

    // The client's arguments.
    int st, om;
    char of[512];
    const char *a1[] = {"drag", "--app", "com.apple.iphonesimulator", "--at", "10,20", "--at", "10,80", NULL};
    CHECK(args8(&r, &st, &om, of, a1) == 0 && r.op == WSM_UI_DRAG && r.npath == 2 && r.path[1][1] == 80 && r.ms == 0);
    const char *a2[] = {"drag", "--at", "5,5", "--ms", "300", NULL};
    CHECK(args8(&r, &st, &om, of, a2) == 0 && r.npath == 1 && r.ms == 300);
    const char *a3[] = {"drag", "--ms", "300", NULL};
    CHECK(args8(&r, &st, &om, of, a3) == -1);   // no point
    const char *a4[] = {"drag", "--at", "5,5", "--ms", "10001", NULL};
    CHECK(args8(&r, &st, &om, of, a4) == -1);
    const char *a5[] = {"drag", "--at", "5,5", "--window", "12", NULL};
    CHECK(args8(&r, &st, &om, of, a5) == -1);   // --window needs --app
    const char *a6[] = {"key", "--app", "com.apple.iphonesimulator", "--window", "12", "cmd+shift+h", NULL};
    CHECK(args8(&r, &st, &om, of, a6) == 0 && r.window == 12 && !strcmp(r.keys, "cmd+shift+h"));
    const char *a7[] = {"type", "--app", "a.b", "--keycodes", "--window", "9", "hello", NULL};
    CHECK(args8(&r, &st, &om, of, a7) == 0 && r.keycodes && r.window == 9 && !strcmp(r.text, "hello"));
    wsm_ui_req_free(&r);
    const char *a8[] = {"click", "--app", "a.b", "--keycodes", "--at", "1,1", NULL};
    CHECK(args8(&r, &st, &om, of, a8) == -1);   // --keycodes is for type
    const char *a9[] = {"windows", NULL};
    CHECK(args8(&r, &st, &om, of, a9) == -1);
    const char *a10[] = {"windows", "--app", "com.apple.iphonesimulator", NULL};
    CHECK(args8(&r, &st, &om, of, a10) == 0 && r.op == WSM_UI_WINDOWS);
    const char *a11[] = {"screenshot", "--app", "a.b", "--window", "3", NULL};
    CHECK(args8(&r, &st, &om, of, a11) == -1);
    const char *a12[] = {"drag", "--at", "1,1", "--at", "2,2", "--at", "3,3", "--at", NULL};
    CHECK(args8(&r, &st, &om, of, a12) == -1);   // a dangling --at
}

static int argsn(wsm_ui_req *r, const char *const *v) {   // up to 16 words, NULL-terminated
    int n = 0, st, om;
    char of[512], err[200];
    while (n < 16 && v[n]) n++;
    return wsm_ui_parse_args(n, v, r, &st, &om, of, sizeof of, err, sizeof err);
}

// hz, ease and retry on drag; move; fps.
static void test_motion_ops(void) {
    wsm_ui_req r, b;
    wsm_ui_req_init(&r);
    CHECK(r.ease == -1 && r.hz == 0 && !r.retry);
    snprintf(r.id, sizeof r.id, "%s", "g1");
    r.op = WSM_UI_DRAG;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    r.window = 77;
    r.npath = 2;
    r.path[0][0] = 10.25; r.path[0][1] = 700;
    r.path[1][0] = 10.25; r.path[1][1] = 300;
    r.ms = 250;
    r.hz = 120;
    r.ease = WSM_EASE_FLING;
    char *j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"g1\",\"op\":\"drag\",\"app\":\"com.apple.iphonesimulator\",\"path\":[[10.25,700],[10.25,300]],"
                 "\"ms\":250,\"hz\":120,\"ease\":\"fling\",\"window\":77}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.hz == 120 && b.ease == WSM_EASE_FLING && !b.retry && b.path[0][0] == 10.25);
    free(j);
    r.hz = WSM_MOTION_HZ_DISPLAY;
    j = wsm_ui_req_json(&r);
    CHECK(j && strstr(j, "\"hz\":-1") && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.hz == WSM_MOTION_HZ_DISPLAY);
    free(j);
    r.hz = 9;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.hz = 481;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.hz = 0;
    r.ease = WSM_EASE_N;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.ease = -1;
    r.retry = 1;                 // retry is for a tap
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.npath = 1;
    r.ms = 100;
    j = wsm_ui_req_json(&r);
    CHECK(j && strstr(j, "\"retry\":true") && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.retry && b.npath == 1);
    free(j);
    r.window = 0;                // ... in a window
    CHECK(wsm_ui_req_json(&r) == NULL);

    // move
    wsm_ui_req_init(&r);
    snprintf(r.id, sizeof r.id, "%s", "m1");
    r.op = WSM_UI_MOVE;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    r.window = 5;
    CHECK(wsm_ui_req_json(&r) == NULL);   // no place
    r.has_xy = 1;
    r.x = 340;
    r.y = 25;
    j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"m1\",\"op\":\"move\",\"app\":\"com.apple.iphonesimulator\",\"x\":340,\"y\":25,\"window\":5}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.op == WSM_UI_MOVE && b.x == 340 && b.y == 25 && b.window == 5);
    free(j);
    r.window = 0;
    CHECK(wsm_ui_req_json(&r) == NULL);

    // fps
    wsm_ui_req_init(&r);
    snprintf(r.id, sizeof r.id, "%s", "f1");
    r.op = WSM_UI_FPS;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    r.window = 5;
    r.ms = 5000;
    j = wsm_ui_req_json(&r);
    CHECK_STR(j, "{\"v\":1,\"id\":\"f1\",\"op\":\"fps\",\"app\":\"com.apple.iphonesimulator\",\"ms\":5000,\"window\":5}");
    CHECK(j && wsm_ui_req_parse(j, strlen(j), &b) == 0 && b.op == WSM_UI_FPS && b.ms == 5000);
    free(j);
    r.ms = WSM_UI_FPS_MAX_MS + 1;
    CHECK(wsm_ui_req_json(&r) == NULL);
    r.ms = 499;
    CHECK(wsm_ui_req_json(&r) == NULL);

    const char *bad[] = {
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2]],\"ease\":\"bounce\"}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2]],\"ease\":3}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2]],\"hz\":1000}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"drag\",\"path\":[[1,2]],\"retry\":true}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"click\",\"x\":1,\"y\":2,\"hz\":120}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"click\",\"x\":1,\"y\":2,\"ease\":\"linear\"}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"move\",\"x\":1,\"y\":2,\"window\":3}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"move\",\"app\":\"a.b\",\"x\":1,\"window\":3}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"fps\",\"app\":\"a.b\",\"window\":3}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"fps\",\"app\":\"a.b\",\"ms\":1000}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"windows\",\"app\":\"a.b\",\"x\":1,\"y\":2}",
        "{\"v\":1,\"id\":\"x\",\"op\":\"key\",\"keys\":\"return\",\"ms\":5}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int rc = wsm_ui_req_parse(bad[i], strlen(bad[i]), &b);
        CHECK(rc == -1);
        if (rc != -1) fprintf(stderr, "  accepted: %s\n", bad[i]);
    }

    // arguments
    const char *a1[] = {"drag", "--app", "a.b", "--window", "3", "--at", "1,2", "--at", "1,9", "--hz", "240", "--ease", "in-out", NULL};
    CHECK(argsn(&r, a1) == 0 && r.hz == 240 && r.ease == WSM_EASE_INOUT && r.npath == 2);
    const char *a2[] = {"drag", "--at", "1,2", "--hz", "display", NULL};
    CHECK(argsn(&r, a2) == 0 && r.hz == WSM_MOTION_HZ_DISPLAY);
    const char *a3[] = {"drag", "--at", "1,2", "--hz", "0", NULL};
    CHECK(argsn(&r, a3) == -1);
    const char *a4[] = {"drag", "--at", "1,2", "--hz", "120x", NULL};
    CHECK(argsn(&r, a4) == -1);
    const char *a5[] = {"drag", "--at", "1,2", "--ease", "bounce", NULL};
    CHECK(argsn(&r, a5) == -1);
    const char *a6[] = {"drag", "--app", "a.b", "--window", "3", "--at", "1,2", "--retry", NULL};
    CHECK(argsn(&r, a6) == 0 && r.retry);
    const char *a7[] = {"drag", "--app", "a.b", "--window", "3", "--at", "1,2", "--at", "3,4", "--retry", NULL};
    CHECK(argsn(&r, a7) == -1);
    const char *a8[] = {"drag", "--at", "1,2", "--retry", NULL};
    CHECK(argsn(&r, a8) == -1);
    const char *a9[] = {"click", "--at", "1,2", "--hz", "120", NULL};
    CHECK(argsn(&r, a9) == -1);
    const char *m1[] = {"move", "--app", "a.b", "--window", "3", "--to", "340,25", NULL};
    CHECK(argsn(&r, m1) == 0 && r.op == WSM_UI_MOVE && r.x == 340 && r.y == 25 && r.has_xy);
    const char *m2[] = {"move", "--app", "a.b", "--to", "340,25", NULL};
    CHECK(argsn(&r, m2) == -1);
    const char *m3[] = {"move", "--app", "a.b", "--window", "3", "--at", "340,25", NULL};
    CHECK(argsn(&r, m3) == -1);
    const char *f1[] = {"fps", "--app", "a.b", "--window", "3", NULL};
    CHECK(argsn(&r, f1) == 0 && r.op == WSM_UI_FPS && r.ms == 5000);
    const char *f2[] = {"fps", "--app", "a.b", "--window", "3", "--ms", "2000", NULL};
    CHECK(argsn(&r, f2) == 0 && r.ms == 2000);
    const char *f3[] = {"fps", "--app", "a.b", "--window", "3", "--ms", "26000", NULL};
    CHECK(argsn(&r, f3) == -1);
    const char *f4[] = {"fps", "--app", "a.b", NULL};
    CHECK(argsn(&r, f4) == -1);
    const char *f5[] = {"fps", "--app", "a.b", "--window", "3", "--ms", "25000", NULL};   // past a drag's 10000
    CHECK(argsn(&r, f5) == 0 && r.ms == 25000);
    const char *f6[] = {"fps", "--app", "a.b", "--window", "3", "--ms", "499", NULL};
    CHECK(argsn(&r, f6) == -1);
    const char *a10[] = {"drag", "--at", "1,2", "--hz", "4294967416", NULL};   // 120 after a cast to int
    CHECK(argsn(&r, a10) == -1);
    const char *a11[] = {"drag", "--at", "1,2", "--ms", "10001", NULL};
    CHECK(argsn(&r, a11) == -1);
    const char *c1[] = {"fps", "--app", "a.b", "--window", "3", "--capture", "sck", NULL};
    CHECK(argsn(&r, c1) == 0 && r.capture == WSM_CAPTURE_SCK);
    const char *c2[] = {"fps", "--app", "a.b", "--window", "3", "--capture", "window-poll", NULL};
    CHECK(argsn(&r, c2) == 0 && r.capture == WSM_CAPTURE_POLL);
    const char *c3[] = {"fps", "--app", "a.b", "--window", "3", "--capture", "x", NULL};
    CHECK(argsn(&r, c3) == -1);
    const char *c4[] = {"drag", "--at", "1,2", "--capture", "sck", NULL};
    CHECK(argsn(&r, c4) == -1);
    {
        wsm_ui_req q, back;
        wsm_ui_req_init(&q);
        snprintf(q.id, sizeof q.id, "%s", "c9");
        q.op = WSM_UI_FPS;
        snprintf(q.app, sizeof q.app, "%s", "a.b");
        q.window = 5;
        q.ms = 3000;
        q.capture = WSM_CAPTURE_DISPLAY;
        char *j = wsm_ui_req_json(&q);
        CHECK(j && strstr(j, "\"capture\":\"display-stream\"") && wsm_ui_req_parse(j, strlen(j), &back) == 0 &&
              back.capture == WSM_CAPTURE_DISPLAY && back.ms == 3000);
        if (j) wsm_ui_req_free(&back);
        free(j);
        q.capture = WSM_CAPTURE_AUTO;
        j = wsm_ui_req_json(&q);
        CHECK(j && !strstr(j, "capture"));
        free(j);
        q.op = WSM_UI_MOVE;
        q.capture = WSM_CAPTURE_SCK;
        q.has_xy = 1;
        CHECK(wsm_ui_req_json(&q) == NULL);   // capture is for fps only
        const char *bad = "{\"v\":1,\"id\":\"c8\",\"op\":\"fps\",\"app\":\"a.b\",\"window\":5,\"ms\":3000,\"capture\":\"vnc\"}";
        CHECK(wsm_ui_req_parse(bad, strlen(bad), &back) != 0);
    }
    CHECK_STR(wsm_capture_name(WSM_CAPTURE_POLL), "window-poll");
    CHECK(wsm_capture_name(WSM_CAPTURE_N) == NULL);
    CHECK_STR(wsm_ui_op_name(WSM_UI_MOVE), "move");
    CHECK_INT(wsm_ui_op_from_name("fps"), WSM_UI_FPS);
}

// drag --for/--bounce/--pause: strokes repeated in one request.
static void test_repeat_strokes(void) {
    wsm_ui_req r;
    const char *a1[] = {"drag", "--at", "1,2", "--at", "1,200", "--ms", "250", "--for", "5000", "--bounce", "--pause", "80", NULL};
    CHECK(argsn(&r, a1) == 0 && r.for_ms == 5000 && r.bounce == 1 && r.pause_ms == 80);
    {
        wsm_ui_req back;
        snprintf(r.id, sizeof r.id, "%s", "s1");
        char *j = wsm_ui_req_json(&r);
        CHECK(j && strstr(j, "\"for_ms\":5000") && strstr(j, "\"bounce\":true") && strstr(j, "\"pause_ms\":80"));
        CHECK(j && wsm_ui_req_parse(j, strlen(j), &back) == 0 && back.for_ms == 5000 && back.bounce && back.pause_ms == 80);
        if (j) wsm_ui_req_free(&back);
        free(j);
        r.npath = 1;   // one point (a tap) can't repeat
        CHECK(wsm_ui_req_json(&r) == NULL);
        r.npath = 2;
        r.for_ms = 0;  // bounce and pause need for
        CHECK(wsm_ui_req_json(&r) == NULL);
        r.op = WSM_UI_FPS;
        r.for_ms = 100;
        CHECK(wsm_ui_req_json(&r) == NULL);
    }
    const char *a2[] = {"drag", "--at", "1,2", "--ms", "250", "--for", "5000", NULL};
    CHECK(argsn(&r, a2) == -1);   // one point
    const char *a3[] = {"drag", "--at", "1,2", "--at", "3,4", "--bounce", NULL};
    CHECK(argsn(&r, a3) == -1);   // bounce without for
    const char *a4[] = {"drag", "--at", "1,2", "--at", "3,4", "--ms", "250", "--for", "10001", NULL};
    CHECK(argsn(&r, a4) == -1);
    const char *a5[] = {"drag", "--at", "1,2", "--at", "3,4", "--ms", "250", "--for", "900", "--pause", "2001", NULL};
    CHECK(argsn(&r, a5) == -1);
    const char *a6[] = {"fps", "--app", "a.b", "--window", "3", "--for", "900", NULL};
    CHECK(argsn(&r, a6) == -1);
    const char *a7[] = {"drag", "--at", "1,2", "--at", "3,4", "--for", "900", NULL};
    CHECK(argsn(&r, a7) == -1);   // a stroke needs a length
    const char *bad = "{\"v\":1,\"id\":\"s2\",\"op\":\"drag\",\"path\":[[1,2],[3,4]],\"ms\":200,\"for_ms\":-5}";
    wsm_ui_req back;
    CHECK(wsm_ui_req_parse(bad, strlen(bad), &back) != 0);
}

static void test_proc(void) {
    wsm_ui_proc p;
    memset(&p, 0, sizeof p);
    p.pid = 812; p.ppid = 1; p.uid = 501;
    snprintf(p.label, sizeof p.label, "%s", "com.wsm.apps");
    p.gui_domain = 1; p.audit_ok = 1; p.asid = 100006;
    p.aflags = WSM_AU_GRAPHIC_ACCESS | WSM_AU_CONSOLE_ACCESS;
    p.cg_session = 1; p.on_console = 1; p.login_done = 1; p.screen_capture = 1;
    CHECK(wsm_ui_proc_gui(&p) == 1);
    char t[600];
    wsm_ui_proc_text(&p, t, sizeof t);
    CHECK(strstr(t, "pid 812") && strstr(t, "com.wsm.apps in gui/501") && strstr(t, "window server: yes") &&
          strstr(t, "remote: no") && strstr(t, "Screen Recording: allowed"));
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_ui_proc_json(&p, &b);
    CHECK(b.p && strstr(b.p, "\"launchd_job\":\"com.wsm.apps\"") && strstr(b.p, "\"gui_domain\":true") &&
          strstr(b.p, "\"can_capture\":true") && strstr(b.p, "\"audit_session\":100006"));
    {   // the whole thing is valid JSON
        char doc[1200];
        snprintf(doc, sizeof doc, "{\"x\":1%s}", b.p ? b.p : "");
        char err[80];
        wj *v = wj_parse(doc, strlen(doc), err, sizeof err);
        CHECK(v != NULL);
        wj_free(v);
    }
    wsm_buf_free(&b);
    // an ssh session: no window server access, no CG session
    p.aflags = WSM_AU_TTY | WSM_AU_REMOTE;
    p.cg_session = 0;
    p.label[0] = 0;
    p.gui_domain = -1;
    CHECK(wsm_ui_proc_gui(&p) == 0);
    wsm_ui_proc_text(&p, t, sizeof t);
    CHECK(strstr(t, "not a launchd job") && strstr(t, "window server: no") && strstr(t, "GUI session: none"));
    // one sign of a GUI session is enough to try: window server access without a CG session, or the other way round
    p.aflags = WSM_AU_GRAPHIC_ACCESS;
    CHECK(wsm_ui_proc_gui(&p) == 1);
    p.aflags = 0;
    p.cg_session = 1;
    CHECK(wsm_ui_proc_gui(&p) == 1);
    p.audit_ok = 0;
    p.cg_session = 0;
    CHECK(wsm_ui_proc_gui(&p) == 0);   // nothing known and no CG session
    p.cg_session = 1;
    CHECK(wsm_ui_proc_gui(&p) == 1);
    snprintf(p.label, sizeof p.label, "%s", "com.wsm.apps");
    p.gui_domain = 0;
    wsm_ui_proc_text(&p, t, sizeof t);
    CHECK(strstr(t, "NOT the one in gui/501") != NULL);
    // launchctl print
    CHECK_INT(wsm_ui_launchctl_pid("com.wsm.apps = {\n\tactive count = 1\n\tpath = /x\n\tstate = running\n\tpid = 812\n\tlast exit code = 0\n}"), 812);
    CHECK_INT(wsm_ui_launchctl_pid("gui/501/com.wsm.apps = {\n\tstate = not running\n\tppid = 1\n}"), 0);
    CHECK_INT(wsm_ui_launchctl_pid(NULL), 0);
    CHECK_INT(wsm_ui_launchctl_pid("pid = 77"), 77);
    CHECK_INT(wsm_ui_launchctl_pid("\tpid = x\n"), 0);
}

static void test_char_keys(void) {
    uint16_t k = 0;
    uint32_t f = 0;
    CHECK(wsm_char_key('a', &k, &f) == 0 && k == 0 && f == 0);
    CHECK(wsm_char_key('A', &k, &f) == 0 && k == 0 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key('z', &k, &f) == 0 && k == 6 && f == 0);
    CHECK(wsm_char_key('5', &k, &f) == 0 && k == 23 && f == 0);
    CHECK(wsm_char_key('%', &k, &f) == 0 && k == 23 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key('@', &k, &f) == 0 && k == 19 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key(' ', &k, &f) == 0 && k == 49 && f == 0);
    CHECK(wsm_char_key('\n', &k, &f) == 0 && k == 36);
    CHECK(wsm_char_key('\t', &k, &f) == 0 && k == 48);
    CHECK(wsm_char_key('\\', &k, &f) == 0 && k == 42 && f == 0);
    CHECK(wsm_char_key('|', &k, &f) == 0 && k == 42 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key('"', &k, &f) == 0 && k == 39 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key('~', &k, &f) == 0 && k == 50 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key('?', &k, &f) == 0 && k == 44 && f == WSM_MOD_SHIFT);
    CHECK(wsm_char_key(0, &k, &f) == -1);
    CHECK(wsm_char_key(0x7f, &k, &f) == -1);
    CHECK(wsm_char_key(0xE9, &k, &f) == -1);   // é: sent as text
    // Every printable ASCII character has a key.
    int all = 1;
    for (unsigned c = 0x20; c < 0x7f; c++) if (wsm_char_key(c, &k, &f)) all = 0;
    CHECK(all);
}

// wsm_ui_call: no agent, an agent that answers, an agent that doesn't.
static void test_call(void) {
    char sup[1000];
    fresh_dir(sup, sizeof sup, "ui-call");
    wsm_ui_req r;
    wsm_ui_req_init(&r);
    r.op = WSM_UI_WINDOWS;
    snprintf(r.app, sizeof r.app, "%s", "com.apple.iphonesimulator");
    char *out = NULL, err[200];
    size_t len = 0;
    CHECK(wsm_ui_call(sup, &r, 500, &out, &len, err, sizeof err) == WSM_UI_EXIT_NOAGENT && !out && strstr(err, "not running"));
    CHECK(wsm_apps_agent_touch(sup) == 0);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {   // the agent: takes one request and answers it
        for (int i = 0; i < 100; i++) {
            wsm_ui_req got;
            if (wsm_ui_take(sup, now_ms(), &got) == 1) {
                int ok = got.op == WSM_UI_WINDOWS;
                wsm_ui_respond(sup, got.id, ok ? "{\"ok\":true,\"windows\":[]}" : "{\"ok\":false}", ok ? 25 : 12);
                wsm_ui_req_free(&got);
                _exit(0);
            }
            usleep(20000);
        }
        _exit(1);
    }
    CHECK(wsm_ui_call(sup, &r, 5000, &out, &len, err, sizeof err) == 0 && out && !strcmp(out, "{\"ok\":true,\"windows\":[]}"));
    CHECK(r.id[0] != 0);
    free(out);
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    char id1[65];
    snprintf(id1, sizeof id1, "%s", r.id);
    CHECK(wsm_ui_call(sup, &r, 200, &out, &len, err, sizeof err) == WSM_UI_EXIT_NOAGENT && strstr(err, "did not answer"));
    CHECK(strcmp(id1, r.id) != 0);   // a fresh id per call
    char p[1300];
    snprintf(p, sizeof p, "%s/ui/%s.req", sup, r.id);
    CHECK(!exists(p));               // the unanswered request was taken back
}

int main(int argc, char **argv) {
    snprintf(g_tmp, sizeof g_tmp, "%s", argc > 1 ? argv[1] : "/tmp");
    test_keys();
    test_requests();
    test_args();
    test_spool();
    test_tree();
    test_sim_ops();
    test_motion_ops();
    test_repeat_strokes();
    test_proc();
    test_char_keys();
    test_call();
    return test_summary("test_ui");
}
