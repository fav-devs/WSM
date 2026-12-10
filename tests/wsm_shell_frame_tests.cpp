#include "wsm/shell_frame.hpp"
#include <iostream>
using namespace wsm::runtime::frame;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    CHECK(backdrop_for(Kind::MainWindow, 22631, true) == Backdrop::Mica);
    CHECK(backdrop_for(Kind::Flyout, 26200, true) == Backdrop::Acrylic);
    CHECK(backdrop_for(Kind::MainWindow, 22000, true) == Backdrop::None);      // Windows 11 21H2: attribute not supported
    CHECK(backdrop_for(Kind::MainWindow, 19045, true) == Backdrop::None);      // Windows 10
    CHECK(backdrop_for(Kind::Flyout, 26200, false) == Backdrop::None);         // transparency effects off in Settings
    CHECK(backdrop_for(Kind::Opaque, 26200, true) == Backdrop::None);
    CHECK(title_colors(true).dark == TRUE && title_colors(true).caption == RGB(16, 18, 26));
    CHECK(title_colors(false).dark == FALSE && title_colors(false).caption == kColorDefault && title_colors(false).text == kColorDefault);
    CHECK(windows_build() >= 10000);
    // A real window accepts the attributes on this machine.
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"WsmFrameTest"; RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, wc.lpszClassName, L"t", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(w != nullptr);
    const Backdrop b = apply_frame(w, Kind::MainWindow);
    DWORD got = 0; const HRESULT hr = DwmGetWindowAttribute(w, 38, &got, sizeof(got));
    std::cout << "backdrop requested " << static_cast<int>(b) << ", DWM reports " << got << " (hr " << std::hex << hr << ")\n";
    if (b != Backdrop::None) CHECK(SUCCEEDED(hr) && got == static_cast<DWORD>(b));
    DestroyWindow(w);
    if (!failures) std::cout << "wsm_shell_frame_tests: all passed\n";
    return failures ? 1 : 0;
}
