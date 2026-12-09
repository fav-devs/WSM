// Unit tests: base64, JSON writer/parser, outbox spool (common/).
#define _POSIX_C_SOURCE 200809L
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_outbox.h"
#include <dirent.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_b64(void) {
    const char *v[][2] = { {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="},
                           {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"} };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        char *e = wsm_b64_encode_alloc(v[i][0], strlen(v[i][0]));
        CHECK_STR(e, v[i][1]);
        uint8_t *d; size_t dl;
        CHECK_INT(wsm_b64_decode(v[i][1], strlen(v[i][1]), &d, &dl), 0);
        CHECK_INT(dl, strlen(v[i][0]));
        CHECK(memcmp(d, v[i][0], dl) == 0);
        free(e); free(d);
    }
    uint8_t all[256];
    for (int i = 0; i < 256; i++) all[i] = (uint8_t)i;
    char *e = wsm_b64_encode_alloc(all, sizeof all);
    uint8_t *d; size_t dl;
    CHECK_INT(wsm_b64_decode(e, strlen(e), &d, &dl), 0);
    CHECK_INT(dl, 256);
    CHECK(memcmp(d, all, 256) == 0);
    free(e); free(d);
    const char *bad[] = { "Zg=", "Zg==Zg==", "Z===", "Zm9v!A==", "Zm=v", "\n" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(wsm_b64_decode(bad[i], strlen(bad[i]), &d, &dl) != 0);
}

static void test_json_writer(void) {
    wsm_buf b; wsm_buf_init(&b);
    const char raw[] = "a\"b\\c\n\t\x01\x7f\xff\xe2\x80\xa8z\xc3\xa9";
    wsm_buf_json_string(&b, raw, sizeof raw - 1);
    CHECK_STR(b.p, "\"a\\\"b\\\\c\\n\\t\\u0001\\u007f\xEF\xBF\xBD\\u2028z\xc3\xa9\"");
    // Round trip through the parser.
    char err[128];
    wj *v = wj_parse(b.p, b.len, err, sizeof err);
    CHECK(v && v->t == WJ_STR);
    if (v) CHECK_STR(v->s, "a\"b\\c\n\t\x01\x7f\xEF\xBF\xBD\xe2\x80\xa8z\xc3\xa9");
    wj_free(v);
    wsm_buf_free(&b);
}

static void test_json_parser(void) {
    char err[128];
    const char *doc = "\xEF\xBB\xBF { \"a\": [1, 2.5, -3e2, true, false, null], \"s\": \"\\u00e9\\ud83c\\udf89\\/\","
                      " \"o\": {\"k\": \"v\"}, \"many\": [0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17] } ";
    wj *v = wj_parse(doc, strlen(doc), err, sizeof err);
    CHECK(v != NULL);
    if (!v) { fprintf(stderr, "parse error: %s\n", err); return; }
    const wj *a = wj_get(v, "a");
    CHECK(a && a->t == WJ_ARR && a->count == 6);
    if (a && a->count == 6) {
        CHECK(a->items[1]->n == 2.5);
        CHECK(a->items[2]->n == -300);
        CHECK(a->items[3]->t == WJ_BOOL && a->items[3]->b == 1);
        CHECK(a->items[5]->t == WJ_NULL);
    }
    CHECK_STR(wj_str(wj_get(v, "s")), "\xc3\xa9\xF0\x9F\x8E\x89/");
    CHECK_STR(wj_str(wj_get(wj_get(v, "o"), "k")), "v");
    const wj *many = wj_get(v, "many");
    CHECK(many && many->count == 18 && many->items[17]->n == 17);
    CHECK(wj_get(v, "missing") == NULL);
    wj_free(v);
    const char *bad[] = { "", "{", "[1,]", "{\"a\" 1}", "\"\\x\"", "tru", "{} x", "\"a\nb\"", "[01x]" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        wj *w = wj_parse(bad[i], strlen(bad[i]), err, sizeof err);
        CHECK(w == NULL && err[0]);
        wj_free(w);
    }
    // Deep nesting is refused instead of overflowing the stack.
    char deep[300];
    memset(deep, '[', 200); memset(deep + 200, ']', 99); deep[299] = 0;
    CHECK(wj_parse(deep, strlen(deep), err, sizeof err) == NULL);
}

static int count_dir(const char *dir, const char *suffix) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t a = strlen(e->d_name), b = strlen(suffix);
        if (e->d_name[0] != '.' && a >= b && strcmp(e->d_name + a - b, suffix) == 0) n++;
    }
    closedir(d);
    return n;
}

