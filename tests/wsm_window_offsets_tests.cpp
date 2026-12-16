// Per-window offsets between Windows and Mac windows (window_offsets.hpp): moving one window of an app
// leaves its other windows where they are; sheets line up with their window; menus follow the window
// the user works in.
#include "wsm/window_offsets.hpp"

#include <iostream>

using namespace wsm::runtime::offsets;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main(int, char**) {
    Book b;
    // Nothing known for a new app: the caller places its first window.
    CHECK(!b.get(1, 100, 0, true));
    b.set_app(100, {0, 40});
    CHECK(b.get(1, 100, 0, true) == Off(0, 40));          // the first window adopts the app's offset
    CHECK(b.get(2, 100, 0, true) == Off(0, 40));          // so does a second one, when it appears
    // The user moves window 1 on Windows: window 2 stays where it is.
    b.set(1, 100, {300, 90}, true);
    CHECK(b.get(1, 100, 0, true) == Off(300, 90));
    CHECK(b.get(2, 100, 0, true) == Off(0, 40));
    // New windows and menus of the app go where the user last worked: window 1.
    CHECK(b.get(3, 100, 0, true) == Off(300, 90));
    CHECK(b.get(50, 100, 0, false) == Off(300, 90));      // a menu
    CHECK(b.windows() == 3);                               // menus keep no offset of their own
    // Focusing window 2 moves the app's offset (menus open at window 2 now).
    b.focus(2);
    CHECK(b.get(51, 100, 0, false) == Off(0, 40));
    // A sheet takes its owner's offset, whatever the app's.
    CHECK(b.get(10, 100, 1, true) == Off(300, 90));
    b.set(1, 100, {320, 100}, true);                       // the owner moves...
    b.set(10, 100, {320, 100}, true);                      // ...and the caller moves its owned windows along
    CHECK(b.get(10, 100, 1, true) == Off(320, 100));
    // A sheet whose owner has no offset yet: the app's.
    b.focus(2);
    CHECK(b.get(11, 100, 99, true) == Off(0, 40));
    // Other apps are separate.
    CHECK(!b.get(7, 200, 0, true));
    CHECK(!b.get(52, 200, 0, false));
    b.set_app(200, {-10, 0});
    CHECK(b.get(7, 200, 0, true) == Off(-10, 0));
    CHECK(b.get(3, 100, 0, true) == Off(300, 90));        // app 100's windows untouched
    // A closed window is forgotten; an app that quit forgets everything.
    b.forget(2);
    b.set_app(100, {5, 5});
    CHECK(b.get(2, 100, 0, true) == Off(5, 5));           // reappearing id: a fresh adoption
    b.forget_app(100);
    CHECK(!b.app(100));
    CHECK(!b.get(1, 100, 0, true));
    CHECK(b.windows() == 1);                               // only app 200's window is left

    {
        // The canvas display moves Mac windows by itself: the Windows window stays put (host = runtime + offset).
        Book c;
        c.set(1, 300, {10, 20}, true);                     // window 1 (app 300 follows it)
        c.set(2, 300, {50, 60}, true);                     // window 2 moved last: the app's offset is 2's
        CHECK(c.shift(1, 2560, 100));                      // window 1 moved +2560,+100 on the Mac
        CHECK(c.get(1, 300, 0, true) == Off(10 - 2560, 20 - 100));
        CHECK(c.app(300) == Off(50, 60));                  // not window 1's: unchanged
        CHECK(c.shift(2, 2600, 31));
        CHECK(c.app(300) == Off(50 - 2600, 60 - 31));      // it was window 2's: follows
        CHECK(!c.shift(9, 1, 1));                          // no own offset: nothing changes
        CHECK(c.windows() == 2);
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "window offsets: per window, sheets with their window, menus with the active window.\n";
    return 0;
}
