// Unit tests: base64, JSON writer/parser, outbox spool, host-commands tailer (common/).
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE              // flock, utimes, symlink on glibc
#define _DARWIN_C_SOURCE
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/common/wsm_hostcmd.h"
#include "../../src/wsm-guest-agent/common/wsm_outbox.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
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

    // Re-sent only once the last send is WSM_RESEND_MS old (the one-shot pump runs every few seconds).
    {
        int64_t now = (int64_t)time(NULL) * 1000;
        CHECK_INT(wsm_outbox_put(support, 'N', "9", "N Zm9v", now), 0);
        f = fopen(path, "w+");
        CHECK_INT(wsm_outbox_drain(support, f, now), 1);
        fclose(f);
        wsm_outbox_recover(support, now + 1000);
        CHECK_INT(count_dir(outbox, ".line"), 0);                            // sent a second ago: wait
        CHECK_INT(count_dir(sent, ".line"), 1);
        wsm_outbox_recover(support, now + WSM_RESEND_MS + 2000);
        CHECK_INT(count_dir(outbox, ".line"), 1);                            // no ACK in time: again
        CHECK_INT(wsm_outbox_ack(support, "9"), 0);                          // ACK while queued
        CHECK_INT(count_dir(outbox, ".line"), 0);
    }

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

typedef struct { char got[4096]; int n; } hc_seen;

static void hc_collect(const char *line, void *ctx) {
    hc_seen *h = (hc_seen *)ctx;
    size_t used = strlen(h->got);
    snprintf(h->got + used, sizeof h->got - used, "%s|", line);
    h->n++;
}

