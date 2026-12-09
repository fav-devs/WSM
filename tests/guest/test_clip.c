// Unit tests: clipboard images and rich text, guest side (common/wsm_clip.c, the B outbox kind and the
// bridge's CLIP command). docs/clipboard.md.
//   test_clip <tmp dir>
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"   // test paths are short; buffers are generous
#endif
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_b64.h"
#include "../../src/wsm-guest-agent/common/wsm_clip.h"
#include "../../src/wsm-guest-agent/common/wsm_outbox.h"
#include "../../src/wsm-guest-agent/wsm_bridge.h"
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

static void write_bytes(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(2); }
    if (n) fwrite(p, 1, n, f);
    fclose(f);
}

static int exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }

static void set_mtime(const char *path, int64_t ms) {
    struct timeval tv[2];
    tv[0].tv_sec = tv[1].tv_sec = (time_t)(ms / 1000);
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(path, tv);
}

static wsm_clip_doc doc2(const char *id, int t1, uint64_t b1, int t2, uint64_t b2) {
    wsm_clip_doc d;
    memset(&d, 0, sizeof d);
    snprintf(d.id, sizeof d.id, "%s", id);
    d.items[0].type = t1; d.items[0].bytes = b1; d.n = 1;
    if (t2 >= 0) { d.items[1].type = t2; d.items[1].bytes = b2; d.n = 2; }
    return d;
}

static void test_types(void) {
    CHECK_STR(wsm_clip_type_name(WSM_CLIP_TXT), "txt");
    CHECK_STR(wsm_clip_type_name(WSM_CLIP_DIB), "dib");
    CHECK(wsm_clip_type_name(WSM_CLIP_NTYPES) == NULL && wsm_clip_type_name(-1) == NULL);
    CHECK_INT(wsm_clip_type_from_name("png"), WSM_CLIP_PNG);
    CHECK_INT(wsm_clip_type_from_name("html"), WSM_CLIP_HTML);
    CHECK_INT(wsm_clip_type_from_name("PNG"), -1);
    CHECK_INT(wsm_clip_type_from_name("png/../x"), -1);
    CHECK_INT(wsm_clip_type_from_name(NULL), -1);
    CHECK(wsm_clip_type_max(WSM_CLIP_TXT) == WSM_CLIP_MAX_TXT && wsm_clip_type_max(WSM_CLIP_PNG) == WSM_CLIP_MAX_ITEM);
    CHECK(wsm_clip_type_max(99) == 0);
}

