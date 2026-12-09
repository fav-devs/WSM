#pragma once
// Desktop mode geometry: where the macOS framebuffer is drawn inside a Windows client area, and the
// reverse mapping of a Windows pointer position to the guest's absolute pointer axes. Pure functions
// (unit tested by wsm_desktop_tests); no OS dependencies.
#include <algorithm>
#include <cmath>
#include <string>

namespace wsm::runtime::desktop {

enum class ScaleMode {
    Fit,       // whole screen visible, aspect ratio kept (letterbox / pillarbox), scaled up or down
    Fill,      // aspect ratio kept, screen covers the client area, the overflow is cropped (centred)
    Integer,   // largest whole-number scale that still fits (pixel-exact), centred; Fit when the client is smaller
    Native,    // 1 guest pixel = 1 Windows pixel, centred, cropped when larger than the client
};

inline bool parse_scale(const std::string& s, ScaleMode& out) {
    if (s == "fit") out = ScaleMode::Fit;
    else if (s == "fill") out = ScaleMode::Fill;
    else if (s == "integer") out = ScaleMode::Integer;
    else if (s == "native") out = ScaleMode::Native;
    else return false;
    return true;
}
inline const char* scale_name(ScaleMode m) {
    switch (m) { case ScaleMode::Fit: return "fit"; case ScaleMode::Fill: return "fill"; case ScaleMode::Integer: return "integer"; default: return "native"; }
}

struct Dest { float x = 0, y = 0, w = 0, h = 0; };   // in client pixels; may extend past the client (Fill, Native)

inline Dest compute_dest(int client_w, int client_h, int src_w, int src_h, ScaleMode mode) {
    if (client_w <= 0 || client_h <= 0 || src_w <= 0 || src_h <= 0) return {};
    const float fit = std::min(static_cast<float>(client_w) / src_w, static_cast<float>(client_h) / src_h);
    float scale = fit;
    switch (mode) {
        case ScaleMode::Fit: scale = fit; break;
        case ScaleMode::Fill: scale = std::max(static_cast<float>(client_w) / src_w, static_cast<float>(client_h) / src_h); break;
        case ScaleMode::Integer: scale = fit >= 1.0f ? std::floor(fit) : fit; break;
        case ScaleMode::Native: scale = 1.0f; break;
    }
    const float w = src_w * scale, h = src_h * scale;
    return {std::floor((client_w - w) / 2), std::floor((client_h - h) / 2), w, h};
}

struct Pointer {
    int ax = 0, ay = 0;     // QEMU absolute axes, 0..32767 across the whole guest screen
    bool inside = false;    // the point is on the picture (not on a letterbox bar / outside)
};
constexpr int kAbsMax = 32767;

// Client pixel (cx, cy) -> guest absolute pointer axes. Points outside the picture are clamped to the
// nearest edge and reported as not inside (callers ignore clicks there).
inline Pointer map_pointer(const Dest& d, int cx, int cy) {
    Pointer p;
    if (d.w <= 0 || d.h <= 0) return p;
    const float fx = (cx + 0.5f - d.x) / d.w, fy = (cy + 0.5f - d.y) / d.h;
    p.inside = fx >= 0.0f && fx < 1.0f && fy >= 0.0f && fy < 1.0f;
    p.ax = static_cast<int>(std::lround(std::clamp(fx, 0.0f, 1.0f) * kAbsMax));
    p.ay = static_cast<int>(std::lround(std::clamp(fy, 0.0f, 1.0f) * kAbsMax));
    return p;
}

} // namespace wsm::runtime::desktop
