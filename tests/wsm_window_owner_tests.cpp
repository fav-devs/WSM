// Which Mac window a new streamed window belongs to (window_owner.hpp): sheets, dialogs and panels are
// owned by their window; menus, new document windows and other apps' windows are not.
#include "wsm/window_owner.hpp"

#include <cstdint>
#include <iostream>
#include <vector>

using wsm::runtime::owner::pick;
using wsm::runtime::owner::Win;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static Win win(uint32_t wid, uint32_t pid, int layer, int x, int y, int w, int h, int z) {
    Win v; v.wid = wid; v.pid = pid; v.layer = layer; v.x = x; v.y = y; v.w = w; v.h = h; v.z = z; return v;
}

int main(int, char**) {
    // Xcode Settings (900x640) and its Apple Account sign-in sheet, centred near its top.
    const Win settings = win(10, 500, 0, 200, 100, 900, 640, 1);
    const Win other_app = win(20, 600, 0, 150, 80, 1000, 700, 2);
    std::vector<Win> wins{settings, other_app};
    CHECK(pick(win(11, 500, 0, 450, 130, 400, 300, 3), wins) == 10);
    // The same sheet as a modal panel (layer 8): owned as well.
    CHECK(pick(win(11, 500, 8, 450, 130, 400, 300, 3), wins) == 10);
    // A sheet of another app's size and place is not ours to own.
    CHECK(pick(win(12, 700, 0, 450, 130, 400, 300, 3), wins) == 0);
    // Menus and popovers (non-app layers, or already shown as menus) are never owned.
    CHECK(pick(win(13, 500, 101, 450, 130, 200, 100, 3), wins) == 0);
    Win popup = win(14, 500, 0, 450, 130, 200, 100, 3); popup.menu = true;
    CHECK(pick(popup, wins) == 0);
    // A new document window cascaded over the first, the same size: a window of its own.
    CHECK(pick(win(15, 500, 0, 222, 122, 900, 640, 3), wins) == 0);
    // Smaller but in a corner (not centred on it): a window of its own too (a second, smaller document).
    CHECK(pick(win(16, 500, 0, 210, 110, 300, 200, 3), wins) == 0);
    // Centred but sticking out of it: not a sheet.
    CHECK(pick(win(17, 500, 0, 450, 60, 400, 300, 3), wins) == 0);
    // Centred, inside, but nearly as big (over 70% of its area): not a sheet.
    CHECK(pick(win(18, 500, 0, 230, 110, 840, 600, 3), wins) == 0);
    // A floating inspector outside every window of the app: the frontmost normal window owns it.
    Win doc2 = win(30, 500, 0, 1200, 100, 600, 500, 5);
    std::vector<Win> two{settings, doc2, other_app};
    CHECK(pick(win(31, 500, 3, 1900, 100, 250, 400, 6), two) == 30);
    // ... but the window under its centre wins over a frontmost one elsewhere.
    CHECK(pick(win(32, 500, 3, 400, 300, 250, 200, 6), two) == 10);
    // Panels of an app without a normal window: nothing to own them.
    CHECK(pick(win(33, 800, 8, 400, 300, 250, 200, 6), two) == 0);
    // A sheet on a sheet: the inner (frontmost) of the windows it lies in.
    Win sheet = win(11, 500, 0, 450, 130, 400, 300, 3); sheet.owner = 10;
    std::vector<Win> nested{settings, sheet};
    CHECK(pick(win(40, 500, 0, 550, 160, 200, 150, 4), nested) == 11);
    // Never a cycle: a window owned by the new one cannot become its owner.
    Win owned_by_new = win(50, 500, 0, 0, 0, 1600, 1000, 0); owned_by_new.owner = 51;
    CHECK(pick(win(51, 500, 0, 600, 400, 400, 200, 3), {owned_by_new}) == 0);
    // Panels never own: only normal-layer windows do.
    std::vector<Win> panels{win(60, 500, 3, 100, 100, 1000, 800, 1)};
    CHECK(pick(win(61, 500, 0, 450, 300, 300, 200, 2), panels) == 0);
    // Empty or degenerate windows.
    CHECK(pick(win(70, 500, 0, 450, 130, 0, 300, 3), wins) == 0);
    CHECK(pick(win(71, 500, 0, 450, 130, 400, 300, 3), {}) == 0);
    // Itself is not a candidate.
    CHECK(pick(settings, wins) == 0);

    // Modal: sheets/dialogs and modal panels block their owner; floating panels and unowned windows do not.
    CHECK(wsm::runtime::owner::modal(win(11, 500, 0, 450, 130, 400, 300, 3), 10));
    CHECK(wsm::runtime::owner::modal(win(11, 500, 8, 450, 130, 400, 300, 3), 10));
    CHECK(!wsm::runtime::owner::modal(win(31, 500, 3, 1900, 100, 250, 400, 6), 30));
    CHECK(!wsm::runtime::owner::modal(win(31, 500, 19, 1900, 100, 250, 400, 6), 30));
    CHECK(!wsm::runtime::owner::modal(win(11, 500, 0, 450, 130, 400, 300, 3), 0));
    Win menu = win(11, 500, 0, 450, 130, 400, 300, 3); menu.menu = true;
    CHECK(!wsm::runtime::owner::modal(menu, 10));

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "window owner: sheets, dialogs and panels owned by their window; menus, documents and other apps not.\n";
    return 0;
}