static void test_json(void) {
    wsm_clip_doc d = doc2("c17-1", WSM_CLIP_TXT, 5, WSM_CLIP_HTML, 40), p;
    char *js = wsm_clip_json(&d);
    CHECK_STR(js, "{\"v\":1,\"id\":\"c17-1\",\"items\":[{\"type\":\"txt\",\"bytes\":5},{\"type\":\"html\",\"bytes\":40}]}");
    CHECK(js && wsm_clip_parse(js, strlen(js), &p) == 0);
    CHECK_STR(p.id, "c17-1");
    CHECK(p.n == 2 && p.items[0].type == WSM_CLIP_TXT && p.items[0].bytes == 5 && p.items[1].type == WSM_CLIP_HTML && p.items[1].bytes == 40);
    free(js);

    // Invalid documents are refused, both ways.
    wsm_clip_doc bad = doc2("../x", WSM_CLIP_PNG, 5, -1, 0);
    CHECK(wsm_clip_json(&bad) == NULL);
    bad = doc2("ok", WSM_CLIP_PNG, 5, WSM_CLIP_PNG, 6);              // duplicate type
    CHECK(wsm_clip_json(&bad) == NULL);
    bad = doc2("ok", WSM_CLIP_PNG, 0, -1, 0);                        // empty file
    CHECK(wsm_clip_json(&bad) == NULL);
    bad = doc2("ok", WSM_CLIP_TXT, (uint64_t)WSM_CLIP_MAX_TXT + 1, -1, 0);
    CHECK(wsm_clip_json(&bad) == NULL);
    bad = doc2("ok", 42, 1, -1, 0);
    CHECK(wsm_clip_json(&bad) == NULL);

    const char *refused[] = {
        "{\"v\":2,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}",
        "{\"v\":1,\"id\":\"a/b\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}",
        "{\"v\":1,\"id\":\"..\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"exe\",\"bytes\":1}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1.5}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":-1}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":\"1\"}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1e12}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1},{\"type\":\"png\",\"bytes\":2}]}",
        "{\"v\":1,\"id\":\"a\",\"items\":[1]}",
        "[1]", "{", "",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        CHECK(wsm_clip_parse(refused[i], strlen(refused[i]), &p) == -1);
        CHECK(p.n == 0);
    }
    // A path in the JSON is just an unknown member: file names always come from id + type.
    const char *extra = "{\"v\":1,\"id\":\"a\",\"file\":\"/etc/passwd\",\"items\":[{\"type\":\"rtf\",\"bytes\":3,\"file\":\"../x\"}]}";
    CHECK(wsm_clip_parse(extra, strlen(extra), &p) == 0 && p.n == 1 && p.items[0].type == WSM_CLIP_RTF);
    char path[300];
    CHECK(wsm_clip_path(path, sizeof path, "/d", p.id, p.items[0].type) == 0);
    CHECK_STR(path, "/d/a.rtf");
    CHECK(wsm_clip_path(path, sizeof path, "/d", "a/b", WSM_CLIP_PNG) == -1);
    CHECK(wsm_clip_path(path, 6, "/d", "abc", WSM_CLIP_PNG) == -1);
}

static void test_files_and_prune(void) {
    char dir[1000], p[1200];
    fresh_dir(dir, sizeof dir, "files");
    wsm_clip_doc d = doc2("c1", WSM_CLIP_TXT, 3, WSM_CLIP_PNG, 4);
    CHECK(!wsm_clip_files_ok(dir, &d));
    snprintf(p, sizeof p, "%s/c1.txt", dir); write_bytes(p, "abc", 3);
    CHECK(!wsm_clip_files_ok(dir, &d));
    snprintf(p, sizeof p, "%s/c1.png", dir); write_bytes(p, "abcde", 5);   // wrong size
    CHECK(!wsm_clip_files_ok(dir, &d));
    write_bytes(p, "abcd", 4);
    CHECK(wsm_clip_files_ok(dir, &d));
    // A symlink is not a clipboard file.
    snprintf(p, sizeof p, "%s/c1.png", dir); unlink(p);
    CHECK(symlink("/etc/hostname", p) == 0);
    CHECK(!wsm_clip_files_ok(dir, &d));

    snprintf(p, sizeof p, "%s/c0.html", dir); write_bytes(p, "<b>", 3);
    snprintf(p, sizeof p, "%s/notes.md", dir); write_bytes(p, "x", 1);
    snprintf(p, sizeof p, "%s/c0.exe", dir); write_bytes(p, "x", 1);
    CHECK_INT(wsm_clip_prune(dir, "c1"), 1);                  // c0.html only (the symlink is not a regular file)
    snprintf(p, sizeof p, "%s/c1.txt", dir); CHECK(exists(p));
    snprintf(p, sizeof p, "%s/notes.md", dir); CHECK(exists(p));
    snprintf(p, sizeof p, "%s/c0.exe", dir); CHECK(exists(p));
    CHECK_INT(wsm_clip_prune(dir, NULL), 1);                  // c1.txt
    CHECK_INT(wsm_clip_prune("/nonexistent/wsm", NULL), 0);
}