static void test_outbox(const char *tmp) {
    char support[512], outbox[600], sent[600], path[700];
    snprintf(support, sizeof support, "%s/support", tmp);
    snprintf(outbox, sizeof outbox, "%s/outbox", support);
    snprintf(sent, sizeof sent, "%s/outbox/sent", support);
    CHECK(wsm_id_valid("123") && wsm_id_valid("wsm-drop-1.a_b") && !wsm_id_valid("") && !wsm_id_valid("..") &&
          !wsm_id_valid("a/b") && !wsm_id_valid("a b"));
    CHECK(wsm_line_valid("N Zm9v", 6) && wsm_line_valid("U Zg==", 6) && !wsm_line_valid("X Zg==", 6) &&
          !wsm_line_valid("N Zg=", 5) && !wsm_line_valid("N Zg\n=", 6));
    int64_t t0 = 1765000000000LL;
    CHECK_INT(wsm_outbox_put(support, 'N', "7", "N Zm9v", t0), 0);
    CHECK_INT(wsm_outbox_put(support, 'U', NULL, "U aHR0cHM6Ly9leGFtcGxlLmNvbQ==", t0 + 1), 0);
    CHECK(wsm_outbox_put(support, 'N', NULL, "N Zm9v", t0) != 0);            // N needs an id
    CHECK(wsm_outbox_put(support, 'U', NULL, "N Zm9v", t0) != 0);            // kind mismatch
    CHECK(wsm_outbox_put(support, 'N', "x", "N not base64!", t0) != 0);
    CHECK_INT(count_dir(outbox, ".line"), 2);

    snprintf(path, sizeof path, "%s/drain1.txt", tmp);
    FILE *f = fopen(path, "w+");
    CHECK_INT(wsm_outbox_drain(support, f, t0 + 1000), 2);
    rewind(f);
    char line[256];
    CHECK(fgets(line, sizeof line, f) && strcmp(line, "N Zm9v\n") == 0);
    CHECK(fgets(line, sizeof line, f) && strcmp(line, "U aHR0cHM6Ly9leGFtcGxlLmNvbQ==\n") == 0);
    fclose(f);
    CHECK_INT(count_dir(outbox, ".line"), 0);
    CHECK_INT(count_dir(sent, ".line"), 1);                                  // N waits for its ACK

    // Not acknowledged: a new bridge re-sends it; the URL is gone for good.
    wsm_outbox_recover(support, t0 + 2000);
    CHECK_INT(count_dir(outbox, ".line"), 1);
    f = fopen(path, "w+");
    CHECK_INT(wsm_outbox_drain(support, f, t0 + 2000), 1);
    fclose(f);
    CHECK_INT(wsm_outbox_ack(support, "7"), 0);
    CHECK_INT(count_dir(sent, ".line"), 0);
    CHECK_INT(wsm_outbox_ack(support, "7"), 1);
    CHECK_INT(wsm_outbox_ack(support, "../x"), -1);

    // Expired lines are dropped, not sent: a URL after 2 minutes, a notification after 10.
    CHECK_INT(wsm_outbox_put(support, 'U', NULL, "U Zg==", t0), 0);
    CHECK_INT(wsm_outbox_put(support, 'N', "8", "N Zg==", t0), 0);
    f = fopen(path, "w+");
    CHECK_INT(wsm_outbox_drain(support, f, t0 + 3 * 60 * 1000), 1);
    rewind(f);
    CHECK(fgets(line, sizeof line, f) && line[0] == 'N');
    fclose(f);
    wsm_outbox_recover(support, t0 + 11 * 60 * 1000);                       // sent/ entry too old
    CHECK_INT(count_dir(sent, ".line"), 0);
    CHECK_INT(count_dir(outbox, ".line"), 0);

    // Bounded queue.
    for (int i = 0; i < WSM_OUTBOX_MAX_FILES + 20; i++) wsm_outbox_put(support, 'U', NULL, "U Zg==", t0 + i);
    CHECK_INT(count_dir(outbox, ".line"), WSM_OUTBOX_MAX_FILES);

    // A failed write keeps the line for the next bridge.
    f = fopen("/dev/full", "w");
    if (f) {
        setvbuf(f, NULL, _IONBF, 0);
        CHECK_INT(wsm_outbox_drain(support, f, t0 + WSM_OUTBOX_MAX_FILES + 30), -1);
        fclose(f);
        CHECK_INT(count_dir(outbox, ".line"), WSM_OUTBOX_MAX_FILES);
    }
}

int main(int argc, char **argv) {
    const char *tmp = argc > 1 ? argv[1] : "/tmp";
    test_b64();
    test_json_writer();
    test_json_parser();
    test_outbox(tmp);
    return test_summary("test_common");
}
