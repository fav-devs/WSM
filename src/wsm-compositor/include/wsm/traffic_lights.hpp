// The three Mac traffic lights of a window, drawn by the host over the captured title bar (docs/window-mode-path.md Q3).
// Pure: hit-testing from the Accessibility rects, the action -> guest command mapping, and a CPU rasteriser for the discs
// and their hover glyphs. The compositor owns the DirectComposition visual; nothing here touches Win32.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::lights {

enum Light { kNone = -1, kClose = 0, kMin = 1, kZoom = 2 };

struct Rect { int x = 0, y = 0, w = 0, h = 0; };

// Rects in window-local runtime points (the frame's top-left corner is 0,0), as the guest's CHROME line gives them.
struct Lights {
    bool valid = false;     // false: the window has no AX buttons (Electron, Catalyst, old helper): nothing is drawn or intercepted
    bool active = false;    // the Mac window is the key window of the frontmost app (coloured; otherwise grey)
    Rect r[3];
    bool operator==(const Lights& o) const {
        if (valid != o.valid || active != o.active) return false;
        for (int i = 0; i < 3; ++i)
            if (r[i].x != o.r[i].x || r[i].y != o.r[i].y || r[i].w != o.r[i].w || r[i].h != o.r[i].h) return false;
        return true;
    }
};

// A button needs a real rect to be usable.
inline bool usable(const Rect& r) { return r.w >= 4 && r.h >= 4 && r.w <= 64 && r.h <= 64; }

// All three buttons present and sane.
inline bool complete(const Lights& l) { return l.valid && usable(l.r[0]) && usable(l.r[1]) && usable(l.r[2]); }

// Which light the point is on. The hit area is the disc grown by 3 points (the discs are 7 apart on a 23 pitch),
// and the nearest centre wins where two areas meet.
inline Light hit(const Lights& l, int x, int y) {
    if (!complete(l)) return kNone;
    Light best = kNone;
    double best_d = 1e18;
    for (int i = 0; i < 3; ++i) {
        const double cx = l.r[i].x + l.r[i].w / 2.0, cy = l.r[i].y + l.r[i].h / 2.0;
        const double rad = std::max(l.r[i].w, l.r[i].h) / 2.0 + 3.0;
        const double d = (x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy);
        if (d <= rad * rad && d < best_d) { best_d = d; best = static_cast<Light>(i); }
    }
    return best;
}

// What the guest is asked for a click on a light: red closes, yellow minimises (the host also minimises its own window).
// Green stays Windows' maximize / Snap Layouts, so it has no guest command. Empty = none.
inline std::string command_for(Light light, uint32_t wid) {
    if (wid == 0) return {};
    if (light == kClose) return "WINBTN " + std::to_string(wid) + " close";
    if (light == kMin) return "WINBTN " + std::to_string(wid) + " min";
    return {};
}
// The Windows window came back from the taskbar: the Mac window comes back too.
inline std::string restore_command(uint32_t wid) { return wid ? "WINBTN " + std::to_string(wid) + " restore" : std::string(); }

// ---- rasteriser ----

struct State {
    bool group_hover = false;   // the pointer is over any of the three: all show their glyph
    Light pressed = kNone;
};

// The bounding box of the three discs (plus 1 point for the edge), in window-local points.
inline Rect bounds(const Lights& l) {
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
    for (int i = 0; i < 3; ++i) {
        x0 = std::min(x0, l.r[i].x); y0 = std::min(y0, l.r[i].y);
        x1 = std::max(x1, l.r[i].x + l.r[i].w); y1 = std::max(y1, l.r[i].y + l.r[i].h);
    }
    return {x0 - 1, y0 - 1, x1 - x0 + 2, y1 - y0 + 2};
}

namespace detail {
inline uint32_t premul(uint32_t rgb, double a) {   // rgb 0xRRGGBB, coverage a -> 0xAARRGGBB premultiplied (BGRA in memory)
    const int A = std::clamp(static_cast<int>(std::lround(a * 255.0)), 0, 255);
    const int R = ((rgb >> 16) & 255) * A / 255, G = ((rgb >> 8) & 255) * A / 255, B = (rgb & 255) * A / 255;
    return (static_cast<uint32_t>(A) << 24) | (static_cast<uint32_t>(R) << 16) | (static_cast<uint32_t>(G) << 8) | static_cast<uint32_t>(B);
}
inline double seg_dist(double px, double py, double ax, double ay, double bx, double by) {
    const double dx = bx - ax, dy = by - ay, t = std::clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0, 1.0);
    const double qx = ax + t * dx - px, qy = ay + t * dy - py;
    return std::sqrt(qx * qx + qy * qy);
}
}  // namespace detail

