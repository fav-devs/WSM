// Unit tests: link routing core (link_router/wsm_link.c).
//   test_link <fixtures dir (tests/fixtures/link_router)> <example rules file> <tmp dir>
#define _POSIX_C_SOURCE 200809L
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_json.h"
#include "../../src/wsm-guest-agent/link_router/wsm_link.h"
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

static wl_config cfg;   // large: keep it off the stack

static void test_url(void) {
    wl_url u;
    CHECK_INT(wl_url_parse("HTTPS://User:Pw@WWW.Example.COM:8443/Path?q#f", &u), 0);
    CHECK_STR(u.scheme, "https");
    CHECK_STR(u.host, "www.example.com");
    CHECK_INT(wl_url_parse("mailto:a@b.c", &u), 0);
    CHECK_STR(u.scheme, "mailto");
    CHECK_STR(u.host, "");
    CHECK_INT(wl_url_parse("http://[::1]:80/", &u), 0);
    CHECK_STR(u.host, "::1");
    CHECK_INT(wl_url_parse("x-apple.systempreferences:com.apple.preference", &u), 0);
    CHECK_STR(u.scheme, "x-apple.systempreferences");
    CHECK(wl_url_parse("1http://x", &u) != 0);
    CHECK(wl_url_parse("://x", &u) != 0);
    CHECK(wl_url_parse("no-colon", &u) != 0);
    CHECK(wl_url_parse("", &u) != 0);

    CHECK(wl_url_clean("https://a.b/c?d=%20"));
    CHECK(!wl_url_clean("https://a.b/c d"));
    CHECK(!wl_url_clean("https://a.b/\n"));
    CHECK(!wl_url_clean("https://a.b/\xc3\xa9"));
    CHECK(!wl_url_clean(""));
    char *big = (char *)malloc(WL_MAX_URL + 2);
    memset(big, 'a', WL_MAX_URL + 1);
    memcpy(big, "http://", 7);
    big[WL_MAX_URL + 1] = 0;
    CHECK(!wl_url_clean(big));
    big[WL_MAX_URL] = 0;
    CHECK(wl_url_clean(big));
    free(big);

    char k[256];
    CHECK_INT(wl_loop_key("HTTPS://WWW.Example.COM/", k, sizeof k), 0);
    CHECK_STR(k, "https://www.example.com");
    CHECK_INT(wl_loop_key("https://www.example.com/Path/", k, sizeof k), 0);
    CHECK_STR(k, "https://www.example.com/Path");
    CHECK_INT(wl_loop_key("https://www.example.com//", k, sizeof k), 0);
    CHECK_STR(k, "https://www.example.com/");          // only one slash removed
    CHECK_INT(wl_loop_key("MailTo:Someone@Example.COM", k, sizeof k), 0);
    CHECK_STR(k, "mailto:Someone@Example.COM");        // no host part: only the scheme changes
    CHECK_INT(wl_loop_key("https://U:P@HOST.com:99/", k, sizeof k), 0);
    CHECK_STR(k, "https://U:P@host.com:99");
    CHECK(wl_loop_key("https://www.example.com/", k, 5) != 0);

    const char *ok[] = { "http://a", "https://a", "mailto:a@b", "tel:+1", "itms-apps://x", "itms-beta://x",
                         "macappstore://x", "x-apple.systempreferences:com.apple.x", "HTTPS://A" };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) CHECK(wl_openurl_allowed(ok[i]));
    const char *no[] = { "file:///etc/passwd", "javascript:alert(1)", "ssh://h", "smb://h/s", "vnc://h",
                         "x-apple.systempreferencesX:a", "https://a b", "", "data:text/html,x", "ftp://a" };
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) CHECK(!wl_openurl_allowed(no[i]));

    CHECK(wl_bundle_valid("com.apple.Safari"));
    CHECK(wl_bundle_valid("org.mozilla.firefox-esr"));
    CHECK(!wl_bundle_valid(""));
    CHECK(!wl_bundle_valid(".x"));
    CHECK(!wl_bundle_valid("com.x;rm"));
    CHECK(!wl_bundle_valid("com x"));
}