static void test_offer(void) {
    char support[1000], dir[1000], p[1200];
    fresh_dir(support, sizeof support, "offer-support");
    fresh_dir(dir, sizeof dir, "offer-clip");
    setenv("WSM_SUPPORT_DIR", support, 1);
    wsm_clip_doc d = doc2("c5", WSM_CLIP_HTML, 7, -1, 0);
    CHECK(wsm_clip_offer(support, dir, &d, 1000000) == -1);       // no file: nothing queued
    snprintf(p, sizeof p, "%s/c5.html", dir); write_bytes(p, "<i>x</i>", 7);
    snprintf(p, sizeof p, "%s/c4.png", dir); write_bytes(p, "old", 3);
    CHECK(wsm_clip_offer(support, dir, &d, 1000000) == 0);
    snprintf(p, sizeof p, "%s/c4.png", dir); CHECK(!exists(p));   // the older offer's file is gone

    // A second offer replaces the first one in the queue (snapshot), and only it is sent.
    wsm_clip_doc d2 = doc2("c6", WSM_CLIP_TXT, 2, -1, 0);
    snprintf(p, sizeof p, "%s/c6.txt", dir); write_bytes(p, "hi", 2);
    CHECK(wsm_clip_offer(support, dir, &d2, 1000100) == 0);
    snprintf(p, sizeof p, "%s/c5.html", dir); CHECK(!exists(p));
    char *buf = NULL; size_t len = 0;
    FILE *mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 1000200), 1);
    fclose(mem);
    CHECK(buf && buf[0] == 'B' && buf[1] == ' ');
    uint8_t *js = NULL; size_t jl = 0;
    char *nl = buf ? strchr(buf, '\n') : NULL;
    CHECK(nl && wsm_b64_decode(buf + 2, (size_t)(nl - buf - 2), &js, &jl) == 0);
    wsm_clip_doc got;
    CHECK(js && wsm_clip_parse((const char *)js, jl, &got) == 0);
    CHECK_STR(got.id, "c6");
    free(js);
    free(buf);

    // B lines expire after 30 s: an old copy must not land on Windows later.
    snprintf(p, sizeof p, "%s/c7.txt", dir); write_bytes(p, "yo", 2);
    wsm_clip_doc d3 = doc2("c7", WSM_CLIP_TXT, 2, -1, 0);
    CHECK(wsm_clip_offer(support, dir, &d3, 2000000) == 0);
    mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 2000000 + WSM_TTL_CLIP_MS + 1), 0);
    fclose(mem);
    free(buf);
    CHECK(wsm_outbox_kind_valid('B') && wsm_line_valid("B Zm9v", 6));
}

