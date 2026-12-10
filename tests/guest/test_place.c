// wsm_winshot PLACE: argument parsing and the frame match that finds the AX window of a CGWindowID.
#include "wsm_test.h"
#include "../../src/wsm-guest-agent/common/wsm_place.h"

static int parse(const char *a, const char *b, const char *c, const char *d, const char *e, wsm_place_req *r) {
    const char *argv[5] = {a, b, c, d, e};
    return wsm_place_parse(argv, 5, r);
}

static void test_parse(void) {
    wsm_place_req r;
    CHECK_INT(parse("1234", "0", "30", "800", "600", &r), 0);
    CHECK_INT(r.wid, 1234); CHECK_INT(r.x, 0); CHECK_INT(r.y, 30); CHECK_INT(r.w, 800); CHECK_INT(r.h, 600);
    CHECK_INT(parse("7", "-120", "-5", "1", "1", &r), 0);           // negative origins (left of / above the screen)
    CHECK_INT(r.x, -120); CHECK_INT(r.y, -5);
    CHECK_INT(parse("0", "0", "0", "10", "10", &r), -1);            // no window 0
    CHECK_INT(parse("-3", "0", "0", "10", "10", &r), -1);
    CHECK_INT(parse("5", "0", "0", "0", "10", &r), -1);             // empty size
    CHECK_INT(parse("5", "0", "0", "10", "-1", &r), -1);
    CHECK_INT(parse("5", "40000", "0", "10", "10", &r), -1);        // out of range
    CHECK_INT(parse("5", "0", "0", "10", "99999", &r), -1);
    CHECK_INT(parse("5", "1.5", "0", "10", "10", &r), -1);          // integers only
    CHECK_INT(parse("5", "0x10", "0", "10", "10", &r), -1);
    CHECK_INT(parse("5", "", "0", "10", "10", &r), -1);
    CHECK_INT(parse("5", "-", "0", "10", "10", &r), -1);
    CHECK_INT(parse("5", " 1", "0", "10", "10", &r), -1);
    CHECK_INT(parse("99999999999", "0", "0", "10", "10", &r), -1);  // too long
    CHECK_INT(parse("5", "0", "0", "10", NULL, &r), -1);
    const char *four[4] = {"5", "0", "0", "10"};
    CHECK_INT(wsm_place_parse(four, 4, &r), -1);
}

static void test_match(void) {
    const wsm_place_rect want = {100, 80, 640, 480};
    wsm_place_rect c[4] = {{0, 25, 1280, 775}, {100, 80, 640, 480}, {300, 300, 200, 100}, {0, 0, 0, 0}};
    CHECK_INT(wsm_place_match(c, 3, want), 1);
    // AX reports fractional points; within the tolerance still matches.
    c[1] = (wsm_place_rect){100.5, 79, 641, 481};
    CHECK_INT(wsm_place_match(c, 3, want), 1);
    // Off by more than the tolerance on one edge: not the window.
    c[1] = (wsm_place_rect){100, 80, 646, 480};
    CHECK_INT(wsm_place_match(c, 3, want), -1);
    // Two candidates: the closer one wins.
    c[1] = (wsm_place_rect){101, 81, 640, 480};
    c[2] = (wsm_place_rect){100, 80, 640, 480};
    CHECK_INT(wsm_place_match(c, 3, want), 2);
    // Two identical frames (stacked same-size windows): ambiguous, nothing is moved.
    c[1] = (wsm_place_rect){100, 80, 640, 480};
    CHECK_INT(wsm_place_match(c, 3, want), -1);
    // A later, worse match does not make it ambiguous.
    wsm_place_rect d[3] = {{100, 80, 640, 480}, {102, 82, 640, 480}, {101, 80, 640, 480}};
    CHECK_INT(wsm_place_match(d, 3, want), 0);
    // A better match after an equal pair resolves the tie.
    wsm_place_rect e[3] = {{101, 80, 640, 480}, {100, 81, 640, 480}, {100, 80, 640, 480}};
    CHECK_INT(wsm_place_match(e, 3, want), 2);
    CHECK_INT(wsm_place_match(c, 0, want), -1);
}

static void test_round(void) {
    CHECK_INT(wsm_place_round(10.4), 10);
    CHECK_INT(wsm_place_round(10.5), 11);
    CHECK_INT(wsm_place_round(-10.5), -11);
    CHECK_INT(wsm_place_round(-0.2), 0);
}

int main(void) {
    test_parse();
    test_match();
    test_round();
    return test_summary("test_place");
}
