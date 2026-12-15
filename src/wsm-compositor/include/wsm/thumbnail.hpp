#pragma once
// Pure pixel helpers for taskbar / Alt+Tab thumbnails of Mac windows (no Win32, unit tested).
#include <algorithm>
#include <cstdint>
#include <vector>

namespace wsm::compositor {

struct ThumbSize { int w = 0, h = 0; };

// Largest size with the source's aspect ratio that fits in max_w x max_h. Never enlarges past the source
// unless `allow_upscale` (the taskbar asks for a bounded box and DWM scales further itself).
inline ThumbSize fit_thumbnail(int src_w, int src_h, int max_w, int max_h, bool allow_upscale = false) {
    if (src_w <= 0 || src_h <= 0 || max_w <= 0 || max_h <= 0) return {};
    double scale = std::min(static_cast<double>(max_w) / src_w, static_cast<double>(max_h) / src_h);
    if (!allow_upscale) scale = std::min(scale, 1.0);
    return {std::max(1, static_cast<int>(src_w * scale + 0.5)), std::max(1, static_cast<int>(src_h * scale + 0.5))};
}

// Area-average (box) downscale of tightly or loosely packed BGRA. Returns dst_w*dst_h*4 bytes, alpha forced
// to 255 (a window thumbnail is opaque). Equal sizes copy. dst larger than src is nearest-neighbour.
inline std::vector<uint8_t> resample_bgra(const uint8_t* src, int src_w, int src_h, int src_stride, int dst_w, int dst_h) {
    std::vector<uint8_t> out;
    if (!src || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return out;
    out.resize(static_cast<size_t>(dst_w) * dst_h * 4);
    for (int y = 0; y < dst_h; ++y) {
        const int y0 = static_cast<int>(static_cast<long long>(y) * src_h / dst_h);
        const int y1 = std::max(y0 + 1, static_cast<int>(static_cast<long long>(y + 1) * src_h / dst_h));
        for (int x = 0; x < dst_w; ++x) {
            const int x0 = static_cast<int>(static_cast<long long>(x) * src_w / dst_w);
            const int x1 = std::max(x0 + 1, static_cast<int>(static_cast<long long>(x + 1) * src_w / dst_w));
            unsigned sum[3] = {0, 0, 0}; unsigned n = 0;
            for (int sy = y0; sy < y1 && sy < src_h; ++sy) {
                const uint8_t* row = src + static_cast<size_t>(sy) * src_stride;
                for (int sx = x0; sx < x1 && sx < src_w; ++sx) { sum[0] += row[sx * 4]; sum[1] += row[sx * 4 + 1]; sum[2] += row[sx * 4 + 2]; ++n; }
            }
            uint8_t* d = &out[(static_cast<size_t>(y) * dst_w + x) * 4];
            if (n) { d[0] = static_cast<uint8_t>(sum[0] / n); d[1] = static_cast<uint8_t>(sum[1] / n); d[2] = static_cast<uint8_t>(sum[2] / n); }
            d[3] = 255;
        }
    }
    return out;
}

// Centres a w x h BGRA image in a box_w x box_h box filled with `bar` (BGR, alpha 255). DWM stretches the bitmap it
// is given to its own thumbnail box (the screen's aspect, not the window's), so a window with another aspect must
// be letterboxed into exactly that box or it is distorted.
inline std::vector<uint8_t> letterbox_bgra(const std::vector<uint8_t>& img, int w, int h, int box_w, int box_h, uint32_t bar = 0x202020) {
    std::vector<uint8_t> out(static_cast<size_t>(box_w) * box_h * 4);
    for (size_t i = 0; i < out.size(); i += 4) { out[i] = bar & 0xff; out[i + 1] = (bar >> 8) & 0xff; out[i + 2] = (bar >> 16) & 0xff; out[i + 3] = 255; }
    if (w <= 0 || h <= 0 || w > box_w || h > box_h || img.size() < static_cast<size_t>(w) * h * 4) return out;
    const int ox = (box_w - w) / 2, oy = (box_h - h) / 2;
    for (int y = 0; y < h; ++y)
        std::copy_n(&img[static_cast<size_t>(y) * w * 4], static_cast<size_t>(w) * 4, &out[(static_cast<size_t>(oy + y) * box_w + ox) * 4]);
    return out;
}

} // namespace wsm::compositor
