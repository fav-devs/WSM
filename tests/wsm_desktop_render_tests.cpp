// Renders a synthetic "macOS screen" in a real DesktopWindow (windowed, on whatever GPU/WARP is there),
// reads the presented image back and checks the scale modes, the letterbox bars and that the BGRX 'X'
// byte is ignored. Skips (exit 0) when no window/device can be created (headless session).
#include "wsm/desktop_window.hpp"

#include <windows.h>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static bool px_is(const std::vector<uint8_t>& img, int w, int x, int y, uint8_t b, uint8_t g, uint8_t r) {
    const uint8_t* p = &img[(static_cast<size_t>(y) * w + x) * 4];
    return p[0] == b && p[1] == g && p[2] == r && p[3] == 255;
}

int main() {
    constexpr int SW = 160, SH = 90;
    std::vector<uint8_t> frame(static_cast<size_t>(SW) * SH * 4);
    for (int y = 0; y < SH; ++y)
        for (int x = 0; x < SW; ++x) {
            uint8_t* p = &frame[(static_cast<size_t>(y) * SW + x) * 4];
            if (x < SW / 2) { p[0] = 0; p[1] = 0; p[2] = 255; } else { p[0] = 0; p[1] = 255; p[2] = 0; }
            p[3] = 0;                                    // BGRX with X = 0: must not make anything transparent
        }

    int moves = 0;
    DesktopWindow::Callbacks cb;
    cb.on_pointer_move = [&](int, int) { ++moves; };
    DesktopWindow win(cb);
    DesktopWindow::Options opt;
    opt.fullscreen = false;
    opt.capture_system_keys = false;                     // no keyboard hook in a test
    opt.show_indicator = false;
    std::string err;
    if (!win.open(opt, err)) { std::cout << "skipped: " << err << "\n"; return 0; }
    CHECK(win.upload(frame.data(), SW, SH, SW * 4, 0, 0, SW, SH));

    for (auto mode : {desktop::ScaleMode::Fit, desktop::ScaleMode::Fill, desktop::ScaleMode::Integer, desktop::ScaleMode::Native}) {
        win.set_scale(mode);
        Sleep(150);
        std::vector<uint8_t> img;
        int w = 0, h = 0;
        CHECK(win.snapshot(img, w, h));
        if (img.empty()) continue;
        const auto d = desktop::compute_dest(w, h, SW, SH, mode);
        auto at = [&](float fx, float fy, int& x, int& y) { x = static_cast<int>(d.x + d.w * fx); y = static_cast<int>(d.y + d.h * fy); };
        int x, y;
        at(0.25f, 0.5f, x, y);
        if (x >= 0 && x < w && y >= 0 && y < h) CHECK(px_is(img, w, x, y, 0, 0, 255));      // left half: red
        at(0.75f, 0.5f, x, y);
        if (x >= 0 && x < w && y >= 0 && y < h) CHECK(px_is(img, w, x, y, 0, 255, 0));      // right half: green
        if (d.x >= 3) CHECK(px_is(img, w, 1, h / 2, 0, 0, 0));                              // pillarbox bar is black
        if (d.y >= 3) CHECK(px_is(img, w, w / 2, 1, 0, 0, 0));                              // letterbox bar is black
        std::cout << desktop::scale_name(mode) << ": client " << w << "x" << h << " dest " << d.x << "," << d.y << " " << d.w << "x" << d.h << "\n";
    }

    // A partial update lands where it should: a 20x10 white box at (10,20).
    std::vector<uint8_t> box(20 * 10 * 4, 255);
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 20; ++x) std::memcpy(&frame[(static_cast<size_t>(20 + y) * SW + 10 + x) * 4], &box[(static_cast<size_t>(y) * 20 + x) * 4], 4);
    win.set_scale(desktop::ScaleMode::Fit);
    CHECK(win.upload(frame.data(), SW, SH, SW * 4, 10, 20, 20, 10));
    { std::vector<uint8_t> img; int w = 0, h = 0;
      CHECK(win.snapshot(img, w, h));
      if (!img.empty()) {
          const auto d = desktop::compute_dest(w, h, SW, SH, desktop::ScaleMode::Fit);
          const int x = static_cast<int>(d.x + d.w * (20.0f / SW)), y = static_cast<int>(d.y + d.h * (25.0f / SH));
          CHECK(px_is(img, w, x, y, 255, 255, 255));
      } }
    // A new source size (VNC DesktopSize) needs a whole frame and is then drawn at the new aspect.
    std::vector<uint8_t> small(64 * 64 * 4, 0x80);
    CHECK(!win.upload(small.data(), 64, 64, 64 * 4, 0, 0, 10, 10));      // partial on a new size: refused
    CHECK(win.upload(small.data(), 64, 64, 64 * 4, 0, 0, 64, 64));
    CHECK(win.info().source_w == 64 && win.info().source_h == 64);
    // Idle: no uploads, no renders.
    Sleep(300);                                          // let the last render finish
    const auto frames0 = win.info().frames_rendered;
    Sleep(500);
    CHECK(win.info().frames_rendered == frames0);
    std::cout << "adapter: " << win.info().adapter << ", frames rendered " << win.info().frames_rendered << "\n";
    win.close();
    CHECK(!win.is_open());
    // Reopen works.
    CHECK(win.open(opt, err));
    win.close();

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "DesktopWindow: scale modes, letterbox bars, BGRX alpha, partial upload, resize of the source and idle verified.\n";
    return 0;
}
