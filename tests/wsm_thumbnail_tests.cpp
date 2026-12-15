#include "wsm/thumbnail.hpp"
#include <iostream>
using namespace wsm::compositor;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    { auto s = fit_thumbnail(1600, 1000, 200, 200); CHECK(s.w == 200 && s.h == 125); }
    { auto s = fit_thumbnail(1000, 1600, 200, 200); CHECK(s.w == 125 && s.h == 200); }
    { auto s = fit_thumbnail(100, 50, 400, 400); CHECK(s.w == 100 && s.h == 50); }                 // no enlarge
    { auto s = fit_thumbnail(100, 50, 400, 400, true); CHECK(s.w == 400 && s.h == 200); }
    { auto s = fit_thumbnail(0, 50, 400, 400); CHECK(s.w == 0 && s.h == 0); }
    { auto s = fit_thumbnail(10000, 1, 100, 100); CHECK(s.w == 100 && s.h == 1); }                  // never zero
    // 4x4 synthetic frame: left half blue, right half red -> 2x2 keeps the halves, 1x1 averages
    std::vector<uint8_t> f(4 * 4 * 4);
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) { uint8_t* p = &f[(y * 4 + x) * 4]; p[0] = x < 2 ? 255 : 0; p[1] = 0; p[2] = x < 2 ? 0 : 255; p[3] = 7; }
    { auto o = resample_bgra(f.data(), 4, 4, 16, 2, 2); CHECK(o.size() == 16 && o[0] == 255 && o[2] == 0 && o[4] == 0 && o[6] == 255 && o[3] == 255 && o[7] == 255); }
    { auto o = resample_bgra(f.data(), 4, 4, 16, 1, 1); CHECK(o.size() == 4 && o[0] == 127 && o[2] == 127); }
    { auto o = resample_bgra(f.data(), 4, 4, 16, 4, 4); CHECK(o[0] == 255 && o[(3) * 4 + 2] == 255); }   // same size copies
    { auto o = resample_bgra(f.data(), 4, 4, 16, 8, 8); CHECK(o.size() == 8 * 8 * 4 && o[0] == 255 && o[(7) * 4 + 2] == 255); }  // upscale
    { std::vector<uint8_t> padded(4 * 32, 9); auto o = resample_bgra(padded.data(), 2, 4, 32, 1, 1); CHECK(o[0] == 9); }          // stride > width*4
    { std::vector<uint8_t> img(2 * 2 * 4, 200); auto o = letterbox_bgra(img, 2, 2, 6, 4);
      CHECK(o.size() == 6 * 4 * 4 && o[0] == 0x20 && o[3] == 255 && o[(1 * 6 + 2) * 4] == 200 && o[(2 * 6 + 3) * 4] == 200 && o[(1 * 6 + 4) * 4] == 0x20); }   // centred at x 2..3, y 1..2
    { auto o = letterbox_bgra({}, 0, 0, 3, 3); CHECK(o.size() == 36 && o[0] == 0x20); }
    CHECK(resample_bgra(nullptr, 4, 4, 16, 2, 2).empty());
    if (!failures) std::cout << "wsm_thumbnail_tests: all passed\n";
    return failures ? 1 : 0;
}