static void test_clipin(void) {
    char support[1000], dir[1000], p[1200];
    fresh_dir(support, sizeof support, "in-support");
    fresh_dir(dir, sizeof dir, "in-clip");
    wsm_clip_doc d;
    const int64_t now = (int64_t)time(NULL) * 1000;
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), 0);

    const char *bad = "{\"v\":1,\"id\":\"../a\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}";
    CHECK(wsm_clipin_store(support, bad, strlen(bad)) == -1);
    snprintf(p, sizeof p, "%s/clip-in.json", support); CHECK(!exists(p));

    const char *js = "{\"v\":1,\"id\":\"h9\",\"items\":[{\"type\":\"txt\",\"bytes\":2},{\"type\":\"png\",\"bytes\":3}]}";
    CHECK(wsm_clipin_store(support, js, strlen(js)) == 0);
    // Files not there yet (host copy failed): refused and removed.
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), -1);
    CHECK(!exists(p));

    snprintf(p, sizeof p, "%s/h9.txt", dir); write_bytes(p, "hi", 2);
    char png[1200]; snprintf(png, sizeof png, "%s/h9.png", dir); write_bytes(png, "PNG", 3);
    CHECK(wsm_clipin_store(support, js, strlen(js)) == 0);
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), 1);
    CHECK_STR(d.id, "h9");
    CHECK(d.n == 2 && exists(png));                       // the caller deletes the files once read
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), 0);  // taken once

    // Too old: dropped with its files.
    CHECK(wsm_clipin_store(support, js, strlen(js)) == 0);
    snprintf(p, sizeof p, "%s/clip-in.json", support);
    set_mtime(p, now - WSM_CLIPIN_TTL_MS - 5000);
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), -1);
    CHECK(!exists(png) && !exists(p));

    // Through the bridge, as pump runs it.
    snprintf(png, sizeof png, "%s/h9.png", dir); write_bytes(png, "PNG", 3);
    snprintf(p, sizeof p, "%s/h9.txt", dir); write_bytes(p, "hi", 2);
    char *b64 = wsm_b64_encode_alloc(js, strlen(js));
    char line[600];
    snprintf(line, sizeof line, "CLIP %s", b64);
    free(b64);
    FILE *devnull = fopen("/dev/null", "w");
    CHECK_INT(wsm_bridge_command(support, line, devnull), 0);
    CHECK_INT(wsm_bridge_command(support, "CLIP !!!!", devnull), 1);
    CHECK_INT(wsm_bridge_command(support, "CLIP e30=", devnull), 1);   // "{}"
    fclose(devnull);
    CHECK_INT(wsm_clipin_take(support, dir, now, &d), 1);
    CHECK_STR(d.id, "h9");
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void test_dib(void) {
    // 2x2, top row red / green (opaque), bottom row blue / half-transparent white (premultiplied).
    const uint8_t rgba[] = { 255, 0, 0, 255,   0, 255, 0, 255,   0xAA, 0xAA,  // stride padding
                             0, 0, 255, 255,   128, 128, 128, 128,   0, 0 };
    uint8_t *dib = NULL; size_t n = 0;
    CHECK(wsm_dib_from_rgba(rgba, 2, 2, 10, 1, &dib, &n) == 0);
    CHECK(n == 40 + 16);
    CHECK(rd32(dib) == 40 && rd32(dib + 4) == 2 && rd32(dib + 8) == 2 && rd32(dib + 16) == 0 && rd32(dib + 20) == 16);
    CHECK(dib[12] == 1 && dib[14] == 32);
    // Bottom-up: the first stored row is the bottom one (blue, then white at alpha 128).
    const uint8_t want[] = { 255, 0, 0, 255,   255, 255, 255, 128,   0, 0, 255, 255,   0, 255, 0, 255 };
    CHECK(memcmp(dib + 40, want, 16) == 0);
    CHECK(wsm_dib_bits_offset(dib, n) == 40);
    CHECK(wsm_dib_bits_offset(dib, n - 1) == 0);           // a pixel short

    uint8_t *bmp = NULL; size_t bn = 0;
    CHECK(wsm_bmp_from_dib(dib, n, &bmp, &bn) == 0);
    CHECK(bn == n + 14 && bmp[0] == 'B' && bmp[1] == 'M' && rd32(bmp + 2) == bn && rd32(bmp + 10) == 54);
    CHECK(memcmp(bmp + 14, dib, n) == 0);
    free(bmp);

    // Not premultiplied: colours pass through untouched.
    uint8_t *dib2 = NULL; size_t n2 = 0;
    CHECK(wsm_dib_from_rgba(rgba, 2, 2, 10, 0, &dib2, &n2) == 0);
    CHECK(dib2[44] == 128 && dib2[45] == 128 && dib2[46] == 128 && dib2[47] == 128);
    free(dib2);

    // Size checks.
    CHECK(wsm_dib_from_rgba(rgba, 0, 2, 10, 0, &dib2, &n2) == -1);
    CHECK(wsm_dib_from_rgba(rgba, 3, 2, 10, 0, &dib2, &n2) == -1);   // stride too small
    CHECK(wsm_dib_from_rgba(rgba, 8192, 4096, 8192 * 4, 0, &dib2, &n2) == -1);   // over WSM_CLIP_MAX_PIXELS

    // Header variants a Windows app puts on the clipboard.
    uint8_t h[40 + 12 + 8];
    memcpy(h, dib, 40);
    h[16] = 3;                                              // BI_BITFIELDS with a 40-byte header: 3 masks follow
    memset(h + 40, 0, sizeof h - 40);
    ((uint8_t *)h)[4] = 1; ((uint8_t *)h)[8] = 2;           // 1x2
    CHECK(wsm_dib_bits_offset(h, sizeof h) == 52);
    uint8_t pal[40 + 8 + 8];                                // 8 bpp, 2 colours used, 1x2 (rows padded to 4 bytes)
    memset(pal, 0, sizeof pal);
    memcpy(pal, dib, 40);
    pal[4] = 1; pal[8] = 2; pal[14] = 8; pal[16] = 0; pal[32] = 2;
    CHECK(wsm_dib_bits_offset(pal, sizeof pal) == 48);
    pal[32] = 0;                                            // 256 colours implied: the table is missing
    CHECK(wsm_dib_bits_offset(pal, sizeof pal) == 0);
    uint8_t top[56];
    memcpy(top, dib, 56);
    top[8] = 0xFE; top[9] = top[10] = top[11] = 0xFF;      // height -2: top-down
    CHECK(wsm_dib_bits_offset(top, 56) == 40);
    top[16] = 4;                                            // BI_JPEG: not accepted
    CHECK(wsm_dib_bits_offset(top, 56) == 0);
    memcpy(top, dib, 56);
    top[0] = 12;                                            // BITMAPCOREHEADER: not accepted
    CHECK(wsm_dib_bits_offset(top, 56) == 0);
    CHECK(wsm_dib_bits_offset(NULL, 0) == 0);
    CHECK(wsm_bmp_from_dib(top, 56, &bmp, &bn) == -1);
    free(dib);
}

