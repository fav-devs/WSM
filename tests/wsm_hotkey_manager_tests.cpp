// Real RegisterHotKey round trip (no VM): registers an unusual chord, checks conflict reporting between two
// registrations and that a synthesized key press reaches the callback.
#include "wsm/hotkey_manager.hpp"
#include <iostream>
using namespace wsm::runtime::hotkeys;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static void key(WORD vk, bool up) { INPUT i{}; i.type = INPUT_KEYBOARD; i.ki.wVk = vk; i.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0; SendInput(1, &i, sizeof(i)); }
int main() {
    std::atomic<int> fired{0};
    HotkeyManager a, b;
    HotkeyManager::Callbacks cb; cb.on_action = [&](Action) { ++fired; };
    a.start(cb); b.start({});
    a.set(Action::ShowHide, "Ctrl+Alt+Shift+F11");
    CHECK(a.status(Action::ShowHide) == "ok");
    b.set(Action::PauseResume, "Ctrl+Alt+Shift+F11");
    CHECK(b.status(Action::PauseResume).find("another program") != std::string::npos);
    b.set(Action::PauseResume, "nonsense");
    CHECK(b.status(Action::PauseResume).find("not a hotkey") != std::string::npos);
    b.set(Action::PauseResume, "");
    CHECK(b.status(Action::PauseResume) == "off");
    key(VK_CONTROL, false); key(VK_MENU, false); key(VK_SHIFT, false); key(VK_F11, false); key(VK_F11, true);
    key(VK_SHIFT, true); key(VK_MENU, true); key(VK_CONTROL, true);
    for (int i = 0; i < 50 && !fired; ++i) Sleep(50);
    CHECK(fired == 1);
    a.set(Action::ShowHide, "");
    CHECK(a.status(Action::ShowHide) == "off");
    if (!failures) std::cout << "wsm_hotkey_manager_tests: all passed\n";
    return failures ? 1 : 0;
}
