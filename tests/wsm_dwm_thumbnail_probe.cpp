// DWM thumbnail probe (no Mac, no VM): a compositor window (WS_EX_NOREDIRECTIONBITMAP + DirectComposition swap
// chain) is fed a synthetic four-colour frame. A second window then asks DWM for a thumbnail of it with
// DwmRegisterThumbnail (the same source the taskbar and Alt+Tab use) and the screen is read back.
// Without iconic bitmaps DWM draws that thumbnail blank/black; with them the four colours must show.
//   wsm_dwm_thumbnail_probe [out.bmp [--minimized]]     (env WSM_NO_ICONIC=1: the old behaviour, for comparison)
#include "wsm/compositor.hpp"
#include <windows.h>
#include <dwmapi.h>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static LRESULT CALLBACK probe_proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
static void pump(int ms) { const DWORD end = GetTickCount() + ms; MSG m; while (GetTickCount() < end) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(10); } }
static bool near_color(uint32_t bgr, int r, int g, int b, int tol = 40) {
    return std::abs(int(bgr & 0xff) - b) <= tol && std::abs(int((bgr >> 8) & 0xff) - g) <= tol && std::abs(int((bgr >> 16) & 0xff) - r) <= tol;
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    using namespace wsm::compositor;
    RootlessCompositor compositor;
    std::string error;
    CHECK(compositor.start({}, error));
    compositor.set_iconic_thumbnails(!GetEnvironmentVariableW(L"WSM_NO_ICONIC", nullptr, 0));
    const std::string title = "WSM thumbnail probe source " + std::to_string(GetCurrentProcessId());
    wsm::proto::WindowDescriptor d{};
    d.window_id = 501; d.pid = GetCurrentProcessId(); d.visible = 1; d.style_flags = 1u << 3; d.bounds = {600, 120, 800, 600};
    CHECK(compositor.create_or_update_window(d, title));
    HWND src = nullptr;
    for (int i = 0; i < 100 && !src; ++i) { Sleep(10); src = FindWindowA("WsmRootlessWindowClass", title.c_str()); }
    CHECK(src != nullptr);
    if (!src) return 1;
    // BGRA: top-left red, top-right green, bottom-left blue, bottom-right yellow
    std::vector<uint32_t> px(800 * 600);
    for (int y = 0; y < 600; ++y) for (int x = 0; x < 800; ++x)
        px[y * 800 + x] = (y < 300 ? (x < 400 ? 0xffff0000u : 0xff00ff00u) : (x < 400 ? 0xff0000ffu : 0xffffff00u));
    CHECK(compositor.present_bgra_frame(501, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(px.data())));

    WNDCLASSW wc{}; wc.lpfnWndProc = probe_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"WsmThumbProbe"; wc.hbrBackground = CreateSolidBrush(RGB(255, 0, 255));
    RegisterClassW(&wc);
    HWND dest = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"probe", WS_POPUP | WS_VISIBLE, 40, 120, 480, 360, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(dest != nullptr);
    const bool minimized = argc > 2 && std::string(argv[2]) == "--minimized";
    if (minimized) ShowWindow(src, SW_SHOWMINNOACTIVE);       // taskbar and Alt+Tab show minimized windows from their last frame
    pump(500);
    HTHUMBNAIL thumb = nullptr;
    CHECK(SUCCEEDED(DwmRegisterThumbnail(dest, src, &thumb)));
    DWM_THUMBNAIL_PROPERTIES props{}; props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
    props.rcDestination = {0, 0, 480, 360}; props.fVisible = TRUE; props.opacity = 255;
    CHECK(SUCCEEDED(DwmUpdateThumbnailProperties(thumb, &props)));
    SIZE srcsz{}; DwmQueryThumbnailSourceSize(thumb, &srcsz);
    { RECT wr{}; GetWindowRect(src, &wr); std::cout << "source window rect " << wr.right - wr.left << "x" << wr.bottom - wr.top << std::endl; }
    std::cout << "DWM reports thumbnail source size " << srcsz.cx << "x" << srcsz.cy << "\n";
    pump(1500);

    RECT r{}; GetWindowRect(dest, &r);
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, 480, 360);
    SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, 480, 360, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = 480; bi.bmiHeader.biHeight = -360; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint32_t> shot(480 * 360);
    GetDIBits(mem, bmp, 0, 360, shot.data(), &bi, DIB_RGB_COLORS);
    auto at = [&](int x, int y) { return shot[y * 480 + x] & 0xffffff; };
    const uint32_t tl = at(120, 90), tr = at(360, 90), bl = at(120, 270), br = at(360, 270);
    std::printf("thumbnail pixels  TL=%06x TR=%06x BL=%06x BR=%06x (BGR)\n", tl, tr, bl, br);
    CHECK(near_color(tl, 255, 0, 0)); CHECK(near_color(tr, 0, 255, 0)); CHECK(near_color(bl, 0, 0, 255)); CHECK(near_color(br, 255, 255, 0));
    if (argc > 1) {      // evidence image
        BITMAPFILEHEADER fh{}; fh.bfType = 0x4d42; fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER); fh.bfSize = fh.bfOffBits + 480 * 360 * 4;
        BITMAPINFOHEADER ih = bi.bmiHeader; ih.biHeight = -360;
        FILE* f = fopen(argv[1], "wb"); if (f) { fwrite(&fh, sizeof(fh), 1, f); fwrite(&ih, sizeof(ih), 1, f); fwrite(shot.data(), 4, shot.size(), f); fclose(f); }
    }
    DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
    DwmUnregisterThumbnail(thumb); DestroyWindow(dest); compositor.stop();
    if (!failures) std::cout << "wsm_dwm_thumbnail_probe: thumbnail shows the frame\n";
    return failures ? 1 : 0;
}
