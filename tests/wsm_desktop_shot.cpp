// Manual evidence tool (not a test): shows a raw BGRX frame (e.g. grabbed from QEMU's VNC) in a real DesktopWindow with a
// chosen filter / monitor / scale, writes the presented image (swap-chain read-back) as a .bmp and keeps the window up for
// `hold_ms` so the real screen can be captured too.
//   wsm_desktop_shot <frame.bgrx> <w> <h> <monitor> <filter> <sharpen> <scale> <out.bmp> [hold_ms] [toolbar] [windowed]
#include "wsm/desktop_window.hpp"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace wsm::runtime;

int main(int argc, char** argv) {
    if (argc < 9) { std::cerr << "usage: wsm_desktop_shot frame.bgrx w h monitor filter sharpen scale out.bmp [hold_ms] [toolbar] [windowed]\n"; return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<uint8_t> frame((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const int w = std::atoi(argv[2]), h = std::atoi(argv[3]);
    if (frame.size() < static_cast<size_t>(w) * h * 4) { std::cerr << "frame too small\n"; return 2; }
    DesktopWindow::Options o;
    o.monitor = std::atoi(argv[4]);
    if (!desktop::parse_filter(argv[5], o.filter)) { std::cerr << "bad filter\n"; return 2; }
    o.sharpen = static_cast<float>(std::atof(argv[6]));
    if (!desktop::parse_scale(argv[7], o.scale)) { std::cerr << "bad scale\n"; return 2; }
    const int hold = argc > 9 ? std::atoi(argv[9]) : 1500;
    const bool toolbar = argc > 10 && std::string(argv[10]) == "toolbar";
    o.fullscreen = !(argc > 11 && std::string(argv[11]) == "windowed");
    o.capture_system_keys = false;
    o.show_indicator = toolbar;                  // the entry hint is part of what we want to see in the toolbar shot
    DesktopWindow::Callbacks cb;
    DesktopWindow win(cb);
    std::string err;
    if (!win.open(o, err)) { std::cerr << "open: " << err << "\n"; return 1; }
    win.upload(frame.data(), w, h, static_cast<size_t>(w) * 4, 0, 0, w, h);
    Sleep(600);
    if (toolbar) { win.show_toolbar(true); Sleep(600); }
    std::vector<uint8_t> img;
    int iw = 0, ih = 0;
    if (!win.snapshot(img, iw, ih)) { std::cerr << "snapshot failed\n"; return 1; }
    const auto i = win.info();
    std::cout << "client " << iw << "x" << ih << " dest " << i.dest_w << "x" << i.dest_h << " filter " << desktop::filter_name(i.filter_used)
              << " sharpen " << i.sharpen << " gpu " << i.adapter << " hq " << i.hq_filters << "\n";
    BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(sizeof(fh) + sizeof(BITMAPINFOHEADER) + img.size()), 0, 0, sizeof(fh) + sizeof(BITMAPINFOHEADER)};
    BITMAPINFOHEADER bi{sizeof(bi), iw, -ih, 1, 32, BI_RGB, static_cast<DWORD>(img.size()), 0, 0, 0, 0};
    std::ofstream out(argv[8], std::ios::binary);
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
    out.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
    out.close();
    Sleep(hold);
    win.close();
    return 0;
}