static void test_drag(void) {
    wsm_drag_file f[] = {
        { "/Users/wsm/Desktop/a b.txt", 12, 0 },
        { "relative/x", 1, 0 },                       // not absolute: left out
        { "/Users/wsm/Desktop/new\nline", 1, 0 },     // control character: left out
        { "/Users/wsm/Windows/C/Users/me/Pictures", 0, 1 },
        { "/Users/wsm/\"quoted\"", 3, 0 },
    };
    char *js = wsm_drag_json("d7-1", f, 5);
    CHECK_STR(js, "{\"v\":1,\"id\":\"d7-1\",\"files\":[{\"path\":\"/Users/wsm/Desktop/a b.txt\",\"bytes\":12,\"dir\":false},"
                  "{\"path\":\"/Users/wsm/Windows/C/Users/me/Pictures\",\"bytes\":0,\"dir\":true},"
                  "{\"path\":\"/Users/wsm/\\\"quoted\\\"\",\"bytes\":3,\"dir\":false}]}");
    free(js);
    CHECK(wsm_drag_json("../x", f, 1) == NULL);
    CHECK(wsm_drag_json("d", f + 1, 2) == NULL);        // nothing valid
    CHECK(wsm_drag_json("d", f, 0) == NULL);
    char longp[WSM_DRAG_MAX_PATH + 2];
    memset(longp, 'a', sizeof longp - 1); longp[0] = '/'; longp[sizeof longp - 1] = 0;
    wsm_drag_file lf = { longp, 1, 0 };
    CHECK(wsm_drag_json("d", &lf, 1) == NULL);
    // At most WSM_DRAG_MAX_FILES files.
    wsm_drag_file many[WSM_DRAG_MAX_FILES + 5];
    for (size_t i = 0; i < sizeof many / sizeof many[0]; i++) { many[i].path = "/x"; many[i].bytes = 1; many[i].dir = 0; }
    js = wsm_drag_json("d", many, sizeof many / sizeof many[0]);
    size_t count = 0;
    for (const char *p = js; p && (p = strstr(p, "\"path\"")); p++) count++;
    CHECK_INT(count, WSM_DRAG_MAX_FILES);
    free(js);

    // Queued as a D line: 30 s, newest only.
    char support[1000];
    fresh_dir(support, sizeof support, "drag-support");
    CHECK(wsm_drag_offer(support, "d1", f, 1, 5000000) == 0);
    CHECK(wsm_drag_offer(support, "d2", f, 1, 5000100) == 0);
    CHECK(wsm_drag_offer(support, "d3", f + 1, 1, 5000100) == -1);
    char *buf = NULL; size_t len = 0;
    FILE *mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 5000200), 1);
    fclose(mem);
    CHECK(buf && buf[0] == 'D' && buf[1] == ' ');
    uint8_t *dec = NULL; size_t dl = 0;
    char *nl = buf ? strchr(buf, '\n') : NULL;
    CHECK(nl && wsm_b64_decode(buf + 2, (size_t)(nl - buf - 2), &dec, &dl) == 0);
    CHECK(dec && strstr((const char *)dec, "\"id\":\"d2\"") != NULL);
    free(dec);
    free(buf);
    CHECK(wsm_outbox_kind_valid('D') && wsm_line_valid("D Zm9v", 6));
    CHECK(wsm_drag_offer(support, "d4", f, 1, 6000000) == 0);
    mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 6000000 + WSM_TTL_CLIP_MS + 1), 0);
    fclose(mem);
    free(buf);
}