static void test_defaults(void) {
    wl_config_defaults(&cfg);
    wl_decision d;
    wl_decide(&cfg, "https://example.com/", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);
    wl_decide(&cfg, "mailto:a@b.c", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);
    wl_decide(&cfg, "tel:+1", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);                // the host opens tel: too
    // The host refuses U URLs over 2048 characters: those stay in the Mac.
    static char longurl[WL_MAX_WINDOWS_URL + 2];
    memcpy(longurl, "https://example.com/", 20);
    memset(longurl + 20, 'a', sizeof longurl - 21);
    longurl[sizeof longurl - 1] = 0;
    CHECK_INT((int)strlen(longurl), WL_MAX_WINDOWS_URL + 1);
    wl_decide(&cfg, longurl, 0, 1, &d);
    CHECK_INT(d.target, WL_TO_MAC);
    CHECK_STR(d.reason, "longer than Windows accepts");
    longurl[WL_MAX_WINDOWS_URL] = 0;
    wl_decide(&cfg, longurl, 0, 1, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);
    wl_decide(&cfg, "https://example.com/", 0, 0, &d);
    CHECK_INT(d.target, WL_TO_MAC);
    CHECK_STR(d.bundle, "com.apple.Safari");
    CHECK_STR(d.reason, "no Windows host connected");
    wl_decide(&cfg, "https://example.com/", 1, 1, &d);
    CHECK_INT(d.target, WL_TO_MAC);
    // Saved handlers (link-handlers.json) are used for "mac", but never the router.
    const char *h = "{\"http\":\"com.google.Chrome\",\"https\":\"com.wsm.linkrouter\",\"mailto\":\"com.apple.mail\",\"bad\":3}";
    CHECK_INT(wl_handlers_parse(&cfg, h, strlen(h)), 0);
    wl_decide(&cfg, "https://example.com/", 1, 1, &d);
    CHECK_STR(d.bundle, "com.google.Chrome");           // https saved as the router -> http's handler
    CHECK(wl_handlers_parse(&cfg, "[", 1) != 0);
    // queue mode
    const char *q = "{\"when_disconnected\":\"queue\",\"default\":\"mac\"}";
    char err[128];
    wl_config_free(&cfg);
    wl_config_defaults(&cfg);
    CHECK_INT(wl_config_parse(&cfg, q, strlen(q), err, sizeof err), 0);
    wl_decide(&cfg, "https://example.com/", 0, 0, &d);
    CHECK_INT(d.target, WL_TO_MAC);                    // default is mac now
    CHECK_STR(d.reason, "default");
    const char *q2 = "{\"when_disconnected\":\"queue\",\"windows_schemes\":[\"https\",\"tel\",\"Bad Scheme\"]}";
    wl_config_free(&cfg);
    wl_config_defaults(&cfg);
    CHECK_INT(wl_config_parse(&cfg, q2, strlen(q2), err, sizeof err), 0);
    wl_decide(&cfg, "https://example.com/", 0, 0, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);                // queued although no host was seen
    wl_decide(&cfg, "tel:+1", 0, 0, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);
    wl_decide(&cfg, "http://example.com/", 0, 0, &d);
    CHECK_INT(d.target, WL_TO_MAC);                    // http no longer a Windows scheme
    CHECK(strstr(cfg.warnings, "windows_schemes: bad entry 3") != NULL);
    // invalid documents keep the defaults
    wl_config_free(&cfg);
    wl_config_defaults(&cfg);
    CHECK(wl_config_parse(&cfg, "[1]", 3, err, sizeof err) != 0);
    CHECK(wl_config_parse(&cfg, "{", 1, err, sizeof err) != 0);
    CHECK_INT(cfg.loop_guard_seconds, 15);
    const char *range = "{\"loop_guard_seconds\":99999,\"version\":2,\"mac_browser\":\"com.wsm.linkrouter\"}";
    CHECK_INT(wl_config_parse(&cfg, range, strlen(range), err, sizeof err), 0);
    CHECK_INT(cfg.loop_guard_seconds, 15);
    CHECK(strstr(cfg.warnings, "loop_guard_seconds") != NULL);
    CHECK(strstr(cfg.warnings, "version") != NULL);
    CHECK(strstr(cfg.warnings, "bad mac_browser") != NULL);
    wl_config_free(&cfg);
}

