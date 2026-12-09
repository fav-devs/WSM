// Measures what Desktop mode costs on THIS PC without a guest: process CPU time and render counts of the
// DesktopWindow while a synthetic 1920x1080 "screen" is static, plays full-screen video (60 uploads/s) or
// changes small areas. Not a CTest test: run it by hand (it opens a window for ~25 s).
#include "wsm/desktop_window.hpp"

#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <chrono>
#include <cstdio>
#include <vector>

using namespace wsm::runtime;

static double cpu_s() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto v = [](FILETIME f) { return ((static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7; };
    return v(k) + v(u);
}

int main(int argc, char** argv) {
    const bool fullscreen = argc > 1 && std::string(argv[1]) == "--fullscreen";
    timeBeginPeriod(1);                                  // Sleep(16) really sleeps ~16 ms
    constexpr int W = 1920, H = 1080;
    std::vector<uint8_t> frame(static_cast<size_t>(W) * H * 4);
    DesktopWindow win({});
    DesktopWindow::Options opt;
    opt.fullscreen = fullscreen; opt.capture_system_keys = false; opt.show_indicator = false;
    std::string err;
    if (!win.open(opt, err)) { std::printf("cannot open: %s\n", err.c_str()); return 1; }
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<uint8_t>(i * 31);
    win.upload(frame.data(), W, H, W * 4, 0, 0, W, H);
    Sleep(500);

    auto phase = [&](const char* name, int seconds, auto&& tick) {
        const auto info0 = win.info();
        const double c0 = cpu_s();
        const auto t0 = std::chrono::steady_clock::now();
        int n = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(seconds)) { tick(n++); }
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const double c = cpu_s() - c0;
        const auto info1 = win.info();
        std::printf("%-34s uploads %5llu  renders %5llu (%.0f/s)  process CPU %.1f %% of one core\n", name,
                    static_cast<unsigned long long>(info1.uploads - info0.uploads), static_cast<unsigned long long>(info1.frames_rendered - info0.frames_rendered),
                    (info1.frames_rendered - info0.frames_rendered) / wall, 100.0 * c / wall);
    };
    std::printf("adapter: %s, window %s\n", win.info().adapter.c_str(), fullscreen ? "fullscreen" : "windowed");
    phase("static desktop (no uploads)", 5, [&](int) { Sleep(100); });
    phase("clock/cursor: 200x100 at 10/s", 5, [&](int n) { frame[n % 1000] ^= 1; win.upload(frame.data(), W, H, W * 4, 100, 100, 200, 100); Sleep(100); });
    phase("window drag: 800x600 at 60/s", 5, [&](int n) { frame[n % 1000] ^= 1; win.upload(frame.data(), W, H, W * 4, 200, 200, 800, 600); Sleep(16); });
    phase("full-screen video, 1080p 60/s", 5, [&](int n) { frame[n % 1000] ^= 1; win.upload(frame.data(), W, H, W * 4, 0, 0, W, H); Sleep(16); });
    phase("full-screen, upload as fast as it goes", 3, [&](int n) { frame[n % 1000] ^= 1; win.upload(frame.data(), W, H, W * 4, 0, 0, W, H); });
    win.close();
    return 0;
}