static char *decode_line(const char *buf) {
    const char *nl = buf ? strchr(buf, '\n') : NULL;
    uint8_t *dec = NULL; size_t dl = 0;
    if (!nl || nl - buf < 2 || wsm_b64_decode(buf + 2, (size_t)(nl - buf - 2), &dec, &dl) != 0) return NULL;
    char *s = (char *)malloc(dl + 1);
    if (s) { memcpy(s, dec, dl); s[dl] = 0; }
    free(dec);
    return s;
}

static void test_progress(void) {
    // Sum: size-known items only, clamped, -1 when no size is known.
    int a = -5, p = -5;
    wsm_progress_item it[3] = { { 50, 100 }, { 300, 300 }, { 7, 0 } };
    wsm_progress_sum(it, 3, &a, &p);
    CHECK_INT(a, 3);
    CHECK_INT(p, 875);   // 350 / 400
    wsm_progress_item unk[2] = { { 5, 0 }, { 9, -1 } };
    wsm_progress_sum(unk, 2, &a, &p);
    CHECK_INT(a, 2);
    CHECK_INT(p, -1);
    wsm_progress_item over[1] = { { 900, 100 } };
    wsm_progress_sum(over, 1, &a, &p);
    CHECK_INT(p, 1000);
    wsm_progress_item neg[1] = { { -40, 100 } };
    wsm_progress_sum(neg, 1, &a, &p);
    CHECK_INT(p, 0);
    wsm_progress_sum(NULL, 0, &a, &p);
    CHECK_INT(a, 0);
    CHECK_INT(p, -1);
    wsm_progress_item big[1] = { { INT64_MAX / 2, INT64_MAX } };
    wsm_progress_sum(big, 1, &a, &p);
    CHECK(p >= 499 && p <= 500);

    // JSON: bundle only when valid and active; permille clamped; idle carries no bundle.
    char *js = wsm_progress_json(2, 431, "com.apple.Safari");
    CHECK(js && !strcmp(js, "{\"v\":1,\"active\":2,\"permille\":431,\"bundle\":\"com.apple.Safari\"}"));
    free(js);
    js = wsm_progress_json(1, 5000, "bad bundle\"");
    CHECK(js && !strcmp(js, "{\"v\":1,\"active\":1,\"permille\":1000}"));
    free(js);
    js = wsm_progress_json(1, -9, NULL);
    CHECK(js && !strcmp(js, "{\"v\":1,\"active\":1,\"permille\":-1}"));
    free(js);
    js = wsm_progress_json(0, 300, "com.apple.Safari");
    CHECK(js && !strcmp(js, "{\"v\":1,\"active\":0,\"permille\":0}"));
    free(js);
    CHECK(wsm_progress_json(-1, 0, NULL) == NULL);

    // Emitter.
    wsm_progress_emitter e;
    memset(&e, 0, sizeof e);
    CHECK_INT(wsm_progress_due(&e, 0, 0, NULL, 1000), 0);              // idle is never sent first
    CHECK_INT(wsm_progress_due(&e, 1, 0, "com.apple.Safari", 1000), 1);  // starts: at once
    CHECK_INT(wsm_progress_due(&e, 1, 0, "com.apple.Safari", 1100), 0);  // same
    CHECK_INT(wsm_progress_due(&e, 1, 20, "com.apple.Safari", 1500), 0); // +2 % but < 1 s
    CHECK_INT(wsm_progress_due(&e, 1, 20, "com.apple.Safari", 2000), 1); // +2 % after 1 s
    CHECK_INT(wsm_progress_due(&e, 1, 25, "com.apple.Safari", 3500), 0); // +0.5 %: wait for 5 s
    CHECK_INT(wsm_progress_due(&e, 1, 25, "com.apple.Safari", 7000), 1);
    CHECK_INT(wsm_progress_due(&e, 1, 25, "com.apple.Safari", 16000), 0);
    CHECK_INT(wsm_progress_due(&e, 1, 25, "com.apple.Safari", 17000), 1); // refresh after 10 s
    CHECK_INT(wsm_progress_due(&e, 1, -1, "com.apple.Safari", 17001), 1); // size became unknown
    CHECK_INT(wsm_progress_due(&e, 1, -1, "org.mozilla.firefox", 17002), 1); // other app
    CHECK_INT(wsm_progress_due(&e, 2, -1, "org.mozilla.firefox", 17003), 0); // one more, < 5 s
    CHECK_INT(wsm_progress_due(&e, 0, 0, "org.mozilla.firefox", 17004), 1);  // idle: at once
    CHECK_INT(wsm_progress_due(&e, 0, 0, NULL, 60000), 0);                   // idle stays quiet
    CHECK_INT(e.active, 0);
    CHECK(e.bundle[0] == 0);
    CHECK_INT(wsm_progress_due(&e, 1, 500, NULL, 60001), 1);
    CHECK_INT(wsm_progress_due(&e, 1, 600, NULL, 59000), 1);                 // clock went back
    CHECK_INT(wsm_progress_due(NULL, 1, 0, NULL, 0), 0);

    // Queued as a P line: newest only, 10 s.
    char support[1000];
    fresh_dir(support, sizeof support, "progress-support");
    CHECK(wsm_outbox_kind_valid('P') && wsm_line_valid("P Zm9v", 6));
    CHECK(wsm_progress_offer(support, 1, 100, "com.apple.Safari", 7000000) == 0);
    CHECK(wsm_progress_offer(support, 1, 200, "com.apple.Safari", 7000100) == 0);
    CHECK(wsm_progress_offer(NULL, 1, 200, NULL, 7000100) == -1);
    char *buf = NULL; size_t len = 0;
    FILE *mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 7000200), 1);
    fclose(mem);
    CHECK(buf && buf[0] == 'P' && buf[1] == ' ');
    char *doc = decode_line(buf);
    CHECK(doc && strstr(doc, "\"permille\":200") != NULL);
    free(doc);
    free(buf);
    CHECK(wsm_progress_offer(support, 0, 0, NULL, 8000000) == 0);
    mem = open_memstream(&buf, &len);
    CHECK_INT(wsm_outbox_drain(support, mem, 8000000 + WSM_TTL_PROGRESS_MS + 1), 0);
    fclose(mem);
    free(buf);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: test_clip <tmp dir>\n"); return 2; }
    snprintf(g_tmp, sizeof g_tmp, "%s/clip", argv[1]);
    char cmd[1000];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", g_tmp);
    if (system(cmd) != 0) return 2;
    test_types();
    test_json();
    test_files_and_prune();
    test_offer();
    test_clipin();
    test_dib();
    test_drag();
    test_progress();
    return test_summary("test_clip");
}
