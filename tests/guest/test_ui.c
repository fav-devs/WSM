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
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_ui.h"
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

int main(int argc, char **argv) {
    snprintf(g_tmp, sizeof g_tmp, "%s", argc > 1 ? argv[1] : "/tmp");
    test_keys();
    test_requests();
    test_args();
    test_spool();
    test_tree();
    return test_summary("test_ui");
}
