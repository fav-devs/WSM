// Golden checks for the multi-resolution icon builder: sizes, entry formats, alpha, no halo,
// edge sharpness, and that the real Windows icon loader accepts every size.
#include "wsm/icon_builder.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace wsm::runtime;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { ++failures; std::cerr << "FAIL: " << msg << "  (" #cond ")\n"; } } while (0)

// A macOS-style squircle (superellipse n=5) covering ~80% of the canvas, flat colour, 1 px AA.
static IconImage make_master(int n, uint8_t r, uint8_t g, uint8_t b, bool shadow) {
    IconImage im; im.w = im.h = n; im.bgra.assign(static_cast<size_t>(n) * n * 4, 0);
    const double R = n * 0.4, c = n / 2.0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            double dx = std::fabs(x + 0.5 - c) / R, dy = std::fabs(y + 0.5 - c) / R;
            double d = std::pow(std::pow(dx, 5) + std::pow(dy, 5), 1.0 / 5);   // <1 inside
            double cov = std::clamp((1.0 - d) * R + 0.5, 0.0, 1.0);             // ~1px AA
            uint8_t* p = &im.bgra[(static_cast<size_t>(y) * n + x) * 4];
            if (cov > 0) { p[0] = b; p[1] = g; p[2] = r; p[3] = static_cast<uint8_t>(cov * 255 + 0.5); }
            else if (shadow) { double s = std::clamp(0.35 * (1.15 - d) / 0.15, 0.0, 0.35); if (s > 0) { p[0] = p[1] = p[2] = 0; p[3] = static_cast<uint8_t>(s * 255); } }
        }
    return im;
}

static double coverage(const IconImage& im) {
    double a = 0;
    for (size_t i = 0; i < static_cast<size_t>(im.w) * im.h; ++i) a += im.bgra[i * 4 + 3];
    return a / 255.0 / (static_cast<double>(im.w) * im.h);
}