constexpr uint32_t kRed = 0xFF5F57, kYellow = 0xFEBC2E, kGreen = 0x28C840, kInactive = 0xC8C8C8, kGlyph = 0x4D0000;

inline uint32_t colour(Light light, bool active) {
    if (!active) return kInactive;
    return light == kClose ? kRed : light == kMin ? kYellow : kGreen;
}

// Draws the lights into `px` (w x h BGRA, premultiplied, cleared first) for a box that starts at `box` (window-local
// points) and is `scale` device pixels per point. 4x4 supersampling for the edge; the glyph (x, -, +) shows on hover
// (an inactive window is grey until hovered, like macOS). Returns false when the lights are not complete.
inline bool render(std::vector<uint32_t>& px, int w, int h, const Rect& box, double scale, const Lights& l, const State& st) {
    px.assign(static_cast<size_t>(std::max(w, 0)) * std::max(h, 0), 0);
    if (!complete(l) || w <= 0 || h <= 0 || scale <= 0) return false;
    constexpr int kSS = 4;
    for (int i = 0; i < 3; ++i) {
        const double cx = (l.r[i].x + l.r[i].w / 2.0 - box.x) * scale, cy = (l.r[i].y + l.r[i].h / 2.0 - box.y) * scale;
        const double rad = std::min(l.r[i].w, l.r[i].h) / 2.0 * scale;
        const bool glyph = st.group_hover, coloured = l.active || st.group_hover;
        uint32_t rgb = colour(static_cast<Light>(i), coloured);
        if (st.pressed == i && coloured) {   // a touch darker while pressed
            rgb = (((rgb >> 16) & 255) * 80 / 100 << 16) | (((rgb >> 8) & 255) * 80 / 100 << 8) | ((rgb & 255) * 80 / 100);
        }
        const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - 1))), x1 = std::min(w - 1, static_cast<int>(std::ceil(cx + rad + 1)));
        const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - 1))), y1 = std::min(h - 1, static_cast<int>(std::ceil(cy + rad + 1)));
        const double g = rad * 0.42, gw = std::max(0.6, scale * 0.65);   // glyph half-size and half stroke width
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                int in = 0, ink = 0;
                for (int sy = 0; sy < kSS; ++sy)
                    for (int sx = 0; sx < kSS; ++sx) {
                        const double fx = x + (sx + 0.5) / kSS, fy = y + (sy + 0.5) / kSS;
                        if ((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy) > rad * rad) continue;
                        ++in;
                        if (!glyph) continue;
                        bool on = false;
                        if (i == kClose)
                            on = detail::seg_dist(fx, fy, cx - g, cy - g, cx + g, cy + g) <= gw || detail::seg_dist(fx, fy, cx - g, cy + g, cx + g, cy - g) <= gw;
                        else if (i == kMin) on = detail::seg_dist(fx, fy, cx - g * 1.15, cy, cx + g * 1.15, cy) <= gw;
                        else on = detail::seg_dist(fx, fy, cx - g, cy, cx + g, cy) <= gw || detail::seg_dist(fx, fy, cx, cy - g, cx, cy + g) <= gw;
                        if (on) ++ink;
                    }
                if (!in) continue;
                const double cover = static_cast<double>(in) / (kSS * kSS), inkf = static_cast<double>(ink) / in;
                const uint32_t base = detail::premul(rgb, cover);
                if (ink == 0) { px[static_cast<size_t>(y) * w + x] = base; continue; }
                // glyph colour over the disc, per channel
                auto mix = [&](int shift) {
                    const double b = ((base >> shift) & 255), gc = (((kGlyph >> shift) & 255) * cover);
                    return static_cast<uint32_t>(std::lround(b * (1 - inkf) + gc * inkf)) & 255u;
                };
                px[static_cast<size_t>(y) * w + x] = (base & 0xFF000000u) | (mix(16) << 16) | (mix(8) << 8) | mix(0);
            }
    }
    return true;
}

}  // namespace wsm::lights
