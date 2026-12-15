// Fractional-DPI probe (no Mac): a synthetic 400x300 frame (a hard vertical edge and a pattern of 1 px lines) is shown at
// 150 % by the real compositor, once with DirectComposition's bilinear scaling and once with the native-pixel bicubic pass,
// and the screen is read back. Prints the edge width and the line contrast of both; the bicubic pass must not be blurrier.
//   wsm_dpi_probe [out-prefix]      writes <prefix>-linear.bmp and <prefix>-native.bmp
#include "wsm/compositor.hpp"
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>
#pragma comment(lib, "gdi32.lib")

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static void pump(int ms) { const DWORD end = GetTickCount() + ms; MSG m; while (GetTickCount() < end) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(10); } }

struct Result { double edge_width = 0, contrast = 0; bool native = false; int nw = 0, nh = 0; };

static Result run(bool native, const char* bmp_out) {
    using namespace wsm::compositor;
    Result res;
    RootlessCompositor c;
    std::string error;
    c.set_ui_scale(1.5f);
    c.set_native_resample(native);
    CHECK(c.start({}, error));
    c.set_ui_scale(1.5f);
    const std::string title = std::string("WSM dpi probe ") + (native ? "native " : "linear ") + std::to_string(GetCurrentProcessId());
    wsm::proto::WindowDescriptor d{};
    d.window_id = 601; d.pid = GetCurrentProcessId(); d.visible = 1; d.style_flags = 1u << 3; d.bounds = {100, 100, 400, 300};
    CHECK(c.create_or_update_window(d, title));
    HWND w = nullptr;
    for (int i = 0; i < 100 && !w; ++i) { Sleep(10); w = FindWindowA("WsmRootlessWindowClass", title.c_str()); }
    CHECK(w != nullptr);
    if (!w) return res;
    SetWindowPos(w, HWND_TOPMOST, 100, 100, 600, 450, SWP_NOACTIVATE);
    std::vector<uint32_t> px(400 * 300);
    for (int y = 0; y < 300; ++y) for (int x = 0; x < 400; ++x) {
        uint32_t v = x < 200 ? 0xffffffffu : 0xff000000u;                         // hard edge at x = 200 (lower half)
        if (y < 100) v = (x % 2 == 0) ? 0xffffffffu : 0xff000000u;                // 1 px lines (upper third)
        px[y * 400 + x] = v;
    }
    CHECK(c.present_bgra_frame(601, 400, 300, 400 * 4, reinterpret_cast<uint8_t*>(px.data())));
    pump(1200);
    CHECK(c.present_bgra_frame(601, 400, 300, 400 * 4, reinterpret_cast<uint8_t*>(px.data())));
    pump(600);
    res.native = c.window_native_info(601, res.nw, res.nh, *new int, *new int);
    RECT r{}; GetWindowRect(w, &r);
    const int W = r.right - r.left, H = r.bottom - r.top;
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, W, H); SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, W, H, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint32_t> shot(static_cast<size_t>(W) * H);
    GetDIBits(mem, bmp, 0, H, shot.data(), &bi, DIB_RGB_COLORS);
    auto lum = [&](int x, int y) { return static_cast<int>(shot[static_cast<size_t>(y) * W + x] & 0xff); };
    // edge: row at y = 1.5 * 200 = 300 (lower half), columns around x = 1.5 * 200 = 300; count pixels that are neither white nor black
    int mid = 0; for (int x = 280; x < 320; ++x) { const int l = lum(x, 300); if (l > 24 && l < 231) ++mid; }
    res.edge_width = mid;
    // lines: row y = 1.5 * 50 = 75, columns 30..270: contrast = max - min, averaged over 16 px windows (min of the windows' contrast)
    double worst = 255;
    for (int x0 = 30; x0 < 250; x0 += 16) { int lo = 255, hi = 0; for (int x = x0; x < x0 + 16; ++x) { lo = std::min(lo, lum(x, 75)); hi = std::max(hi, lum(x, 75)); } worst = std::min(worst, static_cast<double>(hi - lo)); }
    res.contrast = worst;
    if (bmp_out) {
        BITMAPFILEHEADER fh{}; fh.bfType = 0x4d42; fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER); fh.bfSize = fh.bfOffBits + static_cast<DWORD>(shot.size() * 4);
        FILE* f = fopen(bmp_out, "wb"); if (f) { fwrite(&fh, sizeof(fh), 1, f); fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f); fwrite(shot.data(), 4, shot.size(), f); fclose(f); }
    }
    DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
    c.stop();
    return res;
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::string prefix = argc > 1 ? argv[1] : "";
    const auto lin = run(false, prefix.empty() ? nullptr : (prefix + "-linear.bmp").c_str());
    const auto nat = run(true, prefix.empty() ? nullptr : (prefix + "-native.bmp").c_str());
    std::printf("bilinear (DComp): edge transition %.0f px, worst 1px-line contrast %.0f / 255\n", lin.edge_width, lin.contrast);
    std::printf("native bicubic  : edge transition %.0f px, worst 1px-line contrast %.0f / 255, swap chain %dx%d\n", nat.edge_width, nat.contrast, nat.nw, nat.nh);
    CHECK(!lin.native);
    CHECK(nat.native && nat.nw == 600 && nat.nh == 450);
    CHECK(nat.edge_width <= lin.edge_width);
    CHECK(nat.contrast >= lin.contrast);
    if (!failures) std::cout << "wsm_dpi_probe: native pass is at least as sharp\n";
    return failures ? 1 : 0;
}