static void hc_write(const char *path, const char *mode, const char *text) {
    FILE *f = fopen(path, mode);
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

// Polls once and compares what was handled with want ("line|line|").
static void hc_expect(const char *cmd, const char *state, size_t rot, const char *want, int line) {
    hc_seen h;
    memset(&h, 0, sizeof h);
    int n = wsm_hostcmd_poll(cmd, state, rot, hc_collect, &h);
    g_checks++;
    if (strcmp(h.got, want) != 0 || n != h.n) {
        g_failures++;
        fprintf(stderr, "test_common.c:%d: host-commands got \"%s\" (%d), expected \"%s\"\n", line, h.got, n, want);
    }
}
#define HC(want) hc_expect(cmd, state, rot, want, __LINE__)

static void test_hostcmd(const char *tmp) {
    char dir[512], cmd[600], state[600], old[700], other[600];
    snprintf(dir, sizeof dir, "%s/hostcmd", tmp);
    mkdir(dir, 0700);
    snprintf(cmd, sizeof cmd, "%s/host-commands", dir);
    snprintf(state, sizeof state, "%s/host-commands.state", dir);
    snprintf(old, sizeof old, "%s.old", cmd);
    snprintf(other, sizeof other, "%s/replacement", dir);
    unlink(cmd); unlink(state); unlink(old);
    size_t rot = 1u << 20;

    setenv("WSM_HOST_COMMANDS", "/x/y", 1);
    char p[256];
    CHECK(wsm_hostcmd_path(p, sizeof p) == 0 && strcmp(p, "/x/y") == 0);
    unsetenv("WSM_HOST_COMMANDS");
    setenv("HOME", "/Users/wsm", 1);
    CHECK(wsm_hostcmd_path(p, sizeof p) == 0 && strcmp(p, "/Users/wsm/Library/Caches/WSM/host-commands") == 0);
    CHECK(wsm_hostcmd_path(p, 8) != 0);

    HC("");                                                  // no file yet
    hc_write(cmd, "a", "NOTIFY_ACK 1\nOPENURL aA==\nNOTIFY_A");
    HC("NOTIFY_ACK 1|OPENURL aA==|");                        // the unfinished line waits
    HC("");
    hc_write(cmd, "a", "CK 2\r\n\n\r\nNOTIFY_ACK 3\n");
    HC("NOTIFY_ACK 2|NOTIFY_ACK 3|");                        // CRLF stripped, empty lines skipped
    FILE *f = fopen(cmd, "a");                               // a NUL byte: the line is dropped
    if (f) { fwrite("BAD\0X\nNOTIFY_ACK 4\n", 1, 19, f); fclose(f); }
    HC("NOTIFY_ACK 4|");

    hc_write(cmd, "w", "NOTIFY_ACK 5\n");                    // truncated: read again from 0
    HC("NOTIFY_ACK 5|");
    hc_write(other, "w", "NOTIFY_ACK 6\nNOTIFY_ACK 7\n");    // replaced (new inode), even if longer
    rename(other, cmd);
    HC("NOTIFY_ACK 6|NOTIFY_ACK 7|");

    // Over-long lines are dropped whole, also when they arrive in pieces.
    char *big = (char *)malloc(WSM_HOSTCMD_MAX_LINE + 10);
    if (big) {
        memset(big, 'X', WSM_HOSTCMD_MAX_LINE + 9);
        big[WSM_HOSTCMD_MAX_LINE + 9] = 0;
        hc_write(cmd, "a", big);
        hc_write(cmd, "a", "\nNOTIFY_ACK 8\n");
        HC("NOTIFY_ACK 8|");
        hc_write(cmd, "a", big);                             // no newline yet: dropped now ...
        HC("");
        hc_write(cmd, "a", "OPENURL aA==\nNOTIFY_ACK 9\n");  // ... and its tail is not a command
        HC("NOTIFY_ACK 9|");
        free(big);
    }

    // Lock held by someone else: skipped, nothing lost.
    hc_write(cmd, "a", "NOTIFY_ACK 10\n");
    int lfd = open(state, O_RDWR);
    CHECK(lfd >= 0 && flock(lfd, LOCK_EX) == 0);
    HC("");
    if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
    HC("NOTIFY_ACK 10|");

    // Rotation: read fully and big enough -> renamed; a late append to the old file still counts.
    rot = 16;
    hc_write(cmd, "a", "NOTIFY_ACK 11\n");
    HC("NOTIFY_ACK 11|");
    struct stat st;
    CHECK(stat(cmd, &st) != 0 && stat(old, &st) == 0);
    hc_write(old, "a", "NOTIFY_ACK 12\n");                   // a writer that opened it before the rename
    hc_write(cmd, "a", "NOTIFY_ACK 13\n");                   // the next append makes a new file
    HC("NOTIFY_ACK 12|NOTIFY_ACK 13|");
    CHECK(stat(old, &st) != 0);                              // old file finished and removed
    rot = 1u << 20;

    // First run with an old file (an earlier session's commands): not replayed.
    unlink(state);
    hc_write(cmd, "w", "OPENURL aHR0cHM6Ly9vbGQuZXhhbXBsZS8=\n");
    struct timeval tv[2] = { { time(NULL) - 600, 0 }, { time(NULL) - 600, 0 } };
    utimes(cmd, tv);
    HC("");
    hc_write(cmd, "a", "NOTIFY_ACK 14\n");
    HC("NOTIFY_ACK 14|");
    // First run with a fresh file: read from the start.
    unlink(state);
    hc_write(cmd, "w", "NOTIFY_ACK 15\n");
    HC("NOTIFY_ACK 15|");

    // A state file that is not ours (symlink) is refused.
    unlink(state);
    CHECK(symlink("/dev/null", state) == 0);
    hc_seen h;
    memset(&h, 0, sizeof h);
    CHECK_INT(wsm_hostcmd_poll(cmd, state, rot, hc_collect, &h), -1);
    unlink(state);
}

int main(int argc, char **argv) {
    const char *tmp = argc > 1 ? argv[1] : "/tmp";
    test_b64();
    test_json_writer();
    test_json_parser();
    test_outbox(tmp);
    test_hostcmd(tmp);
    return test_summary("test_common");
}