static void test_cases(const char *dir) {
    char p[1024];
    size_t n;
    snprintf(p, sizeof p, "%s/rules.json", dir);
    char *rules = read_file(p, &n);
    CHECK(rules != NULL);
    if (!rules) return;
    char err[256];
    wl_config_defaults(&cfg);
    CHECK_INT(wl_config_parse(&cfg, rules, n, err, sizeof err), 0);
    free(rules);
    CHECK_INT(cfg.nrules, 9);
    CHECK_INT(cfg.loop_guard_seconds, 20);
    const char *expect_warn[] = { "rule 10: unknown key \"hots\"", "rule 11: bad action", "rule 12: no match field",
                                  "rule 13: host \"*\"", "rule 14: host \"=\"", "rule 15: host \"*.\"",
                                  "rule 16: \"host\" must be one non-empty string",
                                  "rule 17: not an object", "unknown setting \"colour\"", "mac_handlers: bad entry \"tel\"" };
    for (size_t i = 0; i < sizeof expect_warn / sizeof expect_warn[0]; i++) {
        g_checks++;
        if (!strstr(cfg.warnings, expect_warn[i])) {
            g_failures++;
            fprintf(stderr, "missing warning: %s\n  in: %s\n", expect_warn[i], cfg.warnings);
        }
    }
    snprintf(p, sizeof p, "%s/cases.json", dir);
    char *cases = read_file(p, &n);
    CHECK(cases != NULL);
    if (!cases) { wl_config_free(&cfg); return; }
    wj *root = wj_parse(cases, n, err, sizeof err);
    free(cases);
    CHECK(root != NULL);
    const wj *list = root ? wj_get(root, "cases") : NULL;
    CHECK(list && list->t == WJ_ARR && list->count >= 20);
    for (size_t i = 0; list && i < list->count; i++) {
        const wj *c = list->items[i];
        const char *url = wj_str(wj_get(c, "url"));
        const char *target = wj_str(wj_get(c, "target"));
        const char *bundle = wj_str(wj_get(c, "bundle"));
        const wj *g = wj_get(c, "guard"), *conn = wj_get(c, "connected");
        int guard = g && g->t == WJ_BOOL && g->b;
        int connected = !(conn && conn->t == WJ_BOOL && !conn->b);
        wl_decision d;
        wl_decide(&cfg, url, guard, connected, &d);
        const char *got = d.target == WL_TO_WINDOWS ? "windows" : "mac";
        g_checks++;
        if (strcmp(got, target) || (d.target == WL_TO_MAC && bundle && strcmp(bundle, d.bundle))) {
            g_failures++;
            fprintf(stderr, "case %zu %s: got %s %s (%s), expected %s %s\n", i + 1, url, got, d.bundle, d.reason,
                    target, bundle ? bundle : "");
        }
    }
    wj_free(root);

    // OPENURL: app: rules apply, windows rules do not, the router is never chosen.
    wl_decision d;
    wl_decide_openurl(&cfg, "https://github.com/settings/x", &d);
    CHECK_STR(d.bundle, "com.google.Chrome");
    wl_decide_openurl(&cfg, "https://zoom.us/j/1", &d);
    CHECK_INT(d.target, WL_TO_MAC);
    CHECK_STR(d.bundle, "org.mozilla.firefox");
    wl_decide_openurl(&cfg, "http://example.org/", &d);
    CHECK_STR(d.bundle, "org.mozilla.firefox");
    wl_decide_openurl(&cfg, "x-apple.systempreferences:com.apple.preference.security", &d);
    CHECK_STR(d.bundle, "");
    wl_decide_openurl(&cfg, "tel:+1", &d);
    CHECK_STR(d.bundle, "com.apple.FaceTime");
    wl_config_free(&cfg);
}

static void test_example(const char *path) {
    size_t n;
    char *t = read_file(path, &n);
    CHECK(t != NULL);
    if (!t) return;
    char err[256];
    wl_config_defaults(&cfg);
    CHECK_INT(wl_config_parse(&cfg, t, n, err, sizeof err), 0);
    CHECK_STR(cfg.warnings, "");
    CHECK_INT(cfg.nrules, 5);
    free(t);
    wl_decision d;
    wl_decide(&cfg, "https://www.icloud.com/", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_MAC);
    CHECK_STR(d.bundle, "com.apple.Safari");
    wl_decide(&cfg, "https://accounts.example.com/o?redirect_uri=http%3a%2f%2flocalhost%3a8080", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_MAC);
    wl_decide(&cfg, "https://news.example.com/", 0, 1, &d);
    CHECK_INT(d.target, WL_TO_WINDOWS);
    wl_config_free(&cfg);
}