int main() {
    const IconImage master = make_master(1024, 200, 30, 30, false);
    std::string png;
    CHECK(encode_png(master, png), "encode master");
    IconImage back;
    CHECK(decode_png(png, back) && back.w == 1024 && back.h == 1024, "png round trip");
    CHECK(back.bgra == master.bgra, "png round trip is lossless");

    std::string ico;
    CHECK(build_ico(master, ico), "build_ico");
    const auto sizes = ico_entry_sizes(ico);
    const std::vector<int> want = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
    CHECK(sizes == want, "ico has 16,20,24,32,40,48,64,96,128,256");

    // Entry formats: DIB (header size 40) below 64, PNG from 64.
    uint16_t n; std::memcpy(&n, ico.data() + 4, 2);
    for (uint16_t i = 0; i < n; ++i) {
        const char* e = ico.data() + 6 + 16 * i;
        uint32_t off; std::memcpy(&off, e + 12, 4);
        const bool is_png = std::memcmp(ico.data() + off + 1, "PNG", 3) == 0;
        CHECK(is_png == (sizes[i] >= kIcoPngFrom), "entry " + std::to_string(sizes[i]) + " format");
        if (!is_png) { uint32_t hs; std::memcpy(&hs, ico.data() + off, 4); CHECK(hs == 40, "DIB header"); }
    }

    const double src_cov = coverage(master);
    for (int s : {16, 20, 24, 32, 40, 48, 64, 96, 128, 256}) {
        IconImage im = resample_icon(master, s);
        CHECK(im.w == s && im.h == s, "size " + std::to_string(s));
        // corner is transparent, centre opaque
        CHECK(im.bgra[3] == 0, "corner transparent @" + std::to_string(s));
        CHECK(im.bgra[((static_cast<size_t>(s / 2) * s) + s / 2) * 4 + 3] == 255, "centre opaque @" + std::to_string(s));
        // area (alpha mass) preserved within 1.5%: no blooming or erosion
        CHECK(std::fabs(coverage(im) - src_cov) < 0.015, "alpha mass @" + std::to_string(s));
        // no halo: every visible pixel keeps the flat red of the artwork (dark or bright fringe would break this)
        int worst = 0;
        for (size_t i = 0; i < static_cast<size_t>(s) * s; ++i) {
            const uint8_t* p = &im.bgra[i * 4];
            if (p[3] < 24) continue;
            // 8-bit alpha quantisation makes the straight colour of faint pixels noisy; weigh the error by alpha.
            int e = std::max({std::abs(p[2] - 200), std::abs(p[1] - 30), std::abs(p[0] - 30)}) * p[3] / 255;
            worst = std::max(worst, e);
        }
        CHECK(worst <= 3, "no colour halo @" + std::to_string(s) + " worst=" + std::to_string(worst));
        // edge crispness: along the middle row the left edge goes 10%->90% alpha within 2 px
        int soft = 0;
        for (int x = 0; x < s / 2; ++x) { int a = im.bgra[((static_cast<size_t>(s / 2) * s) + x) * 4 + 3]; if (a > 25 && a < 230) ++soft; }
        CHECK(soft <= 2, "edge crisp @" + std::to_string(s) + " soft=" + std::to_string(soft));
    }

    // Soft shadow: colour channels stay premultiplication-safe (black shadow must not tint the fringe).
    {
        IconImage m2 = make_master(512, 240, 240, 240, true);
        IconImage im = resample_icon(m2, 32);
        int bright_dark_fringe = 0;
        for (size_t i = 0; i < 32u * 32u; ++i) {
            const uint8_t* p = &im.bgra[i * 4];
            if (p[3] > 0 && p[3] < 255 && p[2] > 250 && p[3] < 40) { ++bright_dark_fringe; std::cerr << "px " << i % 32 << "," << i / 32 << " a=" << int(p[3]) << " r=" << int(p[2]) << std::endl; }   // white at near-zero alpha next to black shadow
        }
        CHECK(bright_dark_fringe == 0, "shadow fringe has no bright halo");
    }

    // Real loader: the file must load at each system size and pick sensible entries.
    const auto path = std::filesystem::temp_directory_path() / ("wsm-icon-test-" + std::to_string(GetCurrentProcessId()) + ".ico");
    { std::ofstream o(path, std::ios::binary); o.write(ico.data(), static_cast<std::streamsize>(ico.size())); }
    for (int s : {16, 20, 24, 32, 40, 48, 64, 128, 256}) {
        HICON h = static_cast<HICON>(LoadImageW(nullptr, path.c_str(), IMAGE_ICON, s, s, LR_LOADFROMFILE));
        CHECK(h != nullptr, "LoadImage " + std::to_string(s));
        if (h) {
            ICONINFO ii{}; BITMAP bm{};
            GetIconInfo(h, &ii);
            GetObjectW(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof(bm), &bm);
            CHECK(bm.bmWidth == s, "loaded icon is exactly " + std::to_string(s) + " got " + std::to_string(bm.bmWidth));
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            DestroyIcon(h);
        }
    }
    std::filesystem::remove(path);

    // Manager variants: closest PNG >= requested.
    for (auto [req, got] : {std::pair{56, 64}, {64, 64}, {100, 128}, {112, 128}, {200, 256}, {256, 256}}) {
        IconImage v;
        CHECK(decode_png(ico_best_png(ico, req), v) && v.w == got, "ico_best_png(" + std::to_string(req) + ") -> " + std::to_string(got));
    }

    // A small master must not be rejected or crash; entries above it are skipped except 256.
    IconImage small = make_master(64, 10, 120, 200, false);
    std::string ico2;
    CHECK(build_ico(small, ico2), "small master builds");
    IconImage tiny; tiny.w = tiny.h = 8; tiny.bgra.assign(8 * 8 * 4, 255);
    CHECK(!build_ico(tiny, ico2), "tiny master rejected");

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "icon builder tests passed\n";
    return 0;
}
