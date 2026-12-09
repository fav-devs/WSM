// Real RegisterHotKey round trip (no VM): registers an unusual chord, checks conflict reporting between two
// registrations and that a synthesized key press reaches the callback.
#include "wsm/hotkey_manager.hpp"
#include <cstdio>
#include <iostream>
using namespace wsm::runtime::hotkeys;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static void key(WORD vk, bool up) { INPUT i{}; i.type = INPUT_KEYBOARD; i.ki.wVk = vk; i.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0; SendInput(1, &i, sizeof(i)); }
static int palette_shot(const char* out) {      // opens the launcher palette with fake apps and saves a screenshot of it
    HotkeyManager m;
    HotkeyManager::Callbacks cb;
    cb.list_apps = [] { return std::vector<AppEntry>{{"1", "Safari"}, {"2", "Xcode"}, {"3", "Final Cut Pro"}, {"4", "Logic Pro"}, {"5", "TextEdit"}, {"6", "Terminal"}}; };
    m.start(cb);
    m.set(Action::Launcher, "Ctrl+Alt+Shift+F10");
    key(VK_CONTROL, false); key(VK_MENU, false); key(VK_SHIFT, false); key(VK_F10, false); key(VK_F10, true);
    key(VK_SHIFT, true); key(VK_MENU, true); key(VK_CONTROL, true);
    HWND w = nullptr;
    for (int i = 0; i < 100 && !w; ++i) { Sleep(50); w = FindWindowW(L"WSM.Launcher", nullptr); }
    if (!w) { std::cerr << "palette did not open\n"; return 1; }
    Sleep(800);
    RECT r{}; GetWindowRect(w, &r);
    const int W = r.right - r.left, H = r.bottom - r.top;
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, W, H); SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, W, H, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint32_t> px(static_cast<size_t>(W) * H);
    GetDIBits(mem, bmp, 0, H, px.data(), &bi, DIB_RGB_COLORS);
    BITMAPFILEHEADER fh{}; fh.bfType = 0x4d42; fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER); fh.bfSize = fh.bfOffBits + static_cast<DWORD>(px.size() * 4);
    FILE* f = fopen(out, "wb"); if (f) { fwrite(&fh, sizeof(fh), 1, f); fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f); fwrite(px.data(), 4, px.size(), f); fclose(f); }
    DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
    std::cout << "palette " << W << "x" << H << " saved\n";
    return 0;
}
int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--palette") return palette_shot(argv[2]);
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