static void test_guard_and_load(const char *tmp) {
    char sup[1024];
    snprintf(sup, sizeof sup, "%s/link-test", tmp);
    mkdir(sup, 0700);
    char p[1100];
    snprintf(p, sizeof p, "%s/link-guard", sup);
    unlink(p);
    int64_t t0 = 1700000000000LL;
    CHECK_INT(wl_guard_check(sup, "https://a.example", t0, 15), 0);
    CHECK_INT(wl_guard_record(sup, "https://a.example", t0, 15), 0);
    CHECK_INT(wl_guard_check(sup, "https://a.example", t0 + 14000, 15), 1);
    CHECK_INT(wl_guard_check(sup, "https://a.example", t0 + 16000, 15), 0);
    CHECK_INT(wl_guard_check(sup, "https://b.example", t0 + 1000, 15), 0);
    CHECK_INT(wl_guard_check(sup, "https://a.example", t0 + 1000, 0), 0);   // guard disabled
    // the file holds no URL text and stays bounded
    for (int i = 0; i < 200; i++) {
        char k[64];
        snprintf(k, sizeof k, "https://n%d.example", i);
        wl_guard_record(sup, k, t0 + 1000 + i, 15);
    }
    size_t n;
    char *g = read_file(p, &n);
    CHECK(g != NULL);
    if (g) {
        CHECK(strstr(g, "example") == NULL);
        size_t lines = 0;
        for (size_t i = 0; i < n; i++) lines += g[i] == '\n';
        CHECK_INT(lines, 64);
        free(g);
    }
    CHECK_INT(wl_guard_check(sup, "https://n199.example", t0 + 2000, 15), 1);
    CHECK_INT(wl_guard_check(sup, "https://n0.example", t0 + 2000, 15), 0);   // pruned (bounded)
    // a garbage guard file is tolerated
    FILE *f = fopen(p, "w");
    fputs("garbage\n\n12 zz\n", f);
    fclose(f);
    CHECK_INT(wl_guard_check(sup, "x", t0, 15), 0);
    CHECK_INT(wl_guard_record(sup, "x", t0, 15), 0);
    CHECK_INT(wl_guard_check(sup, "x", t0, 15), 1);

    // wl_config_load: missing files = defaults; invalid rules = defaults + error; handlers merge.
    char err[256];
    snprintf(p, sizeof p, "%s/link-rules.json", sup);
    unlink(p);
    CHECK_INT(wl_config_load(&cfg, sup, err, sizeof err), 0);
    CHECK_INT(cfg.nrules, 0);
    wl_config_free(&cfg);
    f = fopen(p, "w");
    fputs("{\"rules\":[{\"host\":\"x.example\",\"action\":\"mac\"}],}", f);   // trailing comma
    fclose(f);
    CHECK(wl_config_load(&cfg, sup, err, sizeof err) != 0);
    CHECK_INT(cfg.nrules, 0);
    CHECK(err[0] != 0);
    wl_config_free(&cfg);
    f = fopen(p, "w");
    fputs("{\"mac_handlers\":{\"http\":\"org.mozilla.firefox\"}}", f);
    fclose(f);
    char hp[1100];
    snprintf(hp, sizeof hp, "%s/link-handlers.json", sup);
    f = fopen(hp, "w");
    fputs("{\"http\":\"com.google.Chrome\",\"mailto\":\"com.microsoft.Outlook\"}", f);
    fclose(f);
    CHECK_INT(wl_config_load(&cfg, sup, err, sizeof err), 0);
    wl_decision d;
    wl_decide(&cfg, "http://x/", 1, 1, &d);
    CHECK_STR(d.bundle, "org.mozilla.firefox");        // the rules file wins over saved handlers
    wl_decide_openurl(&cfg, "mailto:a@b", &d);
    CHECK_STR(d.bundle, "com.microsoft.Outlook");
    wl_config_free(&cfg);
    unlink(p);
    unlink(hp);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: test_link <fixtures dir> <example rules> <tmp>\n"); return 2; }
    test_url();
    test_defaults();
    test_cases(argv[1]);
    test_example(argv[2]);
    test_guard_and_load(argv[3]);
    return test_summary("test_link");
}
