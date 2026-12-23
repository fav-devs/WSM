#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wsm::runtime {
namespace detail {
// Normalized cubic Bezier segments for Apple's continuous corner curve
// (CALayerCornerCurveContinuous, R = 1.0), from (1.52866483, 0) to (0, 1.52866483).
inline constexpr double kContinuousExtent = 1.52866483;

inline double eval_cubic(double a, double b, double c, double d, double t) {
    const double u = 1.0 - t;
    return u * u * u * a + 3.0 * u * u * t * b + 3.0 * u * t * t * c + t * t * t * d;
}

inline double continuous_corner_x(double y_norm) {
    if (y_norm <= 0.0) return kContinuousExtent;
    if (y_norm >= kContinuousExtent) return 0.0;
    struct Seg { double x0, y0, x1, y1, x2, y2, x3, y3; };
    static constexpr Seg kSegs[3] = {
        {1.52866483, 0.0,        1.08849323, 0.0,        0.86840689, 0.0,        0.63149399, 0.07491100},
        {0.63149399, 0.07491100, 0.37282392, 0.16906013, 0.16906013, 0.37282392, 0.07491100, 0.63149399},
        {0.07491100, 0.63149399, 0.0,        0.86840689, 0.0,        1.08849323, 0.0,        1.52866483},
    };
    for (const auto& s : kSegs) {
        if (y_norm >= s.y0 && y_norm <= s.y3) {
            double lo = 0.0, hi = 1.0;
            for (int i = 0; i < 18; ++i) {
                const double mid = 0.5 * (lo + hi);
                if (eval_cubic(s.y0, s.y1, s.y2, s.y3, mid) < y_norm) lo = mid;
                else hi = mid;
            }
            return eval_cubic(s.x0, s.x1, s.x2, s.x3, 0.5 * (lo + hi));
        }
    }
    return 0.0;
}
}  // namespace detail

// Clip premultiplied BGRA to macOS's continuous corner curve. The pixels outside
// a Mac window can belong to another app, so a desktop-colour key cannot identify
// its corners, and a plain circular arc leaves a dark backdrop crescent along the
// continuous squircle transition on macOS Tahoe.
inline void round_window_pixels(uint8_t* pixels, int width, int height, double radius) {
    if (!pixels || width <= 0 || height <= 0) return;
    const double max_r = (std::min(width, height) / 2.0) / detail::kContinuousExtent;
    radius = std::clamp(radius, 0.0, max_r);
    if (radius < 1.0) return;
    const int extent = std::min(static_cast<int>(std::ceil(radius * detail::kContinuousExtent)),
                                std::min(width, height) / 2);
    if (extent <= 0) return;

    // 4x subpixel lookup along the symmetric continuous corner curve (both x(y) and y(x)).
    std::vector<double> bound(static_cast<size_t>(extent) * 4);
    for (int i = 0; i < extent * 4; ++i) {
        const double u_sub = (i + 0.5) / 4.0;
        bound[static_cast<size_t>(i)] = radius * detail::continuous_corner_x(u_sub / radius);
    }

    for (int y = 0; y < extent; ++y) {
        for (int x = 0; x < extent; ++x) {
            // Integrate along the steeper axis: for y <= x the curve is shallow (integrate
            // vertically against y_bound(x)); for x < y it is steep (integrate horizontally
            // against x_bound(y)). This captures the full transition out to 1.5287 * R.
            double coverage = 1.0;
            int ix = x, iy = y;
            if (y <= x) {
                const double b0 = bound[static_cast<size_t>(x) * 4 + 0];
                const double b1 = bound[static_cast<size_t>(x) * 4 + 1];
                const double b2 = bound[static_cast<size_t>(x) * 4 + 2];
                const double b3 = bound[static_cast<size_t>(x) * 4 + 3];
                if (y >= b0) break;
                const double c0 = std::clamp(y + 1.0 - b0, 0.0, 1.0);
                const double c1 = std::clamp(y + 1.0 - b1, 0.0, 1.0);
                const double c2 = std::clamp(y + 1.0 - b2, 0.0, 1.0);
                const double c3 = std::clamp(y + 1.0 - b3, 0.0, 1.0);
                coverage = 0.25 * (c0 + c1 + c2 + c3);
                iy = std::min(height / 2, static_cast<int>(std::ceil(b0 + 0.5)));
                if (x == y) ix = std::min(width / 2, x + 1);
            } else {
                const double b0 = bound[static_cast<size_t>(y) * 4 + 0];
                const double b1 = bound[static_cast<size_t>(y) * 4 + 1];
                const double b2 = bound[static_cast<size_t>(y) * 4 + 2];
                const double b3 = bound[static_cast<size_t>(y) * 4 + 3];
                if (x >= b0) continue;
                const double c0 = std::clamp(x + 1.0 - b0, 0.0, 1.0);
                const double c1 = std::clamp(x + 1.0 - b1, 0.0, 1.0);
                const double c2 = std::clamp(x + 1.0 - b2, 0.0, 1.0);
                const double c3 = std::clamp(x + 1.0 - b3, 0.0, 1.0);
                coverage = 0.25 * (c0 + c1 + c2 + c3);
                ix = std::min(width / 2, static_cast<int>(std::ceil(b0 + 0.5)));
            }
            if (coverage >= 1.0) continue;
            // Anti-aliased edge pixels in macOS's framebuffer are already blended against WSM's
            // dark desktop backdrop; sample the nearest clean interior pixel (ix, iy) before
            // premultiplying by coverage so no dark fringe bleeds onto light Windows wallpapers.
            for (int sy = 0; sy < 2; ++sy) {
                const int ty = sy ? (height - 1 - y) : y;
                const int src_y = sy ? (height - 1 - iy) : iy;
                for (int sx = 0; sx < 2; ++sx) {
                    const int tx = sx ? (width - 1 - x) : x;
                    auto* dst = pixels + (static_cast<size_t>(ty) * width + tx) * 4;
                    if (coverage <= 0.0) {
                        dst[0] = dst[1] = dst[2] = dst[3] = 0;
                        continue;
                    }
                    const int src_x = sx ? (width - 1 - ix) : ix;
                    const auto* src = pixels + (static_cast<size_t>(src_y) * width + src_x) * 4;
                    for (int c = 0; c < 4; ++c) dst[c] = static_cast<uint8_t>(src[c] * coverage + 0.5);
                }
            }
        }
    }
}
}
